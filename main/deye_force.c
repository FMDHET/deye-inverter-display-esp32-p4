#include "deye_force.h"
#include "deye_ctrl.h"
#include "modbus_rtu.h"
#include "energy_mgr.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

static const char *TAG = "deye_force";

#define DF_CLOCK_OK  1700000000LL

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static deye_force_t s_f;                 /* under s_mux */

static deye_mode_t ctrl_mode(uint8_t m)
{
    return m == DEYE_FORCE_CHARGE ? DEYE_MODE_FORCE_CHARGE : DEYE_MODE_FORCE_DISCHARGE;
}

/* Uptime of the last FRESH SoC of the running session. Monotonic: the floor
 * of a discharge must not hang on the wall clock. */
static int64_t s_soc_seen_ms;
static int64_t up_ms(void) { return esp_timer_get_time() / 1000; }

/* A SoC that can be acted on: the Deye answers, the value is a SoC -- and it
 * was MEASURED recently. The online flag alone is not enough: when no new
 * poll round comes about (register and bridge requests served first) it
 * keeps standing, and an old, formally valid value used to renew the
 * 120-second grace period on every tick, for as long as it liked.
 *
 * Value and age come from the battery poll ITSELF (modbus_rtu_deye_soc: the
 * moment register 588 was read), not from the live snapshot: that one's age
 * counts from the end of the whole poll round, which with slow follow-up
 * requests is seconds to minutes later -- the 120-second deadline then began
 * that much late. */
static bool soc_usable(float *soc, uint32_t *age_ms)
{
    mb_deye_live_t l;
    modbus_rtu_get_deye_live(&l);
    float v = NAN; uint32_t age = UINT32_MAX;
    if (!modbus_rtu_deye_soc(&v, &age)) return false;
    if (!(l.valid && l.online && age <= DEYE_FORCE_SOC_FRESH_MS &&
          isfinite(v) && v >= 0.0f && v <= 100.0f)) return false;
    *soc = v; *age_ms = age;
    return true;
}

/* End the session; back to Normal only if the Deye still runs OUR order --
 * by its number, so a takeover by someone else is left alone even when it
 * asks for the same mode and power. */
static void finish(const deye_force_t *seen, const char *why, bool to_normal)
{
    if (to_normal) deye_ctrl_release(seen->seq, (deye_src_t)seen->src);
    portENTER_CRITICAL(&s_mux);
    /* By the order's number: two sessions of the same mode and length started
     * within one second are still two sessions. */
    if (s_f.mode && s_f.seq == seen->seq) {
        s_f.mode = DEYE_FORCE_OFF;
        s_f.active = false;
        snprintf(s_f.end, sizeof(s_f.end), "%s", why);
    }
    portEXIT_CRITICAL(&s_mux);
    ESP_LOGW(TAG, "Zwangsbetrieb Deye beendet: %s", why);
}

/* The session, taken over in deye_ctrl's placing step (F05): order number,
 * floor, end, device and the SoC measurement it was checked against go into
 * s_f together, before any other order can be placed. A session written
 * AFTER deye_ctrl returned could be overwritten by a slower caller with an
 * older order -- watching order 10 while order 11 ran. */
typedef struct {
    deye_force_mode_t mode;
    uint16_t   w, minutes;
    uint8_t    soc;
    deye_src_t src;
    int64_t    now;
    uint32_t   age_ms;                    /* the quick look's SoC age (discharge) */
} take_t;

static void take(const deye_placed_t *p, void *arg)
{
    const take_t *t = (const take_t *)arg;
    int64_t seen_ms = up_ms() - (int64_t)(p->soc_checked ? p->soc_age_ms : t->age_ms);
    portENTER_CRITICAL(&s_mux);
    s_f.mode = (uint8_t)t->mode; s_f.w = t->w; s_f.until = t->now + (int64_t)t->minutes * 60;
    s_f.soc = t->soc; s_f.active = true; s_f.end[0] = '\0';
    s_f.seq = p->seq; s_f.soc_seen = t->now; s_f.src = (uint8_t)t->src;
    s_f.bus = p->bus; s_f.slave = p->slave;
    s_soc_seen_ms = seen_ms;              /* a discharge: when its SoC was measured */
    portEXIT_CRITICAL(&s_mux);
}

esp_err_t deye_force_set(deye_force_mode_t mode, uint16_t w, uint16_t minutes, uint8_t soc, int64_t now)
{
    return deye_force_set_from(DEYE_SRC_WEB, mode, w, minutes, soc, now);
}

