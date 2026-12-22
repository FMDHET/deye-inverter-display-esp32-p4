#include "em_hist.h"
#include "em_side.h"

#include <math.h>
#include <stddef.h>
#include <string.h>

#include "esp_attr.h"     /* EXT_RAM_BSS_ATTR: buffers in PSRAM, internal RAM is for WiFi/TLS */
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *EH_TAG = "em_hist";

#define EH_SLOT_S     900
#define EH_REC_SIZE   32
#define EH_SECTOR     4096
#define EH_PER_SECTOR (EH_SECTOR / EH_REC_SIZE)
#define EH_MAGIC      0x4845u              /* "EH" */
#define EH_VER        1
#define EH_LABEL      "emhist"
#define EH_SUBTYPE    0x41
#define EH_OFFSET     0xB00000
#define EH_SIZE       0x100000
#define EH_U16_NONE   0xFFFFu
#define EH_I16_NONE   INT16_MIN
#define EH_MAX_SEC    (EH_SIZE / EH_SECTOR) /* sectors the index below has room for */

/* One record in flash. The checksum covers everything before it; a record
 * cut short by a power loss mid-write fails it and is skipped. */
typedef struct {
    uint16_t magic;
    uint8_t  ver, flags;         /* EH_F_* | conf << 2 | src << 4            */
    uint32_t seq;                /* write order, the newest has the highest  */
    uint32_t t;                  /* slot start, unix                         */
    uint16_t deye_soc, byd_soc;  /* % x 10                                   */
    int16_t  deye_bat_w, grid_w, pv_w, house_w;
    int16_t  price;              /* ct x 100                                 */
    uint8_t  act, mode;          /* mode: EM_MODE_* | coverage code << 2     */
    uint32_t sum;                /* FNV-1a over all of the above             */
} eh_rec_t;
_Static_assert(sizeof(eh_rec_t) == EH_REC_SIZE, "record fills its slot");

/* ------------------------------ I/O hooks -------------------------------
 * As in load_hist.c: flash sits behind three pointers, the host suite puts
 * RAM there. */
typedef struct {
    esp_err_t (*read)(size_t off, void *buf, size_t len);
    esp_err_t (*write)(size_t off, const void *buf, size_t len);
    esp_err_t (*erase)(size_t off, size_t len);
    size_t    size;
} eh_io_t;

#ifndef EM_HIST_HOST_TEST
#include "esp_flash.h"
#include "esp_partition.h"

static const esp_partition_t *s_eh_part;
static esp_err_t eh_p_read(size_t o, void *b, size_t l)        { return esp_partition_read(s_eh_part, o, b, l); }
static esp_err_t eh_p_write(size_t o, const void *b, size_t l) { return esp_partition_write(s_eh_part, o, b, l); }
static esp_err_t eh_p_erase(size_t o, size_t l)                { return esp_partition_erase_range(s_eh_part, o, l); }
static eh_io_t s_eh_part_io = { eh_p_read, eh_p_write, eh_p_erase, 0 };
static eh_io_t *s_eh_io;

static esp_err_t eh_io_open(void)
{
    if (s_eh_io) return ESP_OK;
    s_eh_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, EH_SUBTYPE, EH_LABEL);
    if (!s_eh_part) {
        esp_err_t e = esp_partition_register_external(esp_flash_default_chip, EH_OFFSET, EH_SIZE,
                                                      EH_LABEL, ESP_PARTITION_TYPE_DATA, EH_SUBTYPE, &s_eh_part);
        if (e != ESP_OK) {
            ESP_LOGE(EH_TAG, "Flashbereich 0x%x nicht verfügbar: %s", EH_OFFSET, esp_err_to_name(e));
            return e;
        }
        ESP_LOGI(EH_TAG, "Flashbereich 0x%x (%u kB) zur Laufzeit eingebunden", EH_OFFSET, EH_SIZE / 1024);
    }
    s_eh_part_io.size = s_eh_part->size;
    s_eh_io = &s_eh_part_io;
    return ESP_OK;
}
#else
static eh_io_t *s_eh_io;                     /* the host suite installs its fake */
static esp_err_t eh_io_open(void) { return s_eh_io ? ESP_OK : ESP_ERR_NOT_FOUND; }
#endif

/* ------------------------------- state ---------------------------------- */

static SemaphoreHandle_t s_eh_lock;
static portMUX_TYPE      s_eh_init_mux = portMUX_INITIALIZER_UNLOCKED;
static bool eh_lock(void)
{
    portENTER_CRITICAL(&s_eh_init_mux);
    if (!s_eh_lock) s_eh_lock = xSemaphoreCreateMutex();
    portEXIT_CRITICAL(&s_eh_init_mux);
    return s_eh_lock && xSemaphoreTake(s_eh_lock, pdMS_TO_TICKS(5000)) == pdTRUE;
}
static void eh_unlock(void) { xSemaphoreGive(s_eh_lock); }

