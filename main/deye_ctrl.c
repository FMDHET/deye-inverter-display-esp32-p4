#include "deye_ctrl.h"
#include "modbus_rtu.h"
#include "nvs_store.h"
#include "ctl_log.h"

#include "esp_log.h"
#include "esp_timer.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

static const char *TAG = "deye_ctrl";

/* Deye SG04LP3 control registers (write via FC16 over the RTU master bus). */
#define REG_WORK_MODE   142     /* 2 = Zero Export to CT, 3 = Selling First */
#define REG_SELL_POWER  143     /* Max Sell Power (W)                       */
#define REG_NORMAL_126  126     /* additional Normal-mode reset registers    */
#define REG_NORMAL_127  127
#define REG_NORMAL_128  128
/* DEYE_POWER_MIN/MAX live in deye_ctrl.h (shared with the UI and MQTT). */

/* The order in force: what was asked for, by whom, and when. Changed by any
 * task (display, MQTT, web, energy manager, SLS guard) and read by the writer
 * task, so it is handed over as ONE value under s_mux -- mode, power, target
 * and the "write the whole set" flag used to be set one by one, and a mode
 * change arriving between the writer's read and its clear of the flag could
 * be reduced to a power-only write.
 *   user_power_w = what the user set (slider/MQTT); never changed by the guard.
 *   power_w      = what is requested from the inverter (may be throttled). */
typedef struct {
    deye_mode_t mode;
    int         power_w;
    int         user_power_w;
    uint8_t     charge_soc;     /* SoC a forced charge stops at              */
    uint8_t     floor_soc;      /* SoC a forced discharge ends at, watched by
                                 * the writer itself (0 = none)              */
    uint32_t    limit_s;        /* how long the mode may last                */
    uint32_t    mode_ms;        /* when it was applied (uptime ms)           */
    uint32_t    seq;            /* running number of the order               */
    uint32_t    rev;            /* version of its set-points (power, target):
                                 * a retune keeps seq and raises rev, so a
                                 * confirmation can be told from the one for
                                 * the values before it                      */
    deye_src_t  src;
    bool        full;           /* the whole register set is still to write  */
} order_t;

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static order_t s_o = {
    .mode = DEYE_MODE_NORMAL, .power_w = 5000, .user_power_w = 5000,
    .charge_soc = 99, .limit_s = DEYE_FORCE_MAX_S,
};
static TaskHandle_t         s_task;
static bool                 s_task_ok;

/* Result of the last write round (written by the writer task only). */
static volatile uint8_t     s_checked, s_failed;
static volatile uint16_t    s_fail_reg;
static volatile bool        s_mode_ok;        /* the full set for s_o.seq held */
static volatile int         s_confirmed_w = -1;   /* power the inverter confirmed */
/* Which VERSION of the set-points the inverter confirmed / refused, and the
 * target SoC read back with it. "Confirmed" used to compare mode and watts
 * only: a target raised from 60 to 80 % at an unchanged 3 kW showed the new
 * target next to the old success while the write was still to come. */
#define REV_NONE 0xFFFFFFFFu
static volatile uint32_t    s_conf_rev = REV_NONE, s_fail_rev = REV_NONE;
static volatile uint8_t     s_conf_soc;
static volatile bool        s_busy;           /* the writer is on the bus      */
/* The last power the inverter READ BACK for the order in force, and when
 * (D4). Unlike s_confirmed_w it survives a failed later round: the SLS guard
 * needs to tell "requested" from "what the inverter last proved to hold". */
static volatile int         s_last_conf_w = -1;
static volatile uint32_t    s_last_conf_ms;
/* A retry of set-points alone (A3) writes for exactly this version of this
 * order; ensure() stops writing the moment the order in force is another. */
static volatile bool        s_only_armed;
static volatile uint32_t    s_only_seq, s_only_rev;
/* A forced mode whose full sequence did not confirm is completed, not left
 * half-way: the writer comes back (reading first), 10 s apart at first, then
 * once a minute. Until it holds, no power-only write is issued. */
static volatile uint16_t    s_retry_tries;
static volatile uint32_t    s_retry_next_ms;
/* The DEVICE an intervention belongs to: RTU bus and slave id at the moment
 * the forced mode was stored. While a forced mode is in force or Normal is
 * owed the RTU configuration may not move the control target
 * (modbus_rtu_deye_target_lock); a target that differs after a restart is
 * not written to on our own -- Normal for inverter B does not undo A. */
static volatile uint8_t     s_tgt_bus = 0xFF, s_tgt_slave = 0xFF;
static volatile bool        s_tgt_moved;
/* Serialises the stored marker with the order it belongs to (1.1): storing a
 * new forced mode + placing its order, and "Normal confirmed -> clear the
 * marker", must not interleave. */
static SemaphoreHandle_t    s_marker_lock;
static void marker_lock(void)   { if (s_marker_lock) xSemaphoreTake(s_marker_lock, portMAX_DELAY); }
static void marker_unlock(void) { if (s_marker_lock) xSemaphoreGive(s_marker_lock); }
/* Register writes issued since boot -- the settings sit in the inverter's
 * EEPROM, so this counts wear (see deye_ctrl_status_t.writes). */
static volatile uint32_t    s_writes;

/* Normal is OWED: it was asked for (a person, the time limit, a restart that
 * found a forced mode stored) and the inverter has not confirmed it. The
 * stored mode in NVS stays until it does, so the debt survives a restart;
 * the writer retries on its own -- every 10 s at first, then once a minute,
 * for as long as it takes. A retry READS first and writes only what differs:
 * a dead bus costs a timeout, not EEPROM cycles. */
static volatile bool        s_owed;
static volatile uint8_t     s_owed_mode;
static volatile uint16_t    s_owed_tries;
static volatile uint32_t    s_owed_since_ms, s_owed_next_ms;
#define DEYE_UNDO_TRIES     6            /* quick 10-s retries before the slow ones */
#define DEYE_OWED_FAST_MS   10000u
#define DEYE_OWED_SLOW_MS   60000u

static uint32_t now_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

/* F03: the writer's heartbeat. An order is only worth accepting while the
 * task that writes it, ends it at its time limit and watches a discharge's
 * floor exists and comes round. Beaten when the task is created (it runs at
 * once), at the top of every pass and before every register step -- a round
 * on a dead bus takes its time, and that is no standstill. Older than
 * DEYE_WRITER_STALE_MS (the SoC deadline, and what ota.c allows the energy
 * manager's loop): the writer counts as gone and new forced orders are
 * refused. Normal and what is owed need no heartbeat. */
#define DEYE_WRITER_STALE_MS 120000u
static volatile bool        s_beat_ok;        /* the writer was seen alive at least once */
static volatile uint32_t    s_beat_ms;
static void writer_beat(void) { s_beat_ms = now_ms(); s_beat_ok = true; }
static bool writer_alive(void)
{
    return s_beat_ok && (uint32_t)(now_ms() - s_beat_ms) <= DEYE_WRITER_STALE_MS;
}

/* F02: the device a Normal may be WRITTEN to (RTU bus, slave id; 0xFF =
 * none). A Normal that takes a forced mode back belongs to the device that
 * mode was written to (s_held: something of ours is, or may still be, in an
 * inverter). An isolated Normal -- nothing of ours anywhere -- belongs to the
 * control target of the moment it was given; given without one it ends the
 * local request and is never written. No round, first or retried, touches
 * another device: without a master the first round used to time out, stay
 * owed, and write its 17 registers into whichever inverter was set up later.
 * s_unchk (deye_unchk_t) is why the Normal in force is not being written. */
static volatile uint8_t     s_nb_bus = 0xFF, s_nb_slave = 0xFF;
static volatile bool        s_held;
static volatile uint8_t     s_unchk;

/* F03: the floor of a forced discharge is watched by the writer too -- the
 * energy manager's task, which runs deye_force_tick(), may be gone. Uptime of
 * the last VALID SoC measurement (set when the order was accepted, renewed by
 * every valid one), and the last order the writer ended on its own (under
 * s_mux, written in the step that replaces the order). */
static volatile uint32_t    s_soc_ok_ms;
static volatile uint32_t    s_end_seq;
static volatile uint8_t     s_end_why;

static order_t order_get(void)
{
    portENTER_CRITICAL(&s_mux);
    order_t o = s_o;
    portEXIT_CRITICAL(&s_mux);
    return o;
}

const char *deye_ctrl_mode_name(deye_mode_t m)
{
    switch (m) {
    case DEYE_MODE_FORCE_CHARGE:    return "Forced-Charge";
    case DEYE_MODE_FORCE_DISCHARGE: return "Forced-Discharge";
    case DEYE_MODE_NORMAL:
    default:                        return "Normal";
    }
}

static const char *mode_de(deye_mode_t m)
{
    switch (m) {
    case DEYE_MODE_FORCE_CHARGE:    return "Zwangsladen";
    case DEYE_MODE_FORCE_DISCHARGE: return "Zwangsentladen";
    default:                        return "Normal";
    }
}

const char *deye_ctrl_src_name(deye_src_t s)
{
    switch (s) {
    case DEYE_SRC_DISPLAY:   return "Display";
    case DEYE_SRC_MQTT:      return "MQTT";
    case DEYE_SRC_WEB:       return "Web";
    case DEYE_SRC_THRESHOLD: return "Preisschwelle";
    case DEYE_SRC_PLAN:      return "Ladeplan";
    case DEYE_SRC_SWEEP:     return "Leistungsdurchlauf";
    case DEYE_SRC_SYSTEM:    return "Zeitablauf";
    default:                 return "-";
    }
}

deye_mode_t deye_ctrl_get_mode(void)       { return order_get().mode; }
int         deye_ctrl_get_power(void)      { return order_get().power_w; }
int         deye_ctrl_get_user_power(void) { return order_get().user_power_w; }
uint32_t    deye_ctrl_get_seq(void)        { return order_get().seq; }
deye_src_t  deye_ctrl_get_source(void)     { return order_get().src; }
int         deye_ctrl_started(void)        { return s_task_ok; }

/* --------------------------- register access ---------------------------
 * Runs on the deye_ctrl task (NOT the LVGL task): modbus_rtu_deye_write()
 * blocks until the RTU master bus serves the request. */

#define ENSURE_MAX 12

/* False once the order the running retry belongs to has been replaced or
 * retuned: its values are then someone else's past, not to be written. */
static bool still_wanted(void)
{
    if (!s_only_armed) return true;
    portENTER_CRITICAL(&s_mux);
    bool same = s_o.seq == s_only_seq && s_o.rev == s_only_rev;
    portEXIT_CRITICAL(&s_mux);
    return same;
}

static void note_fail(uint16_t reg)
{
    if (!s_fail_reg) s_fail_reg = reg;
}

/* Read n registers. A model that refuses the block is asked one by one. */
static int read_block(uint16_t first, int n, uint16_t *out)
{
    int rc = modbus_rtu_deye_read(first, (uint16_t)n, out);
    if (rc == 0 || n == 1) return rc;
    for (int i = 0; i < n; i++) {
        rc = modbus_rtu_deye_read((uint16_t)(first + i), 1, &out[i]);
        if (rc != 0) return rc;
    }
    return 0;
}

/* Bring the n registers from `first` to `want` and prove it.
 *
 * Reads them, writes only those that differ, reads them back. Every register
 * of a mode is confirmed this way -- the time-of-use arrays used to be written
 * blind, so a single failed "grid charge off" could hide behind a confirmed
 * work mode. Writing only what differs also spares the inverter's EEPROM: a
 * Normal on an inverter that is already normal costs four reads and no write.
 *
 * blind: write everything even if the first read failed (the first attempt of
 * an order). Without it a failed read leaves the registers alone -- the bus is
 * down, and the retry comes back.
 * Returns the number of registers NOT confirmed (0 = all hold). */
