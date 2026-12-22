#include "em_side.h"

#include <string.h>

#include "esp_attr.h"     /* EXT_RAM_BSS_ATTR: buffers in PSRAM, internal RAM is for WiFi/TLS */
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *ES_TAG = "em_side";

#define ES_SECTOR     4096
#define ES_VER        1                   /* record framing; payloads have their own pver */
#define ES_LABEL      "emside"
#define ES_SUBTYPE    0x42
#define ES_OFFSET     0xC00000            /* right behind "emhist", see em_side.h */
#define ES_SLOT_SIZE  0x100000
#define ES_DAY_SIZE   0x20000
#define ES_SIZE       (ES_SLOT_SIZE + ES_DAY_SIZE)
#define ES_MAX_SEC    (ES_SIZE / ES_SECTOR)
#define ES_REC_MAX    128

/* Header of every record; the payload follows, then a FNV-1a checksum (u32)
 * over header and payload in the record's last four bytes. */
typedef struct {
    uint16_t magic;
    uint8_t  ver, pver;
    uint32_t seq;                /* write order within the ring              */
    uint32_t t;                  /* what the record is about, unix           */
} es_hdr_t;
_Static_assert(sizeof(es_hdr_t) == 12, "header is 12 bytes");
_Static_assert(sizeof(es_hdr_t) + ES_SLOT_PAYLOAD + 4 == 32,  "slot record is 32 bytes");
_Static_assert(sizeof(es_hdr_t) + ES_DAY_PAYLOAD + 4 == 128, "day record is 128 bytes");

typedef struct {
    uint16_t magic, rec;         /* record size in bytes                     */
    size_t   base, size;         /* where the ring lies in the area          */
    int      sec0;               /* its first entry in the sector index      */
    int      nrec, newest, count;
    uint32_t seq;
    int64_t  oldest;
} es_ring_t;

static es_ring_t s_es_ring[ES_RINGS] = {
    [ES_RING_SLOT] = { .magic = 0x5345 /* "ES" */, .rec = 32,  .base = 0,            .size = ES_SLOT_SIZE },
    [ES_RING_DAY]  = { .magic = 0x4445 /* "ED" */, .rec = 128, .base = ES_SLOT_SIZE, .size = ES_DAY_SIZE },
};

/* ------------------------------ I/O hooks -------------------------------
 * As in em_hist.c: flash sits behind three pointers, the host suite puts RAM
 * there. */
typedef struct {
    esp_err_t (*read)(size_t off, void *buf, size_t len);
    esp_err_t (*write)(size_t off, const void *buf, size_t len);
    esp_err_t (*erase)(size_t off, size_t len);
    size_t    size;
} es_io_t;

#ifndef EM_SIDE_HOST_TEST
#include "esp_flash.h"
#include "esp_partition.h"

static const esp_partition_t *s_es_part;
static esp_err_t es_p_read(size_t o, void *b, size_t l)        { return esp_partition_read(s_es_part, o, b, l); }
static esp_err_t es_p_write(size_t o, const void *b, size_t l) { return esp_partition_write(s_es_part, o, b, l); }
static esp_err_t es_p_erase(size_t o, size_t l)                { return esp_partition_erase_range(s_es_part, o, l); }
static es_io_t s_es_part_io = { es_p_read, es_p_write, es_p_erase, 0 };
static es_io_t *s_es_io;

static esp_err_t es_io_open(void)
{
    if (s_es_io) return ESP_OK;
    s_es_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ES_SUBTYPE, ES_LABEL);
    if (!s_es_part) {
        /* Refused when the range overlaps a partition of the table or ends
         * behind the chip: then there simply is no sidecar. */
        esp_err_t e = esp_partition_register_external(esp_flash_default_chip, ES_OFFSET, ES_SIZE,
                                                      ES_LABEL, ESP_PARTITION_TYPE_DATA, ES_SUBTYPE, &s_es_part);
        if (e != ESP_OK) {
            ESP_LOGE(ES_TAG, "Flashbereich 0x%x nicht verfügbar: %s", ES_OFFSET, esp_err_to_name(e));
            return e;
        }
        ESP_LOGI(ES_TAG, "Flashbereich 0x%x (%u kB) zur Laufzeit eingebunden", ES_OFFSET, ES_SIZE / 1024);
    }
    if (s_es_part->size < ES_SIZE) return ESP_ERR_INVALID_SIZE;
    s_es_part_io.size = s_es_part->size;
    s_es_io = &s_es_part_io;
    return ESP_OK;
}
#else
static es_io_t *s_es_io;                     /* the host suite installs its fake */
static esp_err_t es_io_open(void) { return s_es_io ? ESP_OK : ESP_ERR_NOT_FOUND; }
#endif

/* ------------------------------- state ---------------------------------- */