static int      s_eh_nrec;          /* slots in the area                         */
static int      s_eh_newest;        /* slot of the newest valid record, -1 none   */
static uint32_t s_eh_seq;
static int      s_eh_count;
static int64_t  s_eh_oldest;        /* slot start of the oldest record           */

/* The earliest and the latest slot start stored in each sector (min > max:
 * nothing valid in it). A range read looks only into the sectors that can
 * hold what it asks for, however far back that is. Kept by the start scan
 * and by every write; 2 kB. */
static EXT_RAM_BSS_ATTR uint32_t s_eh_tmin[EH_MAX_SEC], s_eh_tmax[EH_MAX_SEC];
/* One sector, for the start scan and the range read (both under the lock). */
static EXT_RAM_BSS_ATTR eh_rec_t s_eh_sec[EH_PER_SECTOR];

static void eh_idx_clear(int sec) { s_eh_tmin[sec] = UINT32_MAX; s_eh_tmax[sec] = 0; }
static void eh_idx_add(int sec, uint32_t t)
{
    if (t < s_eh_tmin[sec]) s_eh_tmin[sec] = t;
    if (t > s_eh_tmax[sec]) s_eh_tmax[sec] = t;
}

/* The quarter hour being collected. Everything below is weighted with the
 * SECONDS a sample stood for (em_hist.h, EH_COV_GAP_S), not counted per tick:
 * a tick more or less, or ticks at uneven distances, must not move a mean, a
 * vote or an energy. */
static int64_t  s_cur;              /* its start, 0 = none                       */
static double   s_sum[4];           /* W x s: deye_bat, grid, pv, house          */
static float    s_soc_deye, s_soc_byd, s_price;
static uint16_t s_act_n[4];         /* seconds: NORMAL, HOLD, CHARGE, none       */
static uint16_t s_ticks;            /* samples taken (0: nothing to write)       */
static uint16_t s_w;                /* seconds the samples stood for, <= 900     */
static uint16_t s_acting_n, s_paused_n;   /* seconds                             */
static uint8_t  s_mode;
/* Order in force (em_hist_set_order) and for how long each was seen in the slot. */
static uint8_t  s_src, s_conf;
/* Source and confirmation are counted as the PAIR they were seen in. Two
 * separate tallies put the most frequent source next to the most frequent
 * result: 40x "plan, failed", 30x "web, confirmed" and 20x "MQTT, confirmed"
 * read "plan, confirmed" -- an order nobody ever saw. */
static uint16_t s_pair_n[EH_SRC_MAX + 1][4];
/* Seconds of the slot with grid, PV and house all measured. */
static uint32_t s_cov_s;

/* ---- for the second record (em_side.h) ----
 * The BYD order in force (em_hist_set_byd_order) and for how long each triple
 * src | conf << 4 | kind << 6 was seen -- counted together like the Deye's
 * pair, for the same reason. */
static uint8_t  s_byd_ord;
static EXT_RAM_BSS_ATTR uint16_t s_byd_n[256];
/* Seconds each quantity was measured, in the order of s_sum[]. */
static uint32_t s_qcov[4];
/* Energy in Ws: grid import / export over the grid's own time; the same and
 * the house's deficit / surplus against PV over the joint time. */
static double   s_e_imp, s_e_exp, s_e_jimp, s_e_jexp, s_e_def, s_e_sur;

/* The sample that waits for the next tick: only then is it known how long it
 * stood. The orders are the ones in force when it was taken. */
typedef struct {
    eh_sample_t s;
    uint8_t     src, conf, byd;
} eh_pend_t;
static eh_pend_t s_pend;
static int64_t   s_pend_t;          /* its timestamp, 0 = none waits             */

/* Payload of the second record: 16 bytes, all in use. A later layout gets a
 * new version number; this reader skips what it does not know.
 *
 * Version 1 (build 439) had no way to tell WHICH main record it belongs to;
 * such records are still read, by the slot time alone, as they were.
 * Version 2 names the main record (eh_side2_t.id). The room for that comes
 * from the six energies: 13 bits each in a unit of 2^scale Wh (scale 0..3,
 * chosen per record) instead of 16 bits of Wh -- 1 Wh steps up to 8190 Wh in
 * the quarter hour (32.7 kW mean), coarser only above that, 65.5 kWh at most. */
#define EH_SIDE_PVER_V1 1
#define EH_SIDE_PVER    2               /* what this firmware writes            */
#define EH_WH_NONE     0xFFFFu          /* v1: energy not measured              */
typedef struct {
    uint8_t  byd;                /* EH_BSRC_* | EH_CONF_* << 4 | EH_BKIND_* << 6 */
    uint8_t  cov[3];             /* 4 x 6 bits (0..60 = 0..900 s), EH_Q_GRID lowest */
    uint16_t imp, exp, jimp, jexp, def, sur;      /* Wh                        */
} eh_side_t;
_Static_assert(sizeof(eh_side_t) == ES_SLOT_PAYLOAD, "second record fills its payload");