static int ensure(uint16_t first, const uint16_t *want, int n, bool blind)
{
    uint16_t have[ENSURE_MAX];
    if (n > ENSURE_MAX) n = ENSURE_MAX;
    writer_beat();                      /* on the bus is not standing still */
    bool known = read_block(first, n, have) == 0;
    if (!known && !blind) {
        s_checked += (uint8_t)n; s_failed += (uint8_t)n;
        note_fail(first);
        ESP_LOGE(TAG, "reg%u..%u: cannot be read -- left alone", first, first + n - 1);
        return n;
    }
    int wrote = 0;
    for (int i = 0; i < n; i++) {
        if (known && have[i] == want[i]) continue;
        if (!still_wanted()) {
            s_checked += (uint8_t)n; s_failed += (uint8_t)n;
            note_fail((uint16_t)(first + i));
            ESP_LOGW(TAG, "reg%u: retry dropped, a newer order is in force", first + i);
            return n;
        }
        s_writes++;
        wrote++;
        int rc = modbus_rtu_deye_write((uint16_t)(first + i), want[i]);
        if (rc != 0) {
            ESP_LOGE(TAG, "reg%u = %u: write failed (rc=%d)", first + i, want[i], rc);
            break;                      /* the read-back below says what holds */
        }
    }
    if (!wrote) { s_checked += (uint8_t)n; return 0; }

    if (read_block(first, n, have) != 0) {
        s_checked += (uint8_t)n; s_failed += (uint8_t)n;
        note_fail(first);
        ESP_LOGE(TAG, "reg%u..%u: written, but read-back failed", first, first + n - 1);
        return n;
    }
    int bad = 0;
    for (int i = 0; i < n; i++) {
        if (have[i] == want[i]) continue;
        bad++;
        note_fail((uint16_t)(first + i));
        ESP_LOGE(TAG, "reg%u = %u: inverter reports %u -- NOT applied", first + i, want[i], have[i]);
    }
    s_checked += (uint8_t)n; s_failed += (uint8_t)bad;
    if (!bad) ESP_LOGI(TAG, "reg%u..%u verified (%d written)", first, first + n - 1, wrote);
    return bad;
}

static int ensure1(uint16_t reg, uint16_t val, bool blind)
{
    return ensure(reg, &val, 1, blind);
}

/* A step that was NOT attempted because the one before it failed. */
static void skipped(uint16_t reg)
{
    s_checked++; s_failed++;
    note_fail(reg);
    ESP_LOGE(TAG, "reg%u: not written, the step before it did not confirm", reg);
}

/* The fixed Normal profile of this plant (wiki: Deye-Steuerung). */
#define NORMAL_SELL_W   20000
static const uint16_t k_normal_tou[12] = { 13, 13, 13, 13, 13, 13,   /* 166-171 SoC set-points   */
                                           0, 0, 0, 0, 0, 0 };       /* 172-177 grid charge OFF  */
static const uint16_t k_normal_chg[3]  = { 5000, 10, 40 };           /* 126, 127, 128            */

/* ------------------- the operator's own Normal profile -------------------
 * See deye_ctrl.h for the rules. Value order: 142, 143, 126-128, 166-177. */
static const uint16_t k_np_reg[DEYE_NORMAL_ROWS] = {
    REG_WORK_MODE, REG_SELL_POWER, REG_NORMAL_126, REG_NORMAL_127, REG_NORMAL_128,
    166, 167, 168, 169, 170, 171, 172, 173, 174, 175, 176, 177,
};
static const struct { uint16_t lo, hi; } k_np_range[DEYE_NORMAL_ROWS] = {
    { 2, 2 }, { 0, NORMAL_SELL_W }, { 0, 20000 }, { 0, 100 }, { 0, 400 },
    { 5, 100 }, { 5, 100 }, { 5, 100 }, { 5, 100 }, { 5, 100 }, { 5, 100 },
    { 0, 1 }, { 0, 1 }, { 0, 1 }, { 0, 1 }, { 0, 1 }, { 0, 1 },
};
#define NP_GRID_FIRST 11                 /* index of 172: grid charge, kept 0 */

/* What NVS holds ("dnprof"). The first byte is the version: a record this
 * firmware does not know is left where it is and ignored. */
#define NPROF_VER 1
typedef struct __attribute__((packed)) {
    uint8_t  ver;
    uint8_t  bus, slave;
    uint8_t  sn_len;                     /* 0 = no serial, else DEYE_NPROF_SN_LEN */
    char     sn[DEYE_NPROF_SN_LEN];
    uint16_t val[DEYE_NORMAL_ROWS];
} nprof_blob_t;
_Static_assert(sizeof(nprof_blob_t) == 48, "the stored Normal profile is 48 bytes");

static deye_nprof_t     s_np;            /* under s_mux */
static bool             s_np_stored, s_np_foreign, s_np_loaded;
static volatile uint8_t s_np_last, s_np_last_valid, s_np_logged = 0xFF;
/* The last read that may be saved: values, the order number it was read
 * under, when, and the token the operator's confirmation must carry. */
static deye_nprof_t     s_np_cand;
static uint32_t         s_np_cand_token, s_np_cand_seq, s_np_cand_ms, s_np_nonce;

static void np_fixed(uint16_t v[DEYE_NORMAL_ROWS])
{
    v[0] = 2;
    v[1] = NORMAL_SELL_W;
    for (int i = 0; i < 3; i++)  v[2 + i] = k_normal_chg[i];
    for (int i = 0; i < 12; i++) v[5 + i] = k_normal_tou[i];
}