static SemaphoreHandle_t s_es_lock;
static portMUX_TYPE      s_es_init_mux = portMUX_INITIALIZER_UNLOCKED;
static bool es_lock(void)
{
    portENTER_CRITICAL(&s_es_init_mux);
    if (!s_es_lock) s_es_lock = xSemaphoreCreateMutex();
    portEXIT_CRITICAL(&s_es_init_mux);
    return s_es_lock && xSemaphoreTake(s_es_lock, pdMS_TO_TICKS(5000)) == pdTRUE;
}
static void es_unlock(void) { xSemaphoreGive(s_es_lock); }

static bool s_es_ready;
/* Earliest and latest time stored in each sector (min > max: nothing valid),
 * both rings in one table; a range read only opens the sectors that can hold
 * what it asks for. */
static EXT_RAM_BSS_ATTR uint32_t s_es_tmin[ES_MAX_SEC], s_es_tmax[ES_MAX_SEC];
/* One sector, for the scan and the range read (both under the lock). */
static EXT_RAM_BSS_ATTR uint8_t  s_es_sec[ES_SECTOR];

static int  es_per(const es_ring_t *r) { return ES_SECTOR / r->rec; }
static void es_idx_clear(const es_ring_t *r, int sec) { s_es_tmin[r->sec0 + sec] = UINT32_MAX; s_es_tmax[r->sec0 + sec] = 0; }
static void es_idx_add(const es_ring_t *r, int sec, uint32_t t)
{
    if (t < s_es_tmin[r->sec0 + sec]) s_es_tmin[r->sec0 + sec] = t;
    if (t > s_es_tmax[r->sec0 + sec]) s_es_tmax[r->sec0 + sec] = t;
}

static uint32_t es_sum(const uint8_t *p, size_t n)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u;
    return h;
}

/* A whole, checksummed record of this ring at p? Fills *h. */
static bool es_rec_ok(const es_ring_t *r, const uint8_t *p, es_hdr_t *h)
{
    uint32_t sum;
    memcpy(h, p, sizeof(*h));
    memcpy(&sum, p + r->rec - 4, 4);
    return h->magic == r->magic && h->ver == ES_VER && sum == es_sum(p, r->rec - 4);
}

static bool es_read_rec(const es_ring_t *r, int slot, uint8_t *buf, es_hdr_t *h)
{
    return s_es_io->read(r->base + (size_t)slot * r->rec, buf, r->rec) == ESP_OK && es_rec_ok(r, buf, h);
}

static void es_scan(es_ring_t *r)
{
    int per = es_per(r), nsec = (int)(r->size / ES_SECTOR);
    r->nrec = nsec * per;
    r->newest = -1; r->seq = 0; r->count = 0; r->oldest = 0;
    uint32_t oldest_seq = UINT32_MAX;
    for (int sc = 0; sc < nsec; sc++) {
        es_idx_clear(r, sc);
        if (s_es_io->read(r->base + (size_t)sc * ES_SECTOR, s_es_sec, ES_SECTOR) != ESP_OK) continue;
        for (int k = 0; k < per; k++) {
            es_hdr_t h;
            if (!es_rec_ok(r, s_es_sec + (size_t)k * r->rec, &h)) continue;
            r->count++;
            es_idx_add(r, sc, h.t);
            if (r->newest < 0 || h.seq > r->seq) { r->newest = sc * per + k; r->seq = h.seq; }
            if (h.seq < oldest_seq) { oldest_seq = h.seq; r->oldest = h.t; }
        }
    }
}

static esp_err_t em_side_init_l(void)
{
    s_es_ready = false;
    esp_err_t e = es_io_open();
    if (e != ESP_OK) return e;
    int sec0 = 0;
    for (int i = 0; i < ES_RINGS; i++) {
        es_ring_t *r = &s_es_ring[i];
        if (r->size % ES_SECTOR || r->size < 2 * ES_SECTOR || r->base + r->size > s_es_io->size ||
            sec0 + (int)(r->size / ES_SECTOR) > ES_MAX_SEC)
            return ESP_ERR_INVALID_SIZE;
        r->sec0 = sec0;
        sec0 += (int)(r->size / ES_SECTOR);
        es_scan(r);
    }
    s_es_ready = true;
    ESP_LOGI(ES_TAG, "%d Viertelstunden, %d Tagesergebnisse im Beiwerk", s_es_ring[ES_RING_SLOT].count,
             s_es_ring[ES_RING_DAY].count);
    return ESP_OK;
}

static bool es_blank(const es_ring_t *r, int slot)
{
    uint8_t b[ES_REC_MAX];
    if (s_es_io->read(r->base + (size_t)slot * r->rec, b, r->rec) != ESP_OK) return false;
    for (size_t i = 0; i < r->rec; i++) if (b[i] != 0xFF) return false;
    return true;
}