#define EH_E_N         6                /* imp, exp, jimp, jexp, def, sur       */
#define EH_E_BITS      13
#define EH_E_NONE      0x1FFFu          /* v2: energy not measured              */
#define EH_E_MAX       0x1FFEu
#define EH_E_SCALE_MAX 3
typedef struct {
    uint8_t  byd;                /* as in version 1                            */
    uint8_t  cov[3];             /* as in version 1                            */
    uint16_t id;                 /* eh_rec_t.seq of its main record, low 16 bits:
                                  * unique among the 32768 records of the ring */
    uint8_t  e[10];              /* bits 0..1 scale, then 6 x 13 bits of energy */
} eh_side2_t;
_Static_assert(sizeof(eh_side2_t) == ES_SLOT_PAYLOAD, "second record fills its payload");
_Static_assert(2 + EH_E_N * EH_E_BITS == 80, "scale and six energies fill e[]");

/* Bit fields added to the record later (see em_hist.h). */
#define EH_FL_LEGACY   0x03u            /* EH_F_ACTING | EH_F_PAUSED            */
#define EH_FL_CONF_SH  2
#define EH_FL_SRC_SH   4
#define EH_MODE_MASK   0x03u
#define EH_COV_SH      2
#define EH_COV_STEP_S  15               /* code 1..61 = 0..900 s, 0 = unknown    */

static uint32_t eh_rec_sum(const eh_rec_t *r)
{
    const uint8_t *p = (const uint8_t *)r;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < offsetof(eh_rec_t, sum); i++) h = (h ^ p[i]) * 16777619u;
    return h;
}

static bool eh_rec_ok(const eh_rec_t *r)
{
    return r->magic == EH_MAGIC && r->ver == EH_VER && r->sum == eh_rec_sum(r);
}

static bool eh_read_slot(int slot, eh_rec_t *r)
{
    return s_eh_io->read((size_t)slot * EH_REC_SIZE, r, sizeof(*r)) == ESP_OK && eh_rec_ok(r);
}

static esp_err_t em_hist_init_l(void)
{
    /* The second record's area. Not there: the main record works as ever,
     * the additions read "not recorded". */
    esp_err_t se = em_side_init();
    if (se != ESP_OK) ESP_LOGW(EH_TAG, "Beiwerk nicht verfügbar: %s", esp_err_to_name(se));
    esp_err_t e = eh_io_open();
    if (e != ESP_OK) return e;
    size_t secs = s_eh_io->size / EH_SECTOR;
    if (secs > EH_MAX_SEC) secs = EH_MAX_SEC;      /* the area is 1 MB; never more than the index holds */
    s_eh_nrec = (int)secs * EH_PER_SECTOR;
    s_eh_newest = -1; s_eh_seq = 0; s_eh_count = 0; s_eh_oldest = 0;
    for (int i = 0; i < EH_MAX_SEC; i++) eh_idx_clear(i);
    uint32_t oldest_seq = UINT32_MAX;
    /* A sector per read: 256 reads for the whole area, not 32768. */
    eh_rec_t *sec = s_eh_sec;
    for (int s0 = 0; s0 < s_eh_nrec; s0 += EH_PER_SECTOR) {
        if (s_eh_io->read((size_t)s0 * EH_REC_SIZE, sec, sizeof(s_eh_sec)) != ESP_OK) continue;
        for (int k = 0; k < EH_PER_SECTOR; k++) {
            const eh_rec_t *r = &sec[k];
            if (!eh_rec_ok(r)) continue;
            s_eh_count++;
            eh_idx_add(s0 / EH_PER_SECTOR, r->t);
            if (s_eh_newest < 0 || r->seq > s_eh_seq) { s_eh_newest = s0 + k; s_eh_seq = r->seq; }
            if (r->seq < oldest_seq) { oldest_seq = r->seq; s_eh_oldest = r->t; }
        }
    }
    ESP_LOGI(EH_TAG, "%d Viertelstunden im Verlauf", s_eh_count);
    return ESP_OK;
}

static bool eh_blank(int slot)
{
    uint8_t b[EH_REC_SIZE];
    if (s_eh_io->read((size_t)slot * EH_REC_SIZE, b, sizeof(b)) != ESP_OK) return false;
    for (size_t i = 0; i < sizeof(b); i++) if (b[i] != 0xFF) return false;
    return true;
}