static bool np_sn_char(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

/* A profile that may be written: every value in its range, grid charge off,
 * a serial that is either absent or ten plain characters. Asked at every door
 * (take-over, load from NVS, import) and once more before each Normal. */
static bool np_valid(const deye_nprof_t *p)
{
    for (int i = 0; i < DEYE_NORMAL_ROWS; i++)
        if (p->val[i] < k_np_range[i].lo || p->val[i] > k_np_range[i].hi) return false;
    for (int i = NP_GRID_FIRST; i < DEYE_NORMAL_ROWS; i++)
        if (p->val[i] != 0) return false;
    size_t n = strnlen(p->sn, sizeof(p->sn));
    if (n != 0 && n != DEYE_NPROF_SN_LEN) return false;
    for (size_t i = 0; i < n; i++) if (!np_sn_char(p->sn[i])) return false;
    return true;
}

/* Once per boot, and not at all while the store is unreadable (it may be
 * rescued later; until then the fixed profile applies). */
static void np_load(void)
{
    if (s_np_loaded || nvs_store_degraded()) return;
    nprof_blob_t b;
    deye_nprof_t p;
    memset(&b, 0, sizeof(b));
    memset(&p, 0, sizeof(p));
    bool ok = false, foreign = false;
    if (nvs_store_get_deye_nprof(&b, sizeof(b)) == ESP_OK) {
        p.bus = b.bus; p.slave = b.slave;
        if (b.sn_len == DEYE_NPROF_SN_LEN) memcpy(p.sn, b.sn, DEYE_NPROF_SN_LEN);
        memcpy(p.val, b.val, sizeof(p.val));
        ok = b.ver == NPROF_VER && (b.sn_len == 0 || b.sn_len == DEYE_NPROF_SN_LEN) && np_valid(&p);
        foreign = !ok;
        if (foreign) ESP_LOGW(TAG, "stored Normal profile (version %u) not usable -- fixed profile", (unsigned)b.ver);
    }
    portENTER_CRITICAL(&s_mux);
    if (!s_np_loaded) {
        s_np = p; s_np_stored = ok; s_np_foreign = foreign; s_np_loaded = true;
    }
    portEXIT_CRITICAL(&s_mux);
}

static esp_err_t np_store(const deye_nprof_t *p)
{
    nprof_blob_t b;
    memset(&b, 0, sizeof(b));
    b.ver = NPROF_VER; b.bus = p->bus; b.slave = p->slave;
    if (p->sn[0]) { b.sn_len = DEYE_NPROF_SN_LEN; memcpy(b.sn, p->sn, DEYE_NPROF_SN_LEN); }
    memcpy(b.val, p->val, sizeof(b.val));
    esp_err_t e = nvs_store_set_deye_nprof(&b, sizeof(b));
    if (e != ESP_OK) return e;
    portENTER_CRITICAL(&s_mux);
    s_np = *p; s_np_stored = true; s_np_foreign = false; s_np_loaded = true;
    portEXIT_CRITICAL(&s_mux);
    return ESP_OK;
}

/* The inverter's serial number: ten characters in registers 3-7. Read only,
 * one request; anything but ten plain characters counts as "not readable". */
static bool np_read_serial(char sn[DEYE_NPROF_SN_LEN + 1])
{
    uint16_t r[5];
    memset(sn, 0, DEYE_NPROF_SN_LEN + 1);
    if (modbus_rtu_deye_read(3, 5, r) != 0) return false;
    char t[DEYE_NPROF_SN_LEN];
    for (int i = 0; i < 5; i++) {
        t[2 * i]     = (char)(r[i] >> 8);
        t[2 * i + 1] = (char)(r[i] & 0xFF);
    }
    for (int i = 0; i < DEYE_NPROF_SN_LEN; i++) if (!np_sn_char(t[i])) return false;
    memcpy(sn, t, DEYE_NPROF_SN_LEN);
    return true;
}

/* Which values does Normal write NOW? The own profile only for the device it
 * was taken from; in every doubt the fixed one. bus: compare the serial on
 * the bus as well (the writer and the preview do, the status does not). */
static uint8_t np_pick(uint16_t v[DEYE_NORMAL_ROWS], bool bus)
{
    np_fixed(v);
    if (nvs_store_degraded()) return DEYE_NP_DEGRADED;
    np_load();
    portENTER_CRITICAL(&s_mux);
    deye_nprof_t p = s_np;
    bool stored = s_np_stored, foreign = s_np_foreign;
    portEXIT_CRITICAL(&s_mux);
    if (!stored) return foreign ? DEYE_NP_UNKNOWN : DEYE_NP_NONE;
    if (!np_valid(&p)) return DEYE_NP_UNKNOWN;
    int cb = -1; uint8_t cs = 0;
    modbus_rtu_deye_target(&cb, &cs);
    if (cb != (int)p.bus || cs != p.slave) return DEYE_NP_BINDING;
    if (bus && p.sn[0]) {
        char sn[DEYE_NPROF_SN_LEN + 1];
        bool got = false;
        for (int i = 0; i < 3 && !got; i++) got = np_read_serial(sn);
        if (!got) return DEYE_NP_SERIAL_UNREAD;
        if (memcmp(sn, p.sn, DEYE_NPROF_SN_LEN) != 0) return DEYE_NP_SERIAL;
    }
    memcpy(v, p.val, sizeof(p.val));
    return DEYE_NP_PERSONAL;
}

const char *deye_ctrl_nprof_why_de(uint8_t why)
{
    switch (why) {
    case DEYE_NP_PERSONAL:      return "eigenes Profil";
    case DEYE_NP_BINDING:       return "festes Profil – das eigene gehört zu einem anderen Steuerziel (Bus/Adresse)";
    case DEYE_NP_DEGRADED:      return "festes Profil – Einstellungsspeicher nicht lesbar";
    case DEYE_NP_SERIAL:        return "festes Profil – der Wechselrichter meldet eine andere Seriennummer";
    case DEYE_NP_SERIAL_UNREAD: return "festes Profil – Seriennummer nicht lesbar, Gerät nicht bestätigt";
    case DEYE_NP_UNKNOWN:       return "festes Profil – gespeichertes Profil nicht verwendbar (andere Version oder Wert außerhalb)";
    default:                    return "festes Profil – kein eigenes gespeichert";
    }
}

/* Back to Zero-Export-to-CT, grid charge off, full sell.
 *
 * The ORDER is the point. The sell limit goes up to 20 kW only once the work
 * mode is confirmed as 2: with 142 still on "Selling First" after a failed
 * write, raising 143 would turn the attempt to STOP a 3-kW discharge into a
 * 20-kW one. The other steps do not depend on 142 and are done regardless --
 * switching the grid charge off is always right. */
static bool seq_normal(bool blind)
{
    /* The fixed profile or the operator's own (np_pick). Whatever was picked,
     * the two things that make Normal the END of a forced mode are not taken
     * from any stored value: work mode 2 and grid charge off. */
    uint16_t v[DEYE_NORMAL_ROWS];
    uint8_t why = np_pick(v, true);
    v[0] = 2;
    for (int i = NP_GRID_FIRST; i < DEYE_NORMAL_ROWS; i++) v[i] = 0;
    s_np_last = why; s_np_last_valid = 1;
    if (why != s_np_logged && !(why == DEYE_NP_NONE && s_np_logged == 0xFF)) {
        ctl_log("Deye", "Normal schreibt: %s", deye_ctrl_nprof_why_de(why));
        s_np_logged = why;
    }
    int bad = 0;
    int m = ensure1(REG_WORK_MODE, v[0], blind);
    bad += m;
    if (m == 0) bad += ensure1(REG_SELL_POWER, v[1], blind);
    else      { skipped(REG_SELL_POWER); bad++; }
    bad += ensure(166, &v[5], 12, blind);
    bad += ensure(REG_NORMAL_126, &v[2], 3, blind);
    ESP_LOGW(TAG, "Normal -> [%u/%u verified]", (unsigned)(s_checked - s_failed), (unsigned)s_checked);
    return bad == 0;
}

/* Selling First at power_w.
 *
 * First a forced charge that may still be in force is ended and PROVEN ended
 * (the grid-charge flags; a direct change from charging used to leave them
 * set). Then the sell limit, and only with the limit confirmed the work mode:
 * the other way round the inverter sells at whatever 143 held -- 20 kW in
 * Normal -- until the second write lands, or for good if it never does. */
static bool seq_discharge(int power_w, bool blind)
{
    if (ensure(166, k_normal_tou, 12, blind) != 0)        { skipped(REG_SELL_POWER); skipped(REG_WORK_MODE); return false; }
    if (ensure(REG_NORMAL_126, k_normal_chg, 3, blind) != 0) { skipped(REG_SELL_POWER); skipped(REG_WORK_MODE); return false; }
    if (ensure1(REG_SELL_POWER, (uint16_t)power_w, blind) != 0) { skipped(REG_WORK_MODE); return false; }
    bool ok = ensure1(REG_WORK_MODE, 3, blind) == 0;
    ESP_LOGW(TAG, "Entladen -> reg143=%d W, reg142=3 [%u/%u verified]", power_w,
             (unsigned)(s_checked - s_failed), (unsigned)s_checked);
    return ok;
}

/* Charge current and the time-of-use arrays, shared by the start of a forced
 * charge and a retune inside it (which so writes only what changed). The
 * inverter ignores the watt value in 126 and acts on the current in 128, at
 * roughly 50 V. The SoC set-points (166-171) come before the grid-charge
 * flags (172-177): the inverter stops charging there ON ITS OWN -- a target
 * that holds even when the display is gone. */
static bool charge_values(int power_w, uint8_t soc, bool blind)
{
    uint16_t chg[3]  = { (uint16_t)power_w, soc, (uint16_t)(power_w / 50) };
    uint16_t tou[12] = { soc, soc, soc, soc, soc, soc, 1, 1, 1, 1, 1, 1 };
    if (ensure(REG_NORMAL_126, chg, 3, blind) != 0) { skipped(166); return false; }
    return ensure(166, tou, 12, blind) == 0;
}

/* Forced charge. The charge registers do not contain the work mode, so a
 * "Selling First" left by a discharge is ended first -- and proven ended. */
static bool seq_charge(int power_w, uint8_t soc, bool blind)
{
    if (ensure1(REG_WORK_MODE, 2, blind) != 0) { skipped(REG_NORMAL_128); return false; }
    int bad = ensure1(REG_SELL_POWER, NORMAL_SELL_W, blind);
    bool ok = charge_values(power_w, soc, blind);
    ESP_LOGW(TAG, "Laden -> %d W (%d A) bis %u %% [%u/%u verified]", power_w, power_w / 50, soc,
             (unsigned)(s_checked - s_failed), (unsigned)s_checked);
    return ok && bad == 0;
}

static void round_begin(void)
{
    s_checked = s_failed = 0;
    s_fail_reg = 0;
}

/* Record a round's result -- for the order it was written for only. A full
 * round decides whether the MODE holds; a power-only round (throttle, retune,
 * retry) only which set-points the inverter has confirmed. */
static void round_end(uint32_t seq, uint32_t rev, bool full, bool ok, int conf_w, uint8_t conf_soc)
{
    portENTER_CRITICAL(&s_mux);
    if (s_o.seq == seq) {
        if (full) s_mode_ok = ok;
        s_confirmed_w = ok ? conf_w : -1;
        /* (An `else` after the two lines below used to hang on the second
         * `if`: a CONFIRMED Normal -- conf_w is -1 there -- was booked as
         * failed as well. Confirmed won in the status, so nothing showed.) */
        if (ok) { s_conf_rev = rev; s_conf_soc = conf_soc; }
        else      s_fail_rev = rev;
        if (ok && conf_w >= 0) { s_last_conf_w = conf_w; s_last_conf_ms = now_ms(); }
    }
    s_busy = false;
    portEXIT_CRITICAL(&s_mux);
}

/* F02: may Normal be written NOW -- into the device it belongs to?
 *
 * DEYE_UNCHK_NONE: yes, and the control target is LOCKED from here until the
 * round's bookkeeping: a change of the RTU configuration in the middle of the
 * 17 registers would split one Normal over two inverters. Any other value is
 * the reason why not (kept for the status); nothing is locked then and the
 * caller touches no register. Asked before EVERY round -- the first one and
 * each retry of an owed Normal: the retry is what used to carry a Normal
 * given without a bus to the inverter that was configured an hour later. */
static uint8_t normal_gate(void)
{
    uint8_t why = DEYE_UNCHK_NONE;
    marker_lock();
    uint8_t nb = s_nb_bus, ns = s_nb_slave;
    if (s_tgt_moved) {
        why = DEYE_UNCHK_MOVED;         /* owed to the device of an earlier forced mode */
    } else if (nb == 0xFF) {
        why = DEYE_UNCHK_NO_BUS;        /* given without a target: for no device at all */
    } else {
        bool was_locked = modbus_rtu_deye_target_locked();
        int bus = -1; uint8_t slave = 0;
        if (modbus_rtu_deye_target_acquire(&bus, &slave) != ESP_OK) {
            why = DEYE_UNCHK_GONE;      /* nothing was locked */
        } else if (bus != (int)nb || slave != ns) {
            if (!was_locked) modbus_rtu_deye_target_lock(false);
            why = DEYE_UNCHK_OTHER;
        }
    }
    uint8_t before = s_unchk;
    s_unchk = why;
    marker_unlock();
    /* One line per change of state, never one per tick (ctl_log.h). */
    if (why == before) return why;
    if (why == DEYE_UNCHK_GONE || why == DEYE_UNCHK_OTHER) {
        ESP_LOGE(TAG, "Normal belongs to bus %u id %u, which is not the control target now -- NOT written",
                 (unsigned)nb, (unsigned)ns);
        ctl_log("Deye", "Normal wird NICHT geschrieben – es gehört zu Bus %u, Adresse %u, %s. "
                        "Zustand des Wechselrichters ungeprüft", (unsigned)nb, (unsigned)ns,
                why == DEYE_UNCHK_GONE ? "ein Steuerbus ist nicht mehr eingerichtet"
                                       : "das Steuerziel ist jetzt ein anderes Gerät");
    } else if (why == DEYE_UNCHK_NONE && (before == DEYE_UNCHK_GONE || before == DEYE_UNCHK_OTHER)) {
        ctl_log("Deye", "Steuerziel wieder Bus %u, Adresse %u – Normal wird geschrieben", (unsigned)nb, (unsigned)ns);
    }
    return why;
}

/* One attempt at Normal and its bookkeeping: the stored mode goes only once
 * the inverter has CONFIRMED Normal. Clearing it first would lose the one
 * piece of knowledge that matters -- that the inverter is still forced -- the
 * moment a write fails (bus not up yet, Deye unreachable, power cut).
 *
 * And it goes only if this Normal is STILL the order in force. A forced mode
 * ordered while these registers were being written has stored its own marker
 * already; clearing "the" marker now would be clearing ITS marker, and a
 * restart during that charge would find nothing to undo. Checking the number
 * and touching the marker happen under one lock, the same one the new order
 * holds while it stores its marker and takes its number. */
static bool normal_round(bool blind, uint32_t seq, uint32_t rev)
{
    /* F02: only into the device this Normal belongs to -- and that device
     * stays the control target until the bookkeeping below is done. */
    if (normal_gate() != DEYE_UNCHK_NONE) {
        portENTER_CRITICAL(&s_mux);
        s_busy = false;
        portEXIT_CRITICAL(&s_mux);
        return false;
    }
    round_begin();
    s_busy = true;
    bool ok = seq_normal(blind);
    uint32_t now = now_ms();
    marker_lock();
    portENTER_CRITICAL(&s_mux);
    bool mine = s_o.seq == seq && s_o.mode == DEYE_MODE_NORMAL;
    portEXIT_CRITICAL(&s_mux);
    if (!mine) {
        ESP_LOGW(TAG, "Normal round for order #%u finished after a newer order -- marker left alone",
                 (unsigned)seq);
    } else if (ok) {
        if (nvs_store_set_deye_mode((uint8_t)DEYE_MODE_NORMAL) != ESP_OK)
            ESP_LOGE(TAG, "stored mode not cleared -- the next start writes Normal once more");
        if (s_owed && s_owed_tries)
            ctl_log("Deye", "Normal bestätigt nach %u Versuchen", (unsigned)s_owed_tries + 1);
        s_owed = false;
        s_owed_tries = 0;
        s_held = false;                         /* nothing of ours is left in the inverter */
    } else {
        if (!s_owed) { s_owed = true; s_owed_since_ms = now; s_owed_tries = 0; }
        if (s_owed_tries == 0)
            ctl_log("Deye", "Rücknahme zu Normal NICHT bestätigt (Register %u) – wird wiederholt",
                    (unsigned)s_fail_reg);
        if (s_owed_tries < UINT16_MAX) s_owed_tries++;
        s_owed_next_ms = now + (s_owed_tries < DEYE_UNDO_TRIES ? DEYE_OWED_FAST_MS : DEYE_OWED_SLOW_MS);
        ESP_LOGE(TAG, "Normal not confirmed (%u of %u registers, first reg%u) -- keeping the "
                      "stored mode, try %u", (unsigned)s_failed, (unsigned)s_checked,
                 (unsigned)s_fail_reg, (unsigned)s_owed_tries);
    }
    /* The target lock: kept while something of ours is, or may still be, in
     * the inverter (a forced mode ordered meanwhile, a Normal that takes one
     * back and failed) -- the configuration must not move away from THAT
     * device. Given back otherwise: Normal confirmed, or an isolated Normal
     * that failed. That one stays bound to its device by normal_gate(), but
     * it must not stop the operator from correcting a wrong slave id -- the
     * very thing that makes a first Normal fail. */
    if (!s_held) modbus_rtu_deye_target_lock(false);
    marker_unlock();
    round_end(seq, rev, true, ok, -1, 0);
    return ok;
}

/* One round for a forced mode. `full` = the whole sequence including the
 * work mode; otherwise the set-points alone. */
static void forced_round(const order_t *o, bool full, bool blind)
{
    round_begin();
    bool ok;
    if (full)
        ok = o->mode == DEYE_MODE_FORCE_CHARGE ? seq_charge(o->power_w, o->charge_soc, blind)
                                               : seq_discharge(o->power_w, blind);
    else if (o->mode == DEYE_MODE_FORCE_DISCHARGE) {
        /* Sell power alone (SLS throttle or retune): the work mode is already
         * what it should be, and re-sending it costs an EEPROM cycle. */
        ok = ensure1(REG_SELL_POWER, (uint16_t)o->power_w, blind) == 0;
        ESP_LOGW(TAG, "Entladeleistung -> reg143=%d W [%s]", o->power_w, ok ? "verified" : "NOT confirmed");
    } else {
        ok = charge_values(o->power_w, o->charge_soc, blind);
        ESP_LOGW(TAG, "Ladeleistung -> %d W bis %u %% [%s]", o->power_w, o->charge_soc,
                 ok ? "verified" : "NOT confirmed");
    }
    if (full) {
        if (ok) s_retry_tries = 0;
        else {
            if (s_retry_tries < UINT16_MAX) s_retry_tries++;
            s_retry_next_ms = now_ms() + (s_retry_tries < DEYE_UNDO_TRIES ? DEYE_OWED_FAST_MS
                                                                          : DEYE_OWED_SLOW_MS);
        }
    }
    if (!ok && (!full || s_retry_tries <= 1))
        ctl_log("Deye", "%s %d W NICHT bestätigt (Register %u)%s", mode_de(o->mode), o->power_w,
                (unsigned)s_fail_reg, full ? " – wird wiederholt" : "");
    round_end(o->seq, o->rev, full, ok, o->power_w, o->charge_soc);
}

/* One write round for the order in force, as the task performs it. Kept out
 * of the task loop so it can be checked without a scheduler. */
static void deye_ctrl_write_pending(void)
{
    /* Take the order and its "whole set" flag in one step: a mode change that
     * arrives after this point sets the flag again and notifies the task.
     *
     * A mode that has not been confirmed in full is written in full: after a
     * change of direction that broke off at register 142, a mere change of
     * power must not jump to the charge values (grid-charge flags included)
     * with the work mode still on "Selling First". */
    portENTER_CRITICAL(&s_mux);
    order_t o = s_o;
    s_o.full = false;
    bool full = o.full || !s_mode_ok;
    s_busy = true;
    portEXIT_CRITICAL(&s_mux);

    if (o.mode == DEYE_MODE_NORMAL) {
        /* Only into the device this Normal belongs to (normal_gate: owed to
         * another device, given without a bus, target changed since). */
        normal_round(true, o.seq, o.rev);
        return;
    }
    forced_round(&o, full, true);
}

/* F02: the device a Normal placed NOW belongs to. While something of ours
 * is (or may be) in an inverter: that inverter (an older marker without a
 * device: the target of now, as before). Otherwise, and for a person's
 * explicit Normal with the target moved (`retarget`): the control target of
 * this moment -- none without a master. */
static void normal_binding(bool retarget, uint8_t *bus, uint8_t *slave)
{
    if (s_held && !retarget && s_tgt_bus != 0xFF) { *bus = s_tgt_bus; *slave = s_tgt_slave; return; }
    int b = -1; uint8_t sl = 0;
    modbus_rtu_deye_target(&b, &sl);
    if (b < 0 || b >= 0xFF) { *bus = *slave = 0xFF; return; }
    *bus = (uint8_t)b; *slave = sl;
}

/* 2026-12-24: a charge from the grid never STARTS above what the grid
 * connection has free. Every order (and every renewal of one, every 30 min
 * by the price rule) used to write the full wish first and leave the cut to
 * the SLS import guard: 48.8 / 36.5 / 38.4 A on a 35 A breaker for some ten
 * seconds each time. The guard's owner tells the room (modbus_tcp.c); the
 * wish (user_power_w) is kept, the guard raises towards it as before. */
static int (*s_charge_cap)(int user_w);
void deye_ctrl_set_charge_cap(int (*fn)(int user_w)) { s_charge_cap = fn; }
static int charge_start_w(int user_w)
{
    if (!s_charge_cap) return user_w;
    int w = s_charge_cap(user_w);
    if (w > user_w) w = user_w;
    if (w < DEYE_POWER_FLOOR) w = DEYE_POWER_FLOOR;
    return w;
}

/* Place an order. Everything about it changes in one step: the order, its
 * floor, the device a Normal belongs to, and -- for an order the writer ends
 * on its own (time limit, floor) -- why (`end_why`, 0 = someone's order). */
static uint32_t order_put_x(deye_src_t src, deye_mode_t mode, int power_w, uint8_t charge_soc, uint8_t floor_soc,
                            uint32_t limit_s, uint32_t expect, bool check, uint8_t end_why, bool retarget)
{
    uint8_t nb = 0xFF, ns = 0xFF;
    if (mode == DEYE_MODE_NORMAL) normal_binding(retarget, &nb, &ns);
    int start_w = mode == DEYE_MODE_FORCE_CHARGE ? charge_start_w(power_w) : power_w;
    portENTER_CRITICAL(&s_mux);
    /* check: replace order `expect` and no other -- testing the number and
     * replacing the order are ONE step, so an order placed in between (a
     * person's new command) can never be overwritten by an expired session. */
    if (check && (s_o.seq != expect || s_o.mode == DEYE_MODE_NORMAL)) {
        portEXIT_CRITICAL(&s_mux);
        return 0;
    }
    bool news = s_o.mode != mode || s_o.user_power_w != power_w || s_o.src != src;
    deye_mode_t before = s_o.mode;
    if (end_why) { s_end_seq = s_o.seq; s_end_why = end_why; }
    s_o.mode         = mode;
    s_o.power_w      = start_w;   /* a charge: what the connection has free */
    s_o.user_power_w = power_w;   /* user intent -- never changed by the guard */
    s_o.charge_soc   = charge_soc;
    s_o.floor_soc    = mode == DEYE_MODE_FORCE_DISCHARGE ? floor_soc : 0;
    s_o.limit_s      = limit_s;
    if (mode == DEYE_MODE_NORMAL) { s_nb_bus = nb; s_nb_slave = ns; }
    else                            s_held = true;    /* ours is in the inverter from now */
    s_unchk          = DEYE_UNCHK_NONE;               /* judged again by the next round */
    s_o.mode_ms      = now_ms();
    s_o.src          = src;
    s_o.full         = true;      /* a mode change always writes the whole set */
    if (++s_o.seq == 0) s_o.seq = 1;          /* 0 = "no order" */
    uint32_t seq     = s_o.seq;
    s_o.rev++;
    s_mode_ok        = false;
    s_confirmed_w    = -1;
    s_last_conf_w    = -1;        /* a new order: nothing of it is confirmed */
    s_retry_tries    = 0;
    portEXIT_CRITICAL(&s_mux);

    if (mode == DEYE_MODE_NORMAL) {
        if (before != DEYE_MODE_NORMAL) s_owed_mode = (uint8_t)before;
    } else {
        s_owed = false;           /* the new mode's own sequence ends the old one */
        s_owed_tries = 0;
    }
    if (news) {
        if (mode == DEYE_MODE_NORMAL) ctl_log(deye_ctrl_src_name(src), "Deye: Normal");
        else ctl_log(deye_ctrl_src_name(src), "Deye: %s %d W, höchstens %u min", mode_de(mode), power_w,
                     (unsigned)(limit_s / 60));
    }
    ESP_LOGI(TAG, "order #%u from %s: mode=%s power=%d W (queued)", (unsigned)seq,
             deye_ctrl_src_name(src), deye_ctrl_mode_name(mode), power_w);
    if (s_task) xTaskNotifyGive(s_task);
    return seq;
}

/* F03: the writer's own end of a forced discharge at its floor. Valid SoC
 * as everywhere a limit is watched: measured (modbus_rtu_deye_soc), a
 * percentage, and fresh. Reaching the floor ends it at once; no valid SoC
 * for DEYE_SOC_LOST_S ends it too -- the floor cannot be kept blind. This
 * runs on the writer's 10-s tick, independent of the energy manager's task
 * that runs deye_force_tick(): with that task gone the floor still holds.
 * True when the order was ended. */
static bool floor_watch(const order_t *o, uint32_t now)
{
    if (o->mode != DEYE_MODE_FORCE_DISCHARGE || !o->floor_soc) return false;
    float soc = NAN; uint32_t age = UINT32_MAX;
    bool got = modbus_rtu_deye_soc(&soc, &age);
    bool valid = got && isfinite(soc) && soc >= 0.0f && soc <= 100.0f && age <= DEYE_SOC_FRESH_MS;
    uint8_t why = DEYE_END_NONE;
    if (valid) {
        uint32_t at = now - age;
        if ((int32_t)(at - s_soc_ok_ms) > 0) s_soc_ok_ms = at;     /* when it was MEASURED */
        if (soc <= (float)o->floor_soc) why = DEYE_END_FLOOR;
    } else if ((uint32_t)(now - s_soc_ok_ms) > (uint32_t)DEYE_SOC_LOST_S * 1000u) {
        why = DEYE_END_SOC_LOST;
    }
    if (!why) return false;
    if (!order_put_x(DEYE_SRC_SYSTEM, DEYE_MODE_NORMAL, o->user_power_w, o->charge_soc, 0, DEYE_FORCE_MAX_S,
                     o->seq, true, why, false))
        return false;                       /* another order came first: not ours to end */
    if (why == DEYE_END_FLOOR) {
        ESP_LOGW(TAG, "forced discharge #%u: SoC %.0f %% reached the floor %u %% -> Normal", (unsigned)o->seq,
                 (double)soc, (unsigned)o->floor_soc);
        ctl_log("Deye", "Zwangsentladen beendet: Ladestand %.0f %% hat die Untergrenze %u %% erreicht – Normal",
                (double)soc, (unsigned)o->floor_soc);
    } else {
        ESP_LOGE(TAG, "forced discharge #%u: no valid SoC for %d s -> Normal", (unsigned)o->seq, DEYE_SOC_LOST_S);
        ctl_log("Deye", "Zwangsentladen beendet: seit %d s kein gültiger Ladestand – die Untergrenze %u %% "
                        "ist nicht überwachbar – Normal", DEYE_SOC_LOST_S, (unsigned)o->floor_soc);
    }
    return true;
}

/* One pass of the task: the time limit, the order, what is still owed. */
static void deye_ctrl_tick(bool requested)
{
    writer_beat();
    order_t o = order_get();
    uint32_t now = now_ms();

    /* A forced mode must not be able to outlive its window. */
    if (o.mode != DEYE_MODE_NORMAL && (uint32_t)(now - o.mode_ms) > o.limit_s * 1000u) {
        ESP_LOGW(TAG, "'%s' active for more than %d min -> Normal", deye_ctrl_mode_name(o.mode),
                 (int)(o.limit_s / 60));
        if (order_put_x(DEYE_SRC_SYSTEM, DEYE_MODE_NORMAL, o.user_power_w, o.charge_soc, 0, DEYE_FORCE_MAX_S,
                        o.seq, true, DEYE_END_TIME, false))
            requested = true;
        o = order_get();
    }
    /* ... nor its floor (F03). */
    if (floor_watch(&o, now)) {
        requested = true;
        o = order_get();
    }

    if (requested || o.full) {
        deye_ctrl_write_pending();
        return;
    }

    if (o.mode == DEYE_MODE_NORMAL) {
        /* A forced mode lives in the INVERTER, not in us: it survives our
         * restart, a failed write, a bus that was down at the wrong moment.
         * While Normal is owed, come back -- reading first; one blind attempt
         * early on in case the inverter takes writes but refuses a read. */
        if (s_owed && s_tgt_moved) {
            /* The RTU target is not the device the forced mode was written
             * to. Come back only once it is again (or a person says Normal).
             * Looked at and locked in ONE step (as normal_gate does): read
             * first and locked after, a change landing in between locked the
             * device the configuration had just been moved to -- with
             * target_moved cleared, every round refused as OTHER and the id
             * impossible to set back until a restart. */
            marker_lock();
            bool was_locked = modbus_rtu_deye_target_locked();
            int bus = -1; uint8_t slave = 0;
            bool got = modbus_rtu_deye_target_acquire(&bus, &slave) == ESP_OK;
            bool back = got && s_tgt_moved && bus == (int)s_tgt_bus && slave == s_tgt_slave;
            if (back) s_tgt_moved = false;
            else if (got && !was_locked) modbus_rtu_deye_target_lock(false);
            marker_unlock();
            if (!back) return;
            ctl_log("Deye", "Steuerziel wieder Bus %d, Adresse %u – Rücknahme läuft an", bus, (unsigned)slave);
        }
        if (s_owed && (int32_t)(now - s_owed_next_ms) >= 0)
            normal_round(s_owed_tries == 2, o.seq, o.rev);
        return;
    }

    /* A forced mode whose full sequence did not confirm: finish it. Reading
     * first -- a dead bus then costs a timeout and no EEPROM cycle. */
    if (!s_mode_ok) {
        if ((int32_t)(now - s_retry_next_ms) >= 0) {
            portENTER_CRITICAL(&s_mux);
            s_busy = true;
            portEXIT_CRITICAL(&s_mux);
            forced_round(&o, true, false);
        }
        return;
    }

    /* A throttle the inverter did not confirm: without this the SLS guard, at
     * its lower bound, computes the same target again, sees "no change" and
     * never asks a second time -- with the fuse still unprotected. */
    if (o.mode == DEYE_MODE_FORCE_DISCHARGE && s_confirmed_w != o.power_w) {
        round_begin();
        bool ok = ensure1(REG_SELL_POWER, (uint16_t)o.power_w, false) == 0;
        ESP_LOGW(TAG, "Entladeleistung (Wiederholung) -> reg143=%d W [%s]", o.power_w,
                 ok ? "verified" : "NOT confirmed");
        round_end(o.seq, o.rev, false, ok, o.power_w, o.charge_soc);
        return;
    }

    /* Changed CHARGE values (power, target SoC) the inverter did not confirm
     * (A3): the mode itself holds, so the branch above does not come back,
     * and the plan has already booked the new values as given -- a failed
     * step from 6 kW / 90 % down to 3 kW / 60 % used to stay at the old
     * values for the rest of the block. Keyed on the order's number AND the
     * version of its set-points: reading first, writing only what differs,
     * and not a single register once a newer order or retune is in force
     * (still_wanted) -- that one gets its own round. */
    if (o.mode == DEYE_MODE_FORCE_CHARGE && s_conf_rev != o.rev) {
        portENTER_CRITICAL(&s_mux);
        s_busy = true;
        portEXIT_CRITICAL(&s_mux);
        round_begin();
        s_only_seq = o.seq; s_only_rev = o.rev; s_only_armed = true;
        bool ok = charge_values(o.power_w, o.charge_soc, false);
        s_only_armed = false;
        ESP_LOGW(TAG, "Ladewerte (Wiederholung) -> %d W bis %u %% [%s]", o.power_w, o.charge_soc,
                 ok ? "verified" : "NOT confirmed");
        if (ok) ctl_log("Deye", "Ladewerte %d W bis %u %% nachgeschrieben und bestätigt", o.power_w,
                        (unsigned)o.charge_soc);
        round_end(o.seq, o.rev, false, ok, o.power_w, o.charge_soc);
    }
}

static void deye_ctrl_task(void *arg)
{
    (void)arg;
    for (;;) {
        /* Wake on an order, but at least every 10 s: the time limit and what
         * is owed must happen without anyone pressing anything. */
        uint32_t requested = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10000));
        deye_ctrl_tick(requested != 0);
    }
}