static esp_err_t es_put_l(es_ring_t *r, uint32_t t, uint8_t pver, const void *payload, size_t len)
{
    int per = es_per(r);
    if (!s_es_ready || r->nrec < per * 2) return ESP_ERR_INVALID_STATE;
    if (len > (size_t)r->rec - sizeof(es_hdr_t) - 4) return ESP_ERR_INVALID_SIZE;
    /* Under the lock, so static: not on the energy manager's stack. */
    static EXT_RAM_BSS_ATTR uint8_t rec[ES_REC_MAX], chk[ES_REC_MAX];
    es_hdr_t h;
    int  slot = r->newest < 0 ? 0 : (r->newest + 1) % r->nrec;
    bool wrapped = false;
    /* The rules of em_hist.c: a sector is wiped on entry (on the second round
     * that drops its records, the oldest), a slot that is not blank -- torn
     * by a power loss -- is stepped over. */
    for (int guard = 0; guard < per; guard++) {
        if (slot % per == 0) {
            int lost = 0;
            for (int i = slot; i < slot + per; i++) lost += es_read_rec(r, i, chk, &h);
            esp_err_t e = s_es_io->erase(r->base + (size_t)slot * r->rec, ES_SECTOR);
            if (e != ESP_OK) return e;
            es_idx_clear(r, slot / per);
            r->count -= lost;
            wrapped |= lost > 0;
            break;
        }
        if (es_blank(r, slot)) break;
        slot = (slot + 1) % r->nrec;
    }
    memset(rec, 0, sizeof(rec));
    h.magic = r->magic; h.ver = ES_VER; h.pver = pver; h.seq = r->seq + 1; h.t = t;
    memcpy(rec, &h, sizeof(h));
    if (len) memcpy(rec + sizeof(h), payload, len);
    uint32_t sum = es_sum(rec, r->rec - 4);
    memcpy(rec + r->rec - 4, &sum, 4);
    esp_err_t e = s_es_io->write(r->base + (size_t)slot * r->rec, rec, r->rec);
    if (e != ESP_OK) return e;
    es_hdr_t hc;
    if (!es_read_rec(r, slot, chk, &hc) || memcmp(chk, rec, r->rec) != 0)
        return ESP_FAIL;      /* read back differs; the slot is skipped next time */
    r->newest = slot; r->seq = h.seq; r->count++;
    es_idx_add(r, slot / per, t);
    if (r->count == 1) r->oldest = t;
    if (wrapped) {
        for (int k = 1; k <= r->nrec; k++) {
            if (es_read_rec(r, (slot + k) % r->nrec, chk, &hc)) { r->oldest = hc.t; break; }
        }
    }
    return ESP_OK;
}

static int es_each_l(const es_ring_t *r, int64_t t0, int64_t t1, es_cb_t cb, void *ctx)
{
    if (!s_es_ready || r->newest < 0 || t1 <= t0) return 0;
    /* Sector by sector backwards from the one written last, and backwards
     * within each: newest first all the way round the ring. */
    int per = es_per(r), nsec = r->nrec / per, sec_new = r->newest / per, seen = 0;
    for (int back = 0; back < nsec; back++) {
        int sc = ((sec_new - back) % nsec + nsec) % nsec;
        uint32_t lo = s_es_tmin[r->sec0 + sc], hi = s_es_tmax[r->sec0 + sc];
        if (lo > hi) continue;                                          /* empty */
        if ((int64_t)hi < t0 || (int64_t)lo >= t1) continue;
        if (s_es_io->read(r->base + (size_t)sc * ES_SECTOR, s_es_sec, ES_SECTOR) != ESP_OK) continue;
        for (int j = per - 1; j >= 0; j--) {
            const uint8_t *p = s_es_sec + (size_t)j * r->rec;
            es_hdr_t h;
            if (!es_rec_ok(r, p, &h) || (int64_t)h.t < t0 || (int64_t)h.t >= t1) continue;
            cb((int64_t)h.t, h.pver, p + sizeof(h), ctx);
            seen++;
        }
    }
    return seen;
}

/* -------------------------------- public -------------------------------- */

esp_err_t em_side_init(void)
{
    if (!es_lock()) return ESP_ERR_TIMEOUT;
    esp_err_t r = em_side_init_l();
    es_unlock();
    return r;
}

esp_err_t em_side_put(int ring, int64_t t, uint8_t pver, const void *payload, size_t len)
{
    if (ring < 0 || ring >= ES_RINGS || t <= 0 || t > (int64_t)UINT32_MAX - 1 || (len && !payload))
        return ESP_ERR_INVALID_ARG;
    if (!es_lock()) return ESP_ERR_TIMEOUT;
    esp_err_t r = es_put_l(&s_es_ring[ring], (uint32_t)t, pver, payload, len);
    es_unlock();
    return r;
}

int em_side_each(int ring, int64_t t0, int64_t t1, es_cb_t cb, void *ctx)
{
    if (ring < 0 || ring >= ES_RINGS || !cb) return 0;
    if (!es_lock()) return 0;
    int n = es_each_l(&s_es_ring[ring], t0, t1, cb, ctx);
    es_unlock();
    return n;
}

int em_side_count(int ring, int64_t *oldest)
{
    if (oldest) *oldest = 0;
    if (ring < 0 || ring >= ES_RINGS || !es_lock()) return 0;
    int n = s_es_ready ? s_es_ring[ring].count : 0;
    if (oldest && n) *oldest = s_es_ring[ring].oldest;
    es_unlock();
    return n;
}