static esp_err_t eh_put_l(eh_rec_t *r)
{
    if (!s_eh_io || s_eh_nrec < EH_PER_SECTOR * 2) return ESP_ERR_INVALID_STATE;
    int  slot = s_eh_newest < 0 ? 0 : (s_eh_newest + 1) % s_eh_nrec;
    bool wrapped = false;
    /* Same rules as load_hist: a sector is wiped on entry (on the second
     * round that drops the oldest 128 quarter hours), a slot that is not
     * blank -- torn by a power loss -- is stepped over. */
    for (int guard = 0; guard < EH_PER_SECTOR; guard++) {
        if (slot % EH_PER_SECTOR == 0) {
            int lost = 0;
            eh_rec_t o;
            for (int i = slot; i < slot + EH_PER_SECTOR; i++) lost += eh_read_slot(i, &o);
            esp_err_t e = s_eh_io->erase((size_t)slot * EH_REC_SIZE, EH_SECTOR);
            if (e != ESP_OK) return e;
            eh_idx_clear(slot / EH_PER_SECTOR);
            s_eh_count -= lost;
            wrapped |= lost > 0;
            break;
        }
        if (eh_blank(slot)) break;
        slot = (slot + 1) % s_eh_nrec;
    }
    r->magic = EH_MAGIC; r->ver = EH_VER; r->seq = s_eh_seq + 1;
    r->sum = eh_rec_sum(r);
    esp_err_t e = s_eh_io->write((size_t)slot * EH_REC_SIZE, r, sizeof(*r));
    if (e != ESP_OK) return e;
    eh_rec_t chk;
    if (!eh_read_slot(slot, &chk) || memcmp(&chk, r, sizeof(*r)) != 0)
        return ESP_FAIL;      /* read back differs; the slot is skipped next time */
    s_eh_newest = slot; s_eh_seq = r->seq; s_eh_count++;
    eh_idx_add(slot / EH_PER_SECTOR, r->t);
    if (s_eh_count == 1) s_eh_oldest = r->t;
    if (wrapped) {
        eh_rec_t o;
        for (int k = 1; k <= s_eh_nrec; k++) {
            int i = (slot + k) % s_eh_nrec;
            if (eh_read_slot(i, &o)) { s_eh_oldest = o.t; break; }
        }
    }
    return ESP_OK;
}

/* ------------------------- collecting a slot ---------------------------- */

static uint16_t enc_soc(float v)
{
    if (!isfinite(v) || v < 0.0f || v > 100.0f) return EH_U16_NONE;
    return (uint16_t)lrintf(v * 10.0f);
}
static int16_t enc_i16(double v)
{
    if (!isfinite(v)) return EH_I16_NONE;
    if (v > 32000.0) v = 32000.0;
    if (v < -32000.0) v = -32000.0;
    return (int16_t)lrint(v);
}

static int64_t eh_floor(int64_t t) { return t - (((t % EH_SLOT_S) + EH_SLOT_S) % EH_SLOT_S); }

static void eh_reset_acc(int64_t slot)
{
    s_cur = slot;
    memset(s_sum, 0, sizeof(s_sum));
    memset(s_act_n, 0, sizeof(s_act_n));
    s_soc_deye = s_soc_byd = s_price = NAN;
    s_ticks = s_w = s_acting_n = s_paused_n = 0;
    s_mode = 0;
    memset(s_pair_n, 0, sizeof(s_pair_n));
    s_cov_s = 0;
    memset(s_byd_n, 0, sizeof(s_byd_n));
    memset(s_qcov, 0, sizeof(s_qcov));
    s_e_imp = s_e_exp = s_e_jimp = s_e_jexp = s_e_def = s_e_sur = 0.0;
}

/* `sec` seconds of the waiting sample go into the slot being collected: the
 * powers and the energies by sign as W x s, the votes as seconds.
 *
 * The grid's import and export are summed apart -- a mean lets them cancel --
 * once over all the time the grid was measured and once over the time PV and
 * house were measured too, because only values of the same seconds may be
 * compared with "the house without batteries". */
static void eh_add(const eh_pend_t *p, uint32_t sec)
{
    /* A quarter hour has 900 seconds. Samples stand for stretches that do not
     * overlap, so more could only come from a clock set back inside the slot
     * -- and must not turn into energy. */
    if (s_w + sec > EH_SLOT_S) sec = EH_SLOT_S - s_w;
    if (!sec) return;
    const eh_sample_t *s = &p->s;
    s_w = (uint16_t)(s_w + sec);
    const float v[4] = { s->deye_bat_w, s->grid_w, s->pv_w, s->house_w };
    for (int k = 0; k < 4; k++) if (isfinite(v[k])) { s_sum[k] += (double)v[k] * sec; s_qcov[k] += sec; }
    bool joint = isfinite(s->grid_w) && isfinite(s->pv_w) && isfinite(s->house_w);
    if (joint) s_cov_s += sec;
    if (isfinite(s->grid_w)) {
        double g = (double)s->grid_w * sec;
        if (g > 0) s_e_imp += g; else s_e_exp -= g;
        if (joint) {
            if (g > 0) s_e_jimp += g; else s_e_jexp -= g;
            double nb = ((double)s->house_w - (double)s->pv_w) * sec;
            if (nb > 0) s_e_def += nb; else s_e_sur -= nb;
        }
    }
    s_act_n[s->act <= 2 ? s->act : 3] = (uint16_t)(s_act_n[s->act <= 2 ? s->act : 3] + sec);
    if (s->acting) s_acting_n = (uint16_t)(s_acting_n + sec);
    if (s->paused) s_paused_n = (uint16_t)(s_paused_n + sec);
    s_pair_n[p->src][p->conf & 3] = (uint16_t)(s_pair_n[p->src][p->conf & 3] + sec);
    s_byd_n[p->byd] = (uint16_t)(s_byd_n[p->byd] + sec);
}