void deye_ctrl_start(void)
{
    /* core 0: keep the UI core (1) free; this task is mostly blocked on the RTU
     * bus anyway. Call AFTER modbus_rtu_start() (needs its request mutex). */
    if (s_task) return;

    /* Was a forced mode in force when we last ran -- or was Normal asked for
     * and never confirmed? Then the inverter may still be in it. We come back
     * as Normal with Normal OWED; deliberately NOT notifying the task, so the
     * first attempt happens ~10 s from now, by which time the RTU master has
     * the bus up and is polling. Undone rather than resumed: a restart (OTA,
     * crash, power cut) must not leave the battery charging from the grid. */
    uint8_t stored = nvs_store_get_deye_mode();
    uint16_t stored_pw = nvs_store_get_deye_power();
    /* Store unreadable: "Normal" above is a default, not a fact. Nothing is
     * sent to a merely assumed device; the operator is told instead. */
    if (nvs_store_degraded()) {
        ESP_LOGE(TAG, "settings store unreadable -- whether Normal is owed is UNKNOWN, nothing sent");
        ctl_log("Deye", "Rücknahme unbekannt – Einstellungsspeicher nicht lesbar, es wird nichts von selbst gesendet");
    }
    np_load();                            /* the operator's own Normal profile, if any */
    uint32_t now = now_ms();
    if (stored != DEYE_MODE_NORMAL && stored < DEYE_MODE_COUNT) {
        portENTER_CRITICAL(&s_mux);
        if (stored_pw >= DEYE_POWER_MIN && stored_pw <= DEYE_POWER_MAX)
            s_o.power_w = s_o.user_power_w = stored_pw;   /* the preset for the next forced mode */
        s_o.src = DEYE_SRC_SYSTEM;
        portEXIT_CRITICAL(&s_mux);
        s_owed          = true;
        s_owed_mode     = stored;
        s_owed_tries    = 0;
        s_owed_since_ms = now;
        s_owed_next_ms  = now + 8000u;
        /* Does the RTU configuration still point at the device that was
         * forced? (0xFF = stored by an older firmware: unknown, assume yes.) */
        uint8_t sb = 0xFF, ss = 0xFF;
        nvs_store_get_deye_target(&sb, &ss);
        int bus = -1; uint8_t slave = 0;
        modbus_rtu_deye_target(&bus, &slave);
        s_tgt_bus = sb; s_tgt_slave = ss;
        /* The owed Normal belongs to that device (F02); an older marker names
         * none -- then the target of now, as it always was. */
        s_held = true;
        if (sb != 0xFF)                 { s_nb_bus = sb; s_nb_slave = ss; }
        else if (bus >= 0 && bus < 0xFF) { s_nb_bus = (uint8_t)bus; s_nb_slave = slave; }
        if (sb != 0xFF && (bus != (int)sb || slave != ss)) {
            s_tgt_moved = true;
            ESP_LOGE(TAG, "the forced mode was written to bus %u id %u, the control target is now "
                          "bus %d id %u -- Normal is NOT sent there on our own", (unsigned)sb,
                     (unsigned)ss, bus, (unsigned)slave);
            ctl_log("Deye", "Rücknahme gehört zu Bus %u, Adresse %u – eingestellt ist Bus %d, Adresse %u. "
                            "Einstellung zurückstellen oder Normal von Hand geben",
                    (unsigned)sb, (unsigned)ss, bus, (unsigned)slave);
        } else {
            modbus_rtu_deye_target_lock(true);
        }
        ESP_LOGW(TAG, "stored mode '%s' (%u W) may have survived the restart in the inverter "
                      "-- Normal is owed", deye_ctrl_mode_name((deye_mode_t)stored), (unsigned)stored_pw);
        ctl_log("Deye", "Neustart: %s war gespeichert – Rücknahme zu Normal steht aus",
                mode_de((deye_mode_t)stored));
    }
    portENTER_CRITICAL(&s_mux);
    s_o.mode_ms = now;
    portEXIT_CRITICAL(&s_mux);

    if (!s_marker_lock) s_marker_lock = xSemaphoreCreateMutex();
    s_task_ok = s_marker_lock != NULL &&
                xTaskCreatePinnedToCore(deye_ctrl_task, "deye_ctrl", 4096, NULL, 4, &s_task, 0) == pdPASS;
    if (s_task_ok) writer_beat();         /* it runs from now; its first pass beats again */
    else ESP_LOGE(TAG, "writer task not created -- no Deye control");
}