esp_err_t deye_force_set_from(deye_src_t src, deye_force_mode_t mode, uint16_t w, uint16_t minutes, uint8_t soc,
                              int64_t now)
{
    if (src != DEYE_SRC_MQTT) src = DEYE_SRC_WEB;
    if (mode == DEYE_FORCE_OFF) {
        portENTER_CRITICAL(&s_mux);
        deye_force_t f = s_f;
        portEXIT_CRITICAL(&s_mux);
        if (f.mode) finish(&f, "von Hand beendet", true);
        return ESP_OK;
    }
    if (mode != DEYE_FORCE_CHARGE && mode != DEYE_FORCE_DISCHARGE) return ESP_ERR_INVALID_ARG;
    if (w < DEYE_FORCE_MIN_W || w > DEYE_POWER_MAX) return ESP_ERR_INVALID_ARG;
    if (minutes == 0) minutes = 60;
    if (minutes > DEYE_FORCE_MAX_MIN) return ESP_ERR_INVALID_ARG;
    if (soc < 10 || soc > 100) return ESP_ERR_INVALID_ARG;
    if (now < DF_CLOCK_OK) return DEYE_ERR_NO_CLOCK;
    /* F03: the session is watched on the energy manager's task. Without it
     * nothing ends a charge at its SoC nor reports the end; a new session
     * is not started then (OFF above stays possible). */
    if (!em_mgr_started(1) || em_mgr_round_age_s() > DEYE_FORCE_EM_STALE_S) {
        ESP_LOGE(TAG, "refused: the energy manager task that watches the session does not run");
        return DEYE_ERR_NO_MONITOR;
    }
    /* A discharge has no floor in the inverter: it only starts with a SoC
     * that can be seen, and above the floor -- it used to start blind and
     * then watch a value that never came. A quick look here (with the live
     * record's online flag); the check that counts is deye_ctrl's, on the
     * SoC of the device it has locked for the order (F05). */
    uint32_t age = 0;
    if (mode == DEYE_FORCE_DISCHARGE) {
        float have = 0;
        if (!soc_usable(&have, &age)) return DEYE_FORCE_ERR_NO_SOC;
        if (have <= soc) return DEYE_FORCE_ERR_SOC_LOW;
    }
    /* The charge target goes into the inverter; for a discharge the TOU
     * SoC is not a floor, so 100 there and the floor in the order. The
     * session is taken over in the step that places the order (take()). */
    take_t t = { .mode = mode, .w = w, .minutes = minutes, .soc = soc, .src = src, .now = now,
                 .age_ms = age };
    uint32_t seq = 0;
    esp_err_t e = deye_ctrl_apply_timed(src, ctrl_mode(mode), w, mode == DEYE_FORCE_CHARGE ? soc : 100,
                                        mode == DEYE_FORCE_DISCHARGE ? soc : 0, (uint32_t)minutes * 60u,
                                        take, &t, &seq);
    if (e != ESP_OK) return e;
    ESP_LOGW(TAG, "Deye %s %u W, %u min, bis %u %% (#%u)", mode == DEYE_FORCE_CHARGE ? "Zwangsladen" : "Zwangsentladen",
             w, minutes, soc, (unsigned)seq);
    return ESP_OK;
}

void deye_force_tick(int64_t now)
{
    portENTER_CRITICAL(&s_mux);
    deye_force_t f = s_f;
    portEXIT_CRITICAL(&s_mux);
    if (!f.mode) return;

    /* Someone else changed the Deye (display, MQTT, sweep, deye_ctrl's own
     * fallback at the end of the time): the session is over, nothing to undo. */
    bool ours = deye_ctrl_get_seq() == f.seq && deye_ctrl_get_mode() == ctrl_mode(f.mode);
    if (!ours) {
        /* The writer may have ended it itself (F03): at the time limit, at
         * the floor, or blind for too long -- it says which. */
        uint8_t why = deye_ctrl_end_reason(f.seq);
        bool timeout = why == DEYE_END_TIME ||
                       (why == DEYE_END_NONE && now >= DF_CLOCK_OK && now >= f.until - 15);
        finish(&f, why == DEYE_END_FLOOR    ? "Ziel-SoC erreicht"
                 : why == DEYE_END_SOC_LOST ? "SoC-Messung ausgefallen"
                 : timeout                  ? "Zeit abgelaufen"
                 :                            "am Display oder per MQTT geändert", false);
        return;
    }
    if (now >= DF_CLOCK_OK && now >= f.until) { finish(&f, "Zeit abgelaufen", true); return; }

    float have = 0; uint32_t age = 0;
    if (soc_usable(&have, &age)) {
        if ((f.mode == DEYE_FORCE_CHARGE && have >= f.soc) ||
            (f.mode == DEYE_FORCE_DISCHARGE && have <= f.soc)) {
            finish(&f, "Ziel-SoC erreicht", true);
            return;
        }
        portENTER_CRITICAL(&s_mux);
        /* seen WHEN IT WAS MEASURED, not when we looked at it */
        if (s_f.seq == f.seq) { s_f.soc_seen = now; s_soc_seen_ms = up_ms() - (int64_t)age; }
        portEXIT_CRITICAL(&s_mux);
    } else if (f.mode == DEYE_FORCE_DISCHARGE &&
               up_ms() - s_soc_seen_ms > (int64_t)DEYE_FORCE_SOC_LOST_S * 1000) {
        /* Discharging without seeing the SoC: the floor cannot be kept. A
         * short gap is ridden out; after that the session ends. Whether
         * Normal reaches the inverter over the same broken bus is another
         * matter -- deye_ctrl keeps it owed and shows that. */
        finish(&f, "SoC-Messung ausgefallen", true);
        return;
    }
}

void deye_force_get(deye_force_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s_mux);
    *out = s_f;
    portEXIT_CRITICAL(&s_mux);
}