static unsigned enc_qcov(uint32_t s)
{
    if (s > EH_SLOT_S) s = EH_SLOT_S;
    return (s + EH_COV_STEP_S / 2) / EH_COV_STEP_S;
}

/* n bits at bit position pos of b[], lowest first. b[] is zero where put() writes. */
static void eh_bits_put(uint8_t *b, unsigned pos, unsigned n, uint32_t v)
{
    for (unsigned i = 0; i < n; i++, pos++)
        if ((v >> i) & 1u) b[pos >> 3] |= (uint8_t)(1u << (pos & 7));
}
static uint32_t eh_bits_get(const uint8_t *b, unsigned pos, unsigned n)
{
    uint32_t v = 0;
    for (unsigned i = 0; i < n; i++, pos++) v |= (uint32_t)((b[pos >> 3] >> (pos & 7)) & 1u) << i;
    return v;
}

/* Six energies in Ws into eh_side2_t.e[]: one unit of 2^scale Wh for all of
 * them, the finest that holds the largest. Not known: EH_E_NONE. */
static void enc_energies(uint8_t e[10], const double ws[EH_E_N], const bool known[EH_E_N])
{
    double wh[EH_E_N], top = 0.0;
    for (int k = 0; k < EH_E_N; k++) {
        wh[k] = known[k] && isfinite(ws[k]) && ws[k] > 0.0 ? ws[k] / 3600.0 : 0.0;
        if (wh[k] > top) top = wh[k];
    }
    unsigned sc = 0;
    while (sc < EH_E_SCALE_MAX && top / (double)(1u << sc) > (double)EH_E_MAX + 0.5) sc++;
    memset(e, 0, 10);
    eh_bits_put(e, 0, 2, sc);
    for (int k = 0; k < EH_E_N; k++) {
        uint32_t v = EH_E_NONE;
        if (known[k] && isfinite(ws[k])) {
            double q = wh[k] / (double)(1u << sc);
            v = q >= (double)EH_E_MAX ? EH_E_MAX : (uint32_t)lrint(q);
        }
        eh_bits_put(e, 2 + (unsigned)k * EH_E_BITS, EH_E_BITS, v);
    }
}

/* The second record of the slot being closed. Only after the main record is
 * in flash, and with that record's write order in it (`id`): one without the
 * other is never read, and neither is one with another's. */
static void eh_close_side(uint16_t id)
{
    eh_side2_t p;
    memset(&p, 0, sizeof(p));
    /* The BYD order seen longest; ties as for the Deye: the worse
     * confirmation, then the higher source. Time without one only wins alone. */
    int best = 0;
    uint16_t most = 0;
    for (int k = 1; k < 256; k++) {
        uint16_t nn = s_byd_n[k];
        if (!nn) continue;
        int c = (k >> 4) & 3, bc = (best >> 4) & 3;
        if (nn > most || (nn == most && (c > bc || (c == bc && (k & 15) > (best & 15))))) { most = nn; best = k; }
    }
    p.byd = (uint8_t)best;
    /* s_qcov[] is in the order of s_sum[]: battery, grid, PV, house. */
    const uint32_t q[EH_Q_N] = { [EH_Q_GRID] = s_qcov[1], [EH_Q_PV] = s_qcov[2],
                                 [EH_Q_HOUSE] = s_qcov[3], [EH_Q_BAT] = s_qcov[0] };
    uint32_t bits = 0;
    for (int k = 0; k < EH_Q_N; k++) bits |= (uint32_t)enc_qcov(q[k]) << (6 * k);
    p.cov[0] = (uint8_t)bits; p.cov[1] = (uint8_t)(bits >> 8); p.cov[2] = (uint8_t)(bits >> 16);
    p.id = id;
    bool grid = s_qcov[1] > 0, joint = s_cov_s > 0;
    const double ws[EH_E_N]    = { s_e_imp, s_e_exp, s_e_jimp, s_e_jexp, s_e_def, s_e_sur };
    const bool   known[EH_E_N] = { grid, grid, joint, joint, joint, joint };
    enc_energies(p.e, ws, known);
    esp_err_t e = em_side_put(ES_RING_SLOT, s_cur, EH_SIDE_PVER, &p, sizeof(p));
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE)
        ESP_LOGW(EH_TAG, "Beiwerk der Viertelstunde nicht gespeichert: %s", esp_err_to_name(e));
}