/* A refusal is logged when it is NEWS: another source, mode or reason than
 * the last one, or the same after ten minutes. The plan re-offers its charge
 * every 10-s round; one line per round pushed the lines that explain the
 * state out of the 48-line control log within minutes. */
static bool refusal_new(deye_src_t src, deye_mode_t mode, uint8_t reason)
{
    static uint32_t last_ms;
    static uint8_t  last_src = 0xFF, last_mode = 0xFF, last_reason = 0xFF;
    uint32_t now = now_ms();
    if ((uint8_t)src == last_src && (uint8_t)mode == last_mode && reason == last_reason &&
        now - last_ms < 600000u) return false;
    last_src = (uint8_t)src; last_mode = (uint8_t)mode; last_reason = reason; last_ms = now;
    return true;
}
#define REFUSE_LOG(reason, ...) \
    do { if (refusal_new(src, mode, (reason))) ctl_log(deye_ctrl_src_name(src), __VA_ARGS__); } while (0)

/* What an order carries beyond mode and power (apply_clamped). */
typedef struct {
    uint8_t        floor_soc;   /* forced discharge: ends at this SoC (0 = none) */
    deye_placed_fn placed;      /* called under the placing lock (F05)          */
    void          *arg;
} apply_ext_t;

static esp_err_t apply_core(deye_src_t src, deye_mode_t mode, int power_w, int floor_w,
                            uint8_t charge_soc, uint32_t limit_s, uint32_t *seq,
                            uint32_t expect, bool check, const apply_ext_t *x)
{
    if (mode >= DEYE_MODE_COUNT) mode = DEYE_MODE_NORMAL;
    if (power_w < floor_w) power_w = floor_w;
    if (power_w > DEYE_POWER_MAX) power_w = DEYE_POWER_MAX;
    uint8_t floor_soc = (x && mode == DEYE_MODE_FORCE_DISCHARGE) ? x->floor_soc : 0;
    if (floor_soc > 100) floor_soc = 100;
    deye_placed_t pl = { 0 };
    bool retarget = false;

    /* Persist a forced mode BEFORE anything is written, so a restart can undo
     * it (deye_ctrl_start) -- and refuse it when that fails: a forced mode
     * nobody remembers is one nobody takes back. Normal is the other way
     * round: the marker stays until the inverter has confirmed (normal_round),
     * so a power cut between the tap on "Normal" and the first write is still
     * undone at the next start. NVS skips writes of an unchanged value.
     *
     * Marker and order are placed under one lock (see normal_round): a Normal
     * round finishing right now either clears the marker BEFORE ours is
     * stored, or sees our order's number and leaves the marker alone. */
    esp_err_t ret = ESP_OK;
    marker_lock();
    if (mode != DEYE_MODE_NORMAL) {
        if (s_tgt_moved) {
            ESP_LOGE(TAG, "forced mode refused: Normal is still owed to another device");
            REFUSE_LOG(1, "Deye: %s abgelehnt – Rücknahme am früheren Gerät (Bus %u, "
                    "Adresse %u) steht noch aus", mode_de(mode), (unsigned)s_tgt_bus, (unsigned)s_tgt_slave);
            ret = DEYE_ERR_UNDO_OWED;
            goto out;
        }
        /* F03: an order nobody writes, nobody ends at its time limit and
         * nobody watches the floor of is not accepted. Stopping (Normal) needs
         * no such check -- it is always taken. */
        if (!writer_alive()) {
            ESP_LOGE(TAG, "forced mode refused: the writer task %s", s_task_ok ? "stands still" : "does not run");
            REFUSE_LOG(6, "Deye: %s abgelehnt – die Schreibaufgabe %s", mode_de(mode),
                       s_task_ok ? "steht still" : "läuft nicht");
            ret = DEYE_ERR_NO_WRITER;
            goto out;
        }
        /* The device this order is FOR, picked and locked in one step (A2).
         * Without an enabled RTU master there is none: the order used to be
         * stored with bus 0xFF, and the writer's retry then delivered it to
         * whichever inverter was configured later -- an hour-old command at a
         * device nobody had confirmed it for. Refused before anything is
         * stored. Normal stays possible without a bus (below). */
        bool was_locked = modbus_rtu_deye_target_locked();
        int bus = -1; uint8_t slave = 0;
        if (modbus_rtu_deye_target_acquire(&bus, &slave) != ESP_OK || bus < 0 || bus >= 0xFF) {
            ESP_LOGE(TAG, "forced mode refused: no RTU master bus, no device to send it to");
            REFUSE_LOG(2, "Deye: %s abgelehnt – kein Steuerbus (RS485-Master) eingerichtet",
                    mode_de(mode));
            ret = DEYE_ERR_NO_BUS;
            goto out;
        }
        /* F05: the SoC a floor is checked against belongs to the device just
         * locked -- read only now. modbus_rtu forgets the SoC when the control
         * bus is reconfigured and only keeps a reading of the configuration in
         * force, and with the target locked no change can come in between. */
        if (floor_soc) {
            float soc = NAN; uint32_t age = UINT32_MAX;
            bool got = modbus_rtu_deye_soc(&soc, &age);
            esp_err_t why = ESP_OK;
            if (!got || !isfinite(soc) || soc < 0.0f || soc > 100.0f || age > DEYE_SOC_FRESH_MS)
                why = DEYE_ERR_NO_SOC;
            else if (soc <= (float)floor_soc)
                why = DEYE_ERR_SOC_LOW;
            if (why != ESP_OK) {
                ESP_LOGE(TAG, "forced discharge refused: %s", why == DEYE_ERR_NO_SOC ? "no fresh SoC" : "SoC at the floor");
                REFUSE_LOG(why == DEYE_ERR_NO_SOC ? 7 : 8, "Deye: %s abgelehnt – %s", mode_de(mode),
                           deye_ctrl_refusal_de(why));
                if (!was_locked) modbus_rtu_deye_target_lock(false);
                ret = why;
                goto out;
            }
            pl.soc_checked = true; pl.soc = soc; pl.soc_age_ms = age;
        }
        pl.bus = (uint8_t)bus; pl.slave = slave;
        /* An intervention already in the inverter keeps its device. */
        bool held = s_held || order_get().mode != DEYE_MODE_NORMAL;
        if (held && s_tgt_bus != 0xFF && (bus != (int)s_tgt_bus || slave != s_tgt_slave)) {
            /* Cannot happen while the lock holds; if it does, the registers
             * of the earlier intervention sit in another device. */
            ESP_LOGE(TAG, "forced mode refused: the earlier intervention is in bus %u id %u, the "
                          "target is bus %d id %u", (unsigned)s_tgt_bus, (unsigned)s_tgt_slave, bus,
                     (unsigned)slave);
            REFUSE_LOG(3, "Deye: %s abgelehnt – Steuerziel passt nicht zum laufenden "
                    "Eingriff (Bus %u, Adresse %u)", mode_de(mode), (unsigned)s_tgt_bus, (unsigned)s_tgt_slave);
            ret = DEYE_ERR_UNDO_OWED;
            goto out;                           /* the lock stays: something is still owed */
        }
        if (!held || s_tgt_bus == 0xFF) {
            if (nvs_store_set_deye_target((uint8_t)bus, slave) != ESP_OK) {
                ESP_LOGE(TAG, "forced mode refused: its target could not be stored");
                REFUSE_LOG(4, "Deye: %s abgelehnt – Merker nicht speicherbar", mode_de(mode));
                if (!was_locked) modbus_rtu_deye_target_lock(false);
                ret = ESP_FAIL;
                goto out;
            }
            s_tgt_bus = (uint8_t)bus; s_tgt_slave = slave;
        }
        if (nvs_store_set_deye_mode((uint8_t)mode) != ESP_OK) {
            ESP_LOGE(TAG, "forced mode refused: its marker could not be stored");
            REFUSE_LOG(5, "Deye: %s abgelehnt – Merker nicht speicherbar", mode_de(mode));
            /* Only a lock taken for THIS order is given back: one that was
             * there before belongs to an intervention still in the inverter. */
            if (!was_locked) modbus_rtu_deye_target_lock(false);
            ret = ESP_FAIL;
            goto out;
        }
        nvs_store_set_deye_power((uint16_t)power_w);
    } else if (s_tgt_moved && !check &&
               (src == DEYE_SRC_DISPLAY || src == DEYE_SRC_MQTT || src == DEYE_SRC_WEB)) {
        /* A person says Normal with the target changed: that is the explicit
         * way out -- Normal goes to the device configured NOW. A release
         * (check: "end order #n") is never that, whatever its source: it
         * neither clears target_moved nor sends an owed Normal elsewhere. */
        s_tgt_moved = false;
        retarget = true;
        ctl_log(deye_ctrl_src_name(src), "Deye: Normal von Hand an das jetzt eingestellte Gerät "
                "(früheres Ziel Bus %u, Adresse %u bleibt ungeprüft)", (unsigned)s_tgt_bus, (unsigned)s_tgt_slave);
    }
    {
        /* The floor watch starts from the measurement checked above -- set
         * before the order exists, so the writer never sees it without. */
        if (floor_soc) s_soc_ok_ms = now_ms() - pl.soc_age_ms;
        uint32_t n = order_put_x(src, mode, power_w, charge_soc, floor_soc, limit_s, expect, check,
                                 DEYE_END_NONE, retarget);
        if (!n) ret = ESP_ERR_INVALID_STATE;
        else {
            if (seq) *seq = n;
            /* F05: whoever keeps a session around this order takes it over
             * HERE, before any other order can be placed (the marker lock is
             * still held): two sources can no longer leave a session watching
             * order 10 while order 11 runs. */
            if (x && x->placed) { pl.seq = n; x->placed(&pl, x->arg); }
        }
    }
out:
    marker_unlock();
    return ret;
}

static esp_err_t apply_clamped(deye_src_t src, deye_mode_t mode, int power_w, int floor_w,
                               uint8_t charge_soc, uint32_t limit_s, uint32_t *seq,
                               uint32_t expect, bool check)
{
    return apply_core(src, mode, power_w, floor_w, charge_soc, limit_s, seq, expect, check, NULL);
}

esp_err_t deye_ctrl_apply_timed(deye_src_t src, deye_mode_t mode, int power_w, int target_soc, int floor_soc,
                                uint32_t limit_s, deye_placed_fn placed, void *arg, uint32_t *seq)
{
    if (target_soc < 10)  target_soc = 10;
    if (target_soc > 100) target_soc = 100;
    if (limit_s < 60)                  limit_s = 60;
    if (limit_s > DEYE_AUTO_MAX_S)     limit_s = DEYE_AUTO_MAX_S;
    if (floor_soc < 0)   floor_soc = 0;
    if (floor_soc > 100) floor_soc = 100;
    apply_ext_t x = { .floor_soc = (uint8_t)floor_soc, .placed = placed, .arg = arg };
    return apply_core(src, mode, power_w, DEYE_POWER_FLOOR, (uint8_t)target_soc, limit_s, seq, 0, false, &x);
}

uint8_t deye_ctrl_end_reason(uint32_t seq)
{
    portENTER_CRITICAL(&s_mux);
    uint8_t why = (seq && s_end_seq == seq) ? s_end_why : DEYE_END_NONE;
    portEXIT_CRITICAL(&s_mux);
    return why;
}

esp_err_t deye_ctrl_apply_from(deye_src_t src, deye_mode_t mode, int power_w, uint32_t *seq)
{
    return apply_clamped(src, mode, power_w, DEYE_POWER_MIN, 99, DEYE_FORCE_MAX_S, seq, 0, false);
}

esp_err_t deye_ctrl_apply(deye_mode_t mode, int power_w)
{
    return deye_ctrl_apply_from(DEYE_SRC_DISPLAY, mode, power_w, NULL);
}

esp_err_t deye_ctrl_apply_sweep_seq(deye_mode_t mode, int power_w, uint32_t *seq)
{
    return apply_clamped(DEYE_SRC_SWEEP, mode, power_w, DEYE_POWER_FLOOR, 99, DEYE_FORCE_MAX_S, seq, 0, false);
}

esp_err_t deye_ctrl_apply_sweep(deye_mode_t mode, int power_w)
{
    return deye_ctrl_apply_sweep_seq(mode, power_w, NULL);
}

esp_err_t deye_ctrl_apply_auto_from(deye_src_t src, deye_mode_t mode, int power_w, int target_soc,
                                    uint32_t limit_s, uint32_t *seq)
{
    if (target_soc < 10)  target_soc = 10;
    if (target_soc > 100) target_soc = 100;
    if (limit_s < 60)                  limit_s = 60;
    if (limit_s > DEYE_AUTO_MAX_S)     limit_s = DEYE_AUTO_MAX_S;
    return apply_clamped(src, mode, power_w, DEYE_POWER_FLOOR, (uint8_t)target_soc, limit_s, seq, 0, false);
}

esp_err_t deye_ctrl_release(uint32_t seq, deye_src_t src)
{
    /* The number is tested again inside order_put, in the same critical
     * section that replaces the order: a command placed between this read and
     * the replacement is not overwritten. */
    order_t o = order_get();
    if (o.seq != seq || o.mode == DEYE_MODE_NORMAL) return ESP_ERR_INVALID_STATE;
    return apply_clamped(src, DEYE_MODE_NORMAL, o.user_power_w, DEYE_POWER_FLOOR, 99, DEYE_FORCE_MAX_S, NULL,
                         seq, true);
}