static void eh_close_slot(void)
{
    if (!s_cur || !s_ticks) return;
    static eh_rec_t r;
    memset(&r, 0, sizeof(r));
    r.t        = (uint32_t)s_cur;
    r.deye_soc = enc_soc(s_soc_deye);
    r.byd_soc  = enc_soc(s_soc_byd);
    int16_t *w[4] = { &r.deye_bat_w, &r.grid_w, &r.pv_w, &r.house_w };
    /* The mean over the quantity's own measured time: every sample weighs as
     * long as it stood, so ticks at uneven distances do not bend it. */
    for (int k = 0; k < 4; k++) *w[k] = s_qcov[k] ? enc_i16(s_sum[k] / (double)s_qcov[k]) : EH_I16_NONE;
    r.price = enc_i16(isfinite(s_price) ? s_price * 100.0 : NAN);
    /* The action that was planned for most of the slot (replans move it). */
    int best = 3;
    for (int a = 0; a < 3; a++) if (s_act_n[a] > s_act_n[best]) best = a;
    r.act   = best == 3 ? EH_ACT_NONE : (uint8_t)best;
    /* Source and confirmation: the pair that was seen longest. A tie goes to
     * the worse confirmation (the higher code), then to the higher source
     * code. Time without a recorded order (0, 0) only wins when there was
     * nothing else. */
    int src = EH_SRC_UNKNOWN, conf = EH_CONF_UNKNOWN;
    uint16_t most = 0;
    for (int k = 0; k <= EH_SRC_MAX; k++)
        for (int q = 0; q < 4; q++) {
            if (!k && !q) continue;
            uint16_t nn = s_pair_n[k][q];
            if (!nn) continue;
            if (nn > most || (nn == most && (q > conf || (q == conf && k > src)))) { most = nn; src = k; conf = q; }
        }
    uint32_t cov = s_cov_s > EH_SLOT_S ? EH_SLOT_S : s_cov_s;
    r.mode  = (uint8_t)((s_mode & EH_MODE_MASK) |
                        ((1u + (cov + EH_COV_STEP_S / 2) / EH_COV_STEP_S) << EH_COV_SH));
    r.flags = (uint8_t)((s_acting_n * 2 > s_w ? EH_F_ACTING : 0) |
                        (s_paused_n * 2 > s_w ? EH_F_PAUSED : 0) |
                        (conf << EH_FL_CONF_SH) | (src << EH_FL_SRC_SH));
    esp_err_t e = eh_put_l(&r);
    if (e != ESP_OK) ESP_LOGW(EH_TAG, "Viertelstunde nicht gespeichert: %s", esp_err_to_name(e));
    else             eh_close_side((uint16_t)r.seq);
}

static void em_hist_tick_l(int64_t now, const eh_sample_t *s)
{
    int64_t  slot = eh_floor(now);
    uint32_t tail = 0;       /* seconds the waiting sample stood beyond the end of its slot */
    bool     same = false;
    /* This tick tells how long the sample before it stood (em_hist.h). */
    if (s_pend_t) {
        int64_t dt = now - s_pend_t;
        if (dt == 0) {
            same = true;                    /* the same instant again: no time passed */
        } else {
            if (dt > 0 && s_cur && s_cur == eh_floor(s_pend_t)) {
                int64_t end = dt > EH_COV_GAP_S ? s_pend_t + EH_COV_TICK_S : now;
                int64_t b   = s_cur + EH_SLOT_S;
                eh_add(&s_pend, (uint32_t)((end < b ? end : b) - s_pend_t));
                /* What lies behind the boundary belongs to the next quarter
                 * hour -- when that is the one beginning now. */
                if (end > b && slot == b) tail = (uint32_t)(end - b);
            }
            s_pend_t = 0;                   /* dt < 0, clock set back: it stood for nothing */
        }
    }
    if (slot != s_cur) {
        eh_close_slot();
        eh_reset_acc(slot);
        if (tail) eh_add(&s_pend, tail);
    }
    if (!s) { s_pend_t = 0; return; }       /* nothing known from here on */
    if (s_ticks < UINT16_MAX) s_ticks++;
    if (same) {
        /* A second round in the same second (the manager is also woken on
         * request) is one sample with the first: what it measured replaces
         * what waits, a value it lacks stays. */
        float *d[4] = { &s_pend.s.deye_bat_w, &s_pend.s.grid_w, &s_pend.s.pv_w, &s_pend.s.house_w };
        const float v[4] = { s->deye_bat_w, s->grid_w, s->pv_w, s->house_w };
        for (int k = 0; k < 4; k++) if (isfinite(v[k])) *d[k] = v[k];
        s_pend.s.act = s->act; s_pend.s.mode = s->mode;
        s_pend.s.acting = s->acting; s_pend.s.paused = s->paused;
    } else {
        s_pend.s = *s;
        s_pend_t = now;
    }
    s_pend.src = s_src; s_pend.conf = s_conf; s_pend.byd = s_byd_ord;
    /* SoC: the last value of the slot, like the plan's soc_end. The price is
     * the one of the slot's own samples -- never one carried in from before:
     * a quarter hour nobody had a price for is stored without one. */
    if (isfinite(s->deye_soc)) s_soc_deye = s->deye_soc;
    if (isfinite(s->byd_soc))  s_soc_byd  = s->byd_soc;
    if (isfinite(s->price_ct)) s_price    = s->price_ct;
    s_mode = s->mode;
}

/* ------------------------------- reading -------------------------------- */

static float dec_soc(uint16_t v) { return v == EH_U16_NONE ? NAN : v / 10.0f; }
static float dec_i16(int16_t v, float scale) { return v == EH_I16_NONE ? NAN : v / scale; }

static float dec_wh(uint16_t v) { return v == EH_WH_NONE ? NAN : (float)v; }
static float dec_energy(const uint8_t e[10], int k)
{
    uint32_t v = eh_bits_get(e, 2 + (unsigned)k * EH_E_BITS, EH_E_BITS);
    return v == EH_E_NONE ? NAN : (float)(v << eh_bits_get(e, 0, 2));
}

typedef struct { int64_t t0; int n; eh_slot_t *out; } eh_side_ctx_t;

/* What both payload versions have in common: the BYD order and the times. */
static void eh_side_head(eh_slot_t *o, uint8_t byd, const uint8_t cov[3])
{
    o->side     = true;
    o->byd_src  = byd & 0x0F;
    o->byd_conf = (byd >> 4) & 0x03;
    o->byd_kind = (byd >> 6) & 0x03;
    uint32_t bits = (uint32_t)cov[0] | (uint32_t)cov[1] << 8 | (uint32_t)cov[2] << 16;
    for (int q = 0; q < EH_Q_N; q++) {
        unsigned cc = (bits >> (6 * q)) & 0x3F;
        o->cov_q[q] = cc > EH_SLOT_S / EH_COV_STEP_S ? 0 : (uint16_t)(cc * EH_COV_STEP_S);
    }
}

/* em_side_each(): newest first, so the first record seen for a slot wins. */
static void eh_side_cb(int64_t t, uint8_t pver, const uint8_t *payload, void *ctx)
{
    const eh_side_ctx_t *c = ctx;
    int64_t k = (t - c->t0) / EH_SLOT_S;
    if ((pver != EH_SIDE_PVER && pver != EH_SIDE_PVER_V1) || (t - c->t0) % EH_SLOT_S || k < 0 || k >= c->n) return;
    eh_slot_t *o = &c->out[k];
    if (!o->valid || o->side) return;         /* never without its main record */
    if (pver == EH_SIDE_PVER) {
        eh_side2_t p;
        memcpy(&p, payload, sizeof(p));
        /* Only with the main record it was written with. The same slot time
         * can be in flash twice (clock set back); when the later writing lost
         * its second record -- power cut between the two writes, or the write
         * failed -- the earlier one's is still there under the same time and
         * must not be shown next to values it does not describe. */
        if (p.id != o->rec_id) return;
        eh_side_head(o, p.byd, p.cov);
        o->imp_wh  = dec_energy(p.e, 0); o->exp_wh  = dec_energy(p.e, 1);
        o->jimp_wh = dec_energy(p.e, 2); o->jexp_wh = dec_energy(p.e, 3);
        o->def_wh  = dec_energy(p.e, 4); o->sur_wh  = dec_energy(p.e, 5);
        return;
    }
    /* Version 1 names no main record: by the slot time, as build 439 read it. */
    eh_side_t p;
    memcpy(&p, payload, sizeof(p));
    eh_side_head(o, p.byd, p.cov);
    o->imp_wh  = dec_wh(p.imp);  o->exp_wh  = dec_wh(p.exp);
    o->jimp_wh = dec_wh(p.jimp); o->jexp_wh = dec_wh(p.jexp);
    o->def_wh  = dec_wh(p.def);  o->sur_wh  = dec_wh(p.sur);
}

static void eh_slot_blank(eh_slot_t *o)
{
    memset(o, 0, sizeof(*o));
    o->act = EH_ACT_NONE;
    o->deye_soc = o->byd_soc = o->deye_bat_w = o->grid_w = NAN;
    o->pv_w = o->house_w = o->price_ct = NAN;
    o->imp_wh = o->exp_wh = o->jimp_wh = o->jexp_wh = o->def_wh = o->sur_wh = NAN;
}