void deye_ctrl_get_status(deye_ctrl_status_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s_mux);
    order_t o = s_o;
    int  conf_w    = s_confirmed_w;
    bool confirmed = s_mode_ok && s_conf_rev == s_o.rev;
    bool busy      = s_busy;
    bool failed    = s_fail_rev != REV_NONE && s_fail_rev == s_o.rev;
    uint8_t conf_soc = s_conf_soc;
    uint8_t unchk    = s_o.mode == DEYE_MODE_NORMAL ? s_unchk : DEYE_UNCHK_NONE;
    uint8_t nb_bus = s_nb_bus, nb_slave = s_nb_slave;
    uint32_t end_seq = s_end_seq;
    uint8_t  end_why = s_end_why;
    portEXIT_CRITICAL(&s_mux);
    uint32_t now = now_ms();
    uint32_t age = (uint32_t)(now - o.mode_ms) / 1000u;
    out->mode         = o.mode;
    out->power_w      = o.power_w;
    out->user_power_w = o.user_power_w;
    out->age_s        = age;
    out->left_s       = (o.mode == DEYE_MODE_NORMAL) ? 0
                        : (age >= o.limit_s ? 0 : o.limit_s - age);
    out->charge_soc   = o.charge_soc;
    out->checked      = s_checked;
    out->failed       = s_failed;
    out->writes       = s_writes;
    out->src          = (uint8_t)o.src;
    out->seq          = o.seq;
    out->confirmed    = confirmed;
    uint8_t st = busy ? DEYE_ST_WRITING
               : unchk ? DEYE_ST_UNCHECKED
               : confirmed ? DEYE_ST_CONFIRMED
               : (o.seq == 0 && !s_owed) ? DEYE_ST_NONE
               : failed ? DEYE_ST_FAILED : DEYE_ST_WAITING;
    out->state        = st;
    out->rev          = o.rev;
    out->pending      = st == DEYE_ST_WAITING || st == DEYE_ST_WRITING;
    out->confirmed_w  = conf_w;
    out->confirmed_soc = confirmed ? conf_soc : 0;
    out->target_moved = s_tgt_moved;
    out->tgt_bus      = s_tgt_bus;
    out->tgt_slave    = s_tgt_slave;
    out->retry_tries  = s_retry_tries;
    out->fail_reg     = s_fail_reg;
    bool owed = s_owed && o.mode == DEYE_MODE_NORMAL;
    out->owed         = owed;
    out->owed_mode    = owed ? s_owed_mode : 0;
    out->owed_tries   = owed ? s_owed_tries : 0;
    out->owed_s       = owed ? (uint32_t)(now - s_owed_since_ms) / 1000u : 0;
    int32_t left      = (int32_t)(s_owed_next_ms - now);
    out->retry_in_s   = owed && left > 0 ? (uint32_t)left / 1000u : 0;
    out->unchecked    = unchk;
    out->nb_bus       = o.mode == DEYE_MODE_NORMAL ? nb_bus : 0xFF;
    out->nb_slave     = o.mode == DEYE_MODE_NORMAL ? nb_slave : 0xFF;
    out->floor_soc    = o.mode == DEYE_MODE_FORCE_DISCHARGE ? o.floor_soc : 0;
    out->writer_ok    = writer_alive();
    out->end_seq      = end_seq;
    out->end_why      = end_why;
}

esp_err_t deye_ctrl_retune(int power_w)
{
    if (power_w < DEYE_POWER_FLOOR) power_w = DEYE_POWER_FLOOR;
    if (power_w > DEYE_POWER_MAX) power_w = DEYE_POWER_MAX;
    int cap_w = charge_start_w(power_w);
    portENTER_CRITICAL(&s_mux);
    deye_mode_t mode = s_o.mode;
    if (mode != DEYE_MODE_NORMAL) {
        int req = mode == DEYE_MODE_FORCE_CHARGE ? cap_w : power_w;
        if (s_o.power_w != req) s_o.rev++;
        s_o.power_w      = req;
        s_o.user_power_w = power_w;
    }
    portEXIT_CRITICAL(&s_mux);
    if (mode == DEYE_MODE_NORMAL) return ESP_ERR_INVALID_STATE;
    nvs_store_set_deye_power((uint16_t)power_w);
    ESP_LOGI(TAG, "retune %s to %d W (queued)", deye_ctrl_mode_name(mode), power_w);
    if (s_task) xTaskNotifyGive(s_task);
    return ESP_OK;
}

static esp_err_t retune_charge(bool check, uint32_t seq, int power_w, int target_soc)
{
    if (power_w < DEYE_POWER_FLOOR) power_w = DEYE_POWER_FLOOR;
    if (power_w > DEYE_POWER_MAX) power_w = DEYE_POWER_MAX;
    if (target_soc < 10)  target_soc = 10;
    if (target_soc > 100) target_soc = 100;
    int cap_w = charge_start_w(power_w);
    portENTER_CRITICAL(&s_mux);
    /* check: the number is tested in the same critical section that changes
     * the set-points -- another charge order placed since the caller looked
     * never receives its predecessor's values (A3). */
    bool charging = s_o.mode == DEYE_MODE_FORCE_CHARGE && (!check || s_o.seq == seq);
    if (charging) {
        if (s_o.power_w != cap_w || s_o.charge_soc != (uint8_t)target_soc) s_o.rev++;
        s_o.power_w      = cap_w;
        s_o.user_power_w = power_w;
        s_o.charge_soc   = (uint8_t)target_soc;
    }
    portEXIT_CRITICAL(&s_mux);
    if (!charging) return ESP_ERR_INVALID_STATE;
    nvs_store_set_deye_power((uint16_t)power_w);
    ESP_LOGI(TAG, "retune charge to %d W, target %d %% (queued)", power_w, target_soc);
    if (s_task) xTaskNotifyGive(s_task);
    return ESP_OK;
}

esp_err_t deye_ctrl_retune_charge(int power_w, int target_soc)
{
    return retune_charge(false, 0, power_w, target_soc);
}

esp_err_t deye_ctrl_retune_charge_seq(uint32_t seq, int power_w, int target_soc)
{
    return retune_charge(true, seq, power_w, target_soc);
}

bool deye_ctrl_get_power_confirmed(int *w, uint32_t *age_ms)
{
    portENTER_CRITICAL(&s_mux);
    bool cur  = s_o.mode != DEYE_MODE_NORMAL && s_mode_ok && s_conf_rev == s_o.rev &&
                s_confirmed_w == s_o.power_w;
    int  last = s_o.mode != DEYE_MODE_NORMAL ? s_last_conf_w : -1;
    uint32_t at = s_last_conf_ms;
    portEXIT_CRITICAL(&s_mux);
    if (w)      *w = last;
    if (age_ms) *age_ms = last >= 0 ? (uint32_t)(now_ms() - at) : UINT32_MAX;
    return cur;
}

esp_err_t deye_ctrl_set_preset(int power_w)
{
    if (power_w < DEYE_POWER_MIN) power_w = DEYE_POWER_MIN;
    if (power_w > DEYE_POWER_MAX) power_w = DEYE_POWER_MAX;
    portENTER_CRITICAL(&s_mux);
    bool normal = s_o.mode == DEYE_MODE_NORMAL;
    if (normal) s_o.power_w = s_o.user_power_w = power_w;
    portEXIT_CRITICAL(&s_mux);
    return normal ? ESP_OK : ESP_ERR_INVALID_STATE;
}

void deye_ctrl_power_snapshot(deye_power_snap_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s_mux);
    bool forced = s_o.mode != DEYE_MODE_NORMAL;
    out->mode         = s_o.mode;
    out->seq          = s_o.seq;
    out->rev          = s_o.rev;
    out->power_w      = s_o.power_w;
    out->user_power_w = s_o.user_power_w;
    out->confirmed    = forced && s_mode_ok && s_conf_rev == s_o.rev && s_confirmed_w == s_o.power_w;
    out->confirmed_w  = forced ? s_last_conf_w : -1;
    uint32_t at       = s_last_conf_ms;
    portEXIT_CRITICAL(&s_mux);
    out->conf_age_ms  = out->confirmed_w >= 0 ? (uint32_t)(now_ms() - at) : UINT32_MAX;
}

esp_err_t deye_ctrl_set_throttled(uint32_t seq, uint32_t rev, int power_w)
{
    if (power_w > DEYE_POWER_MAX) power_w = DEYE_POWER_MAX;
    /* Only a discharge has a sell power to throttle, and only the one -- and
     * the version of its set-points -- the correction was computed for (F08).
     * A new order (even of the same mode and watts: another seq) or a retune
     * (another rev) placed since the guard looked makes it stale: it must
     * neither land on the new values nor wake the writer. Compared in the
     * same critical section that changes the power, and cut to the user's
     * wish of THIS moment: a correction never raises past what is wanted. */
    portENTER_CRITICAL(&s_mux);
    /* 2026-12-24: a charge from the grid has a power to throttle too (the
     * SLS import guard) -- written as the charge values (power, current),
     * like a retune, the user's wish kept. Its floor is the charge floor. */
    bool chg  = s_o.mode == DEYE_MODE_FORCE_CHARGE;
    bool same = (s_o.mode == DEYE_MODE_FORCE_DISCHARGE || chg) && s_o.seq == seq && s_o.rev == rev;
    int  floor_w = chg ? DEYE_POWER_FLOOR : DEYE_POWER_MIN;
    if (power_w < floor_w) power_w = floor_w;
    if (same) {
        if (power_w > s_o.user_power_w) power_w = s_o.user_power_w;
        if (s_o.power_w != power_w) s_o.rev++;
        s_o.power_w = power_w;                /* user_power_w intentionally unchanged */
    }
    portEXIT_CRITICAL(&s_mux);
    if (!same) return ESP_ERR_INVALID_STATE;
    if (s_task) xTaskNotifyGive(s_task);
    return ESP_OK;
}

int deye_ctrl_normal_preview_why(deye_normal_row_t *rows, int max, uint8_t *why)
{
    if (!rows || max < DEYE_NORMAL_ROWS) return -1;
    uint16_t a[2], c[3], t[12], v[DEYE_NORMAL_ROWS];
    bool ka = read_block(REG_WORK_MODE, 2, a) == 0;
    bool kc = read_block(REG_NORMAL_126, 3, c) == 0;
    bool kt = read_block(166, 12, t) == 0;
    if (!ka && !kc && !kt) return -1;
    /* The same choice the writer would make now, serial included. */
    uint8_t w = np_pick(v, true);
    if (why) *why = w;
    for (int i = 0; i < DEYE_NORMAL_ROWS; i++) {
        bool k = i < 2 ? ka : i < 5 ? kc : kt;
        uint16_t have = i < 2 ? a[i] : i < 5 ? c[i - 2] : t[i - 5];
        rows[i] = (deye_normal_row_t){ k_np_reg[i], k ? have : 0, v[i], k };
    }
    return DEYE_NORMAL_ROWS;
}

int deye_ctrl_normal_preview(deye_normal_row_t *rows, int max)
{
    return deye_ctrl_normal_preview_why(rows, max, NULL);
}

/* ---------------- own Normal profile: take over, store, delete ---------------- */