static int em_hist_range_l(int64_t t0, int n, eh_slot_t *out)
{
    t0 = eh_floor(t0);
    for (int i = 0; i < n; i++) eh_slot_blank(&out[i]);
    if (!s_eh_io || s_eh_newest < 0 || n <= 0) return 0;
    /* Sector by sector, backwards from the one written last, and backwards
     * within each: that is newest first all the way round the ring, so the
     * first record seen for a slot wins (a slot written twice after a clock
     * jump keeps the later one). Only sectors whose time span touches the
     * range are read -- one 4 kB read each, however old the range is. The
     * span is a plain min/max, so gaps and clocks that jumped back cost at
     * most a sector read too many. */
    int64_t t1 = t0 + (int64_t)n * EH_SLOT_S;
    int found = 0, nsec = s_eh_nrec / EH_PER_SECTOR, sec_new = s_eh_newest / EH_PER_SECTOR;
    for (int back = 0; back < nsec && found < n; back++) {
        int sc = ((sec_new - back) % nsec + nsec) % nsec;
        if (s_eh_tmin[sc] > s_eh_tmax[sc]) continue;                    /* empty */
        if ((int64_t)s_eh_tmax[sc] < t0 || (int64_t)s_eh_tmin[sc] >= t1) continue;
        if (s_eh_io->read((size_t)sc * EH_SECTOR, s_eh_sec, sizeof(s_eh_sec)) != ESP_OK) continue;
        for (int j = EH_PER_SECTOR - 1; j >= 0; j--) {
            const eh_rec_t *r = &s_eh_sec[j];
            if (!eh_rec_ok(r) || (int64_t)r->t < t0 || (int64_t)r->t >= t1) continue;
            int64_t k = ((int64_t)r->t - t0) / EH_SLOT_S;
            if (out[k].valid) continue;
            eh_slot_t *o = &out[k];
            o->valid      = true;
            o->rec_id     = (uint16_t)r->seq;
            o->act        = r->act;
            o->mode       = r->mode & EH_MODE_MASK;
            o->flags      = r->flags & EH_FL_LEGACY;
            o->src        = (uint8_t)(r->flags >> EH_FL_SRC_SH);
            o->conf       = (r->flags >> EH_FL_CONF_SH) & 0x03;
            unsigned cc   = r->mode >> EH_COV_SH;
            o->cov_known  = cc >= 1 && cc <= 1 + EH_SLOT_S / EH_COV_STEP_S;
            o->cov_s      = o->cov_known ? (uint16_t)((cc - 1) * EH_COV_STEP_S) : 0;
            o->deye_soc   = dec_soc(r->deye_soc);
            o->byd_soc    = dec_soc(r->byd_soc);
            o->deye_bat_w = dec_i16(r->deye_bat_w, 1.0f);
            o->grid_w     = dec_i16(r->grid_w, 1.0f);
            o->pv_w       = dec_i16(r->pv_w, 1.0f);
            o->house_w    = dec_i16(r->house_w, 1.0f);
            o->price_ct   = dec_i16(r->price, 100.0f);
            found++;
        }
    }
    if (found) {
        eh_side_ctx_t c = { t0, n, out };
        em_side_each(ES_RING_SLOT, t0, t1, eh_side_cb, &c);
    }
    return found;
}

/* -------------------------------- public -------------------------------- */

esp_err_t em_hist_init(void)
{
    if (!eh_lock()) return ESP_ERR_TIMEOUT;
    esp_err_t r = em_hist_init_l();
    eh_unlock();
    return r;
}

void em_hist_tick(int64_t now, const eh_sample_t *s)
{
    if (!eh_lock()) return;
    em_hist_tick_l(now, s);
    eh_unlock();
}

void em_hist_set_order(uint8_t src, uint8_t conf)
{
    if (!eh_lock()) return;
    s_src  = src <= EH_SRC_MAX ? src : EH_SRC_UNKNOWN;
    s_conf = conf <= EH_CONF_FAILED ? conf : EH_CONF_UNKNOWN;
    eh_unlock();
}

void em_hist_set_byd_order(uint8_t src, uint8_t conf, uint8_t kind)
{
    if (!eh_lock()) return;
    if (src > EH_BSRC_MAX || conf > EH_CONF_FAILED || kind > EH_BKIND_DISCHARGE) s_byd_ord = 0;
    else s_byd_ord = (uint8_t)(src | conf << 4 | kind << 6);
    eh_unlock();
}

int em_hist_range(int64_t t0, int n, eh_slot_t *out)
{
    if (!out || n <= 0) return 0;
    if (!eh_lock()) {
        for (int i = 0; i < n; i++) eh_slot_blank(&out[i]);
        return 0;
    }
    int r = em_hist_range_l(t0, n, out);
    eh_unlock();
    return r;
}

int em_hist_count(int64_t *oldest)
{
    if (!eh_lock()) { if (oldest) *oldest = 0; return 0; }
    int r = s_eh_count;
    if (oldest) *oldest = r ? s_eh_oldest : 0;
    eh_unlock();
    return r;
}