const char *deye_ctrl_nprof_err_de(int err)
{
    switch (err) {
    case DEYE_NPE_OK:       return "";
    case DEYE_NPE_DEGRADED: return "Einstellungsspeicher nicht lesbar – es gilt das feste Profil";
    case DEYE_NPE_NO_BUS:   return "kein Steuerbus (RS485-Master) eingerichtet";
    case DEYE_NPE_FORCED:   return "ein Zwangsbetrieb läuft – seine Werte sind kein Normalprofil. Erst beenden";
    case DEYE_NPE_OWED:     return "die Rücknahme zu Normal ist noch nicht bestätigt";
    case DEYE_NPE_MOVED:    return "die Rücknahme gehört zu einem anderen Gerät als dem eingestellten Steuerziel";
    case DEYE_NPE_PENDING:  return "Normal ist angefordert, aber noch nicht bestätigt";
    case DEYE_NPE_READ:     return "nicht alle 17 Register konnten gelesen werden – nichts übernommen";
    case DEYE_NPE_RANGE:    return "mindestens ein Wert liegt außerhalb des zulässigen Bereichs – das ganze Profil wird abgelehnt";
    case DEYE_NPE_CHANGED:  return "inzwischen wurde ein Auftrag gegeben oder das Steuerziel geändert – bitte neu lesen";
    case DEYE_NPE_TOKEN:    return "das ist nicht die zuletzt gelesene und angezeigte Lesung – bitte neu lesen";
    case DEYE_NPE_STALE:    return "die Lesung ist älter als 10 Minuten – bitte neu lesen";
    case DEYE_NPE_STORE:    return "Speichern fehlgeschlagen";
    case DEYE_NPE_BINDING:  return "das Profil gehört zu einem anderen Steuerziel (Bus/Adresse)";
    default:                return "unbekannter Fehler";
    }
}

/* May a profile be taken from the device NOW? Only while nothing of ours is
 * (or may still be) in the inverter: the values of a forced charge -- 99 % in
 * every window, grid charge on -- must never become somebody's "Normal". */
static int np_takeover_block(uint32_t *seq, int *bus, uint8_t *slave)
{
    if (nvs_store_degraded()) return DEYE_NPE_DEGRADED;
    int b = -1; uint8_t sl = 0;
    modbus_rtu_deye_target(&b, &sl);
    if (bus)   *bus = b;
    if (slave) *slave = sl;
    if (b < 0 || b >= 0xFF) return DEYE_NPE_NO_BUS;
    portENTER_CRITICAL(&s_mux);
    order_t o = s_o;
    bool busy = s_busy, mode_ok = s_mode_ok;
    portEXIT_CRITICAL(&s_mux);
    if (seq) *seq = o.seq;
    if (o.mode != DEYE_MODE_NORMAL) return DEYE_NPE_FORCED;
    if (s_tgt_moved) return DEYE_NPE_MOVED;
    uint8_t stored = nvs_store_get_deye_mode();
    if (s_owed || (stored != DEYE_MODE_NORMAL && stored < DEYE_MODE_COUNT)) return DEYE_NPE_OWED;
    if (o.full || busy || (o.seq != 0 && !mode_ok)) return DEYE_NPE_PENDING;
    return DEYE_NPE_OK;
}

static void np_cand_clear(void)
{
    portENTER_CRITICAL(&s_mux);
    s_np_cand_token = 0;
    portEXIT_CRITICAL(&s_mux);
}

int deye_ctrl_nprof_read(deye_nprof_read_t *out)
{
    if (!out) return DEYE_NPE_READ;
    memset(out, 0, sizeof(*out));
    np_cand_clear();                      /* a new read replaces the one before */
    uint32_t seq0 = 0;
    int bus = -1; uint8_t slave = 0;
    int e = np_takeover_block(&seq0, &bus, &slave);
    if (e) return e;
    out->bus = (uint8_t)bus; out->slave = slave;

    uint16_t a[2], c[3], t[12], fx[DEYE_NORMAL_ROWS];
    np_fixed(fx);
    bool ka = read_block(REG_WORK_MODE, 2, a) == 0;
    bool kc = read_block(REG_NORMAL_126, 3, c) == 0;
    bool kt = read_block(166, 12, t) == 0;
    np_read_serial(out->sn);              /* "" when the model does not answer it */

    deye_nprof_t p;
    memset(&p, 0, sizeof(p));
    p.bus = (uint8_t)bus; p.slave = slave;
    memcpy(p.sn, out->sn, sizeof(p.sn));
    bool unread = false, range = false;
    for (int i = 0; i < DEYE_NORMAL_ROWS; i++) {
        deye_nprof_row_t *r = &out->row[i];
        bool k = i < 2 ? ka : i < 5 ? kc : kt;
        uint16_t have = i < 2 ? a[i] : i < 5 ? c[i - 2] : t[i - 5];
        r->reg = k_np_reg[i]; r->fixed = fx[i];
        r->lo = k_np_range[i].lo; r->hi = k_np_range[i].hi;
        r->known = k; r->have = k ? have : 0; r->store = r->have;
        if (!k)                                   { r->verdict = DEYE_NPV_UNREAD; unread = true; }
        else if (have < r->lo || have > r->hi)    { r->verdict = DEYE_NPV_RANGE;  range = true; }
        else if (i >= NP_GRID_FIRST && have != 0) { r->verdict = DEYE_NPV_FORCED_OFF; r->store = 0; }
        else                                        r->verdict = DEYE_NPV_OK;
        p.val[i] = r->store;
    }
    out->n = DEYE_NORMAL_ROWS;
    if (unread) return DEYE_NPE_READ;
    if (range || !np_valid(&p)) return DEYE_NPE_RANGE;

    /* Still the state it was read in? An order placed meanwhile may have
     * written half of what was just read. */
    uint32_t seq1 = 0;
    int bus1 = -1; uint8_t slave1 = 0;
    e = np_takeover_block(&seq1, &bus1, &slave1);
    if (e) return e;
    if (seq1 != seq0 || bus1 != bus || slave1 != slave) return DEYE_NPE_CHANGED;

    /* The token names THIS read: its values, its binding and its moment. */
    uint32_t now = now_ms(), h = 2166136261u;
    const uint8_t *q = (const uint8_t *)&p;
    for (size_t i = 0; i < sizeof(p); i++) { h ^= q[i]; h *= 16777619u; }
    portENTER_CRITICAL(&s_mux);
    h ^= now * 2654435761u + (++s_np_nonce) * 40503u;
    if (h == 0) h = 1;
    s_np_cand = p; s_np_cand_seq = seq0; s_np_cand_ms = now; s_np_cand_token = h;
    portEXIT_CRITICAL(&s_mux);
    out->token = h;
    return DEYE_NPE_OK;
}

int deye_ctrl_nprof_save(uint32_t token)
{
    /* Under the marker lock, like the placing of an order: a forced mode
     * either was placed before (refused here) or comes after the profile is
     * stored. */
    marker_lock();
    portENTER_CRITICAL(&s_mux);
    deye_nprof_t p = s_np_cand;
    uint32_t ct = s_np_cand_token, cseq = s_np_cand_seq, cms = s_np_cand_ms;
    portEXIT_CRITICAL(&s_mux);
    int ret = DEYE_NPE_OK;
    uint32_t seq = 0;
    int bus = -1; uint8_t slave = 0;
    if (!token || !ct || token != ct) ret = DEYE_NPE_TOKEN;
    else if ((uint32_t)(now_ms() - cms) > DEYE_NPROF_TOKEN_MAX_S * 1000u) ret = DEYE_NPE_STALE;
    else if ((ret = np_takeover_block(&seq, &bus, &slave)) != DEYE_NPE_OK) { }
    else if (seq != cseq || bus != (int)p.bus || slave != p.slave) ret = DEYE_NPE_CHANGED;
    else if (!np_valid(&p)) ret = DEYE_NPE_RANGE;
    else if (np_store(&p) != ESP_OK) ret = DEYE_NPE_STORE;
    else {
        np_cand_clear();                  /* one confirmation, one save */
        ctl_log("Web", "Deye: eigenes Normalprofil gespeichert (Bus %u, Adresse %u, %s%s)", (unsigned)p.bus,
                (unsigned)p.slave, p.sn[0] ? "Seriennummer " : "ohne Seriennummer", p.sn);
    }
    marker_unlock();
    return ret;
}

int deye_ctrl_nprof_delete(void)
{
    if (nvs_store_degraded()) return DEYE_NPE_DEGRADED;
    np_load();
    if (nvs_store_erase_deye_nprof() != ESP_OK) return DEYE_NPE_STORE;
    portENTER_CRITICAL(&s_mux);
    bool had = s_np_stored || s_np_foreign;
    memset(&s_np, 0, sizeof(s_np));
    s_np_stored = s_np_foreign = false;
    s_np_loaded = true;
    s_np_cand_token = 0;
    portEXIT_CRITICAL(&s_mux);
    if (had) ctl_log("Web", "Deye: eigenes Normalprofil gelöscht – Normal schreibt wieder das feste Profil");
    return DEYE_NPE_OK;
}

bool deye_ctrl_nprof_export(deye_nprof_t *out)
{
    np_load();
    portENTER_CRITICAL(&s_mux);
    bool stored = s_np_stored;
    if (stored && out) *out = s_np;
    portEXIT_CRITICAL(&s_mux);
    return stored;
}

void deye_ctrl_nprof_import_target(int *bus, uint8_t *slave, bool *pending)
{
    /* Read the way modbus_rtu.c will read it at the next start (load_cfg,
     * clamp_cfg): nothing readable -> its defaults, which enable no master;
     * an unknown role counts as master, slave id 0 as 1. */
    mb_rtu_cfg_t c;
    memset(&c, 0, sizeof(c));
    int b = -1; uint8_t id = 0;
    if (nvs_store_get_mb_rtu(&c, sizeof(c)) == ESP_OK) {
        for (int i = 0; i < MB_RTU_BUSES; i++)
            if (c.bus[i].role > MB_RTU_SLAVE) c.bus[i].role = MB_RTU_MASTER;
        b = mb_rtu_deye_bus_of(&c);
        if (b >= 0) id = c.bus[b].slave_id ? c.bus[b].slave_id : 1;
    }
    int rb = -1; uint8_t rs = 0;
    modbus_rtu_deye_target(&rb, &rs);
    if (bus)     *bus = b;
    if (slave)   *slave = id;
    if (pending) *pending = b != rb || (b >= 0 && id != rs);
}

int deye_ctrl_nprof_import(const deye_nprof_t *in, int tgt_bus, uint8_t tgt_slave, bool check)
{
    if (!in) return DEYE_NPE_RANGE;
    if (nvs_store_degraded()) return DEYE_NPE_DEGRADED;
    deye_nprof_t p = *in;
    p.sn[DEYE_NPROF_SN_LEN] = '\0';
    if (!np_valid(&p)) return DEYE_NPE_RANGE;
    /* Against the target the caller names (the one in force once the import
     * is complete), not the running one: see deye_ctrl_nprof_import_target. */
    if (tgt_bus != (int)p.bus || tgt_slave != p.slave) return DEYE_NPE_BINDING;
    if (check) return DEYE_NPE_OK;
    if (np_store(&p) != ESP_OK) return DEYE_NPE_STORE;
    ctl_log("Web", "Deye: eigenes Normalprofil aus einer Sicherung übernommen (Bus %u, Adresse %u)",
            (unsigned)p.bus, (unsigned)p.slave);
    return DEYE_NPE_OK;
}

void deye_ctrl_nprof_status(deye_nprof_status_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    uint16_t v[DEYE_NORMAL_ROWS];
    out->why = np_pick(v, false);         /* no bus access: binding and store only */
    portENTER_CRITICAL(&s_mux);
    out->stored = s_np_stored;
    if (s_np_stored) out->prof = s_np;
    portEXIT_CRITICAL(&s_mux);
    out->cur_bus = -1;
    modbus_rtu_deye_target(&out->cur_bus, &out->cur_slave);
    out->last_valid = s_np_last_valid;
    out->last_why   = s_np_last;
    memcpy(out->reg, k_np_reg, sizeof(out->reg));
    np_fixed(out->fixed);
}
