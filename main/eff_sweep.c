#include "eff_sweep.h"
#include "esp_attr.h"
#include "deye_ctrl.h"
#include "modbus_tcp.h"      /* the grid meter, for the cross-check */

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

static const char *TAG = "eff_sweep";

/* Everything below is guarded by s_lock: the task ticks it, the web handler
 * starts, stops and reads it. A mutex, not a spinlock -- the tick calls into
 * deye_ctrl, which writes NVS. */
static eff_sweep_status_t s_st;
static SemaphoreHandle_t  s_lock;
static TaskHandle_t       s_task;
static volatile bool      s_stop_req;

static uint32_t s_t0_ms;            /* sweep start                           */
static uint32_t s_step_t0_ms;       /* current step's power was applied      */
static uint32_t s_pause_until_ms;
static uint32_t s_offline_ms;       /* Deye silent since (0 = it answers)    */
static bool     s_applied;          /* deye_ctrl holds a mode we put there   */
static uint8_t  s_exp_mode;         /* ... which one                         */
static int      s_exp_power;        /* ... at which user power               */
static uint32_t s_exp_seq;          /* ... and under which order number      */
static int      s_user_power0;      /* the slider value before the sweep     */
static uint32_t s_writes0;          /* deye_ctrl's wear counter at the start */
static uint32_t s_last_round;       /* last poll round taken into a step     */
static uint32_t s_conf_ms;          /* step first seen confirmed (0 = not yet) */
static uint32_t s_nosoc_ms;         /* no valid SoC since (0 = there is one) */

/* F04: a SoC that may release or end a step. The live record says whether
 * register 588 held a percentage (bat_soc_ok); checked here once more --
 * finite and 0..100 -- because what follows compares it with the limits and
 * converts it to 8 bits: 65535 passed "above the lower limit" and the cast
 * of a NAN is undefined. Fresh: the round it came from still counts. */
static bool soc_valid(const mb_deye_live_t *l, uint8_t *pct)
{
    if (!(l->valid && l->online && l->age_ms < 10000 && l->bat_soc_ok)) return false;
    float v = l->bat_soc;
    if (!isfinite(v) || v < 0.0f || v > 100.0f) return false;
    if (pct) *pct = (uint8_t)(v + 0.5f);
    return true;
}

static uint32_t now_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }
static void     lock(void)   { if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY); }
static void     unlock(void) { if (s_lock) xSemaphoreGive(s_lock); }

/* The clamp deye_ctrl will apply: the sweep's own floor for a forced step,
 * the normal range for Normal (whose power is only the slider value). */
static int clamp_power(int w, int floor_w)
{
    return w < floor_w ? floor_w : (w > DEYE_POWER_MAX ? DEYE_POWER_MAX : w);
}

/* Put a mode or a power into deye_ctrl and remember what we expect it to
 * hold, so a change from anywhere else can be told apart from our own.
 * Not ESP_OK: deye_ctrl refused (no control bus, the marker could not be
 * stored, Normal owed to another device) -- nothing of ours is in force then
 * and the expectation is left as it was; the caller ends the sweep. */
static esp_err_t put(uint8_t mode, int power_w)
{
    uint32_t seq = s_exp_seq;
    esp_err_t e;
    if (mode == DEYE_MODE_NORMAL) {
        power_w = clamp_power(power_w, DEYE_POWER_MIN);
        e = deye_ctrl_apply_from(DEYE_SRC_SWEEP, DEYE_MODE_NORMAL, power_w, &seq);
    } else {
        power_w = clamp_power(power_w, DEYE_POWER_FLOOR);
        if (s_applied && deye_ctrl_get_mode() == (deye_mode_t)mode)
            e = deye_ctrl_retune(power_w);      /* keeps the order's number */
        else
            e = deye_ctrl_apply_sweep_seq((deye_mode_t)mode, power_w, &seq);
    }
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "deye_ctrl refused %s %d W (0x%x)", deye_ctrl_mode_name((deye_mode_t)mode),
                 power_w, (unsigned)e);
        return e;
    }
    s_exp_seq   = seq;
    s_applied   = true;
    s_exp_mode  = mode;
    s_exp_power = power_w;
    return ESP_OK;
}

/* The step's power is IN the inverter: our order, the set-points asked for
 * now (deye_ctrl's `confirmed` refers to the current version, never to the
 * one before a retune or a throttle), and the power read back is the one
 * requested. All of it together -- "no failed register" alone is also true
 * while the write has not even started. */
static bool step_confirmed(const deye_ctrl_status_t *cs)
{
    return cs->seq == s_exp_seq && cs->mode == (deye_mode_t)s_exp_mode &&
           cs->confirmed && cs->confirmed_w == cs->power_w;
}

/* Mark the steps of `mode` from `from` on as skipped, as far as they run. */
static void skip_mode(int from, uint8_t mode)
{
    for (int i = from; i < s_st.nsteps && s_st.step[i].mode == mode; i++)
        if (s_st.step[i].state == STEP_PENDING) s_st.step[i].state = STEP_SKIPPED;
}

/* End the sweep. `normal` writes Normal -- but only over a mode the sweep put
 * there itself: after an outside change the inverter is the user's again. */
static void finish(uint8_t state, const char *why, bool normal)
{
    for (int i = s_st.cur; i < s_st.nsteps; i++) {
        eff_sweep_step_t *p = &s_st.step[i];
        if (p->state == STEP_MEASURE && p->n) p->state = STEP_DONE;   /* keep it */
        else if (p->state != STEP_DONE)       p->state = STEP_SKIPPED;
    }
    /* Only over the sweep's OWN order, by its number: a person who took over
     * the very same step at the very same watts keeps what they ordered. */
    if (normal && s_applied && deye_ctrl_get_mode() != DEYE_MODE_NORMAL)
        if (deye_ctrl_release(s_exp_seq, DEYE_SRC_SWEEP) == ESP_OK)
            deye_ctrl_set_preset(s_user_power0);    /* the user's slider value again */
    deye_ctrl_status_t cs;
    deye_ctrl_get_status(&cs);
    s_st.writes  = cs.writes - s_writes0;     /* the closing Normal is wear too */
    s_applied    = false;
    s_st.paused  = false;
    s_st.state   = state;
    s_st.step_s  = 0;
    snprintf(s_st.why, sizeof(s_st.why), "%s", why);
    ESP_LOGW(TAG, "sweep %s: %s", state == SWEEP_DONE ? "done" : "aborted", why);
}

/* The current step's part of a tick. True when it handed over to the next
 * step, which then starts in the same second -- otherwise every step would
 * last one tick longer than asked, 38 s over a default sweep. */
static bool step_tick(uint32_t now, const mb_deye_live_t *l, bool online,
                      const deye_ctrl_status_t *cs, bool grid_ok, float grid_w)
{
    eff_sweep_step_t *p = &s_st.step[s_st.cur];
    const eff_sweep_req_t *rq = &s_st.req;
    bool    dis   = p->mode == DEYE_MODE_FORCE_DISCHARGE;
    uint8_t soc   = 0;
    bool    sok   = soc_valid(l, &soc);   /* F04: no step on a SoC that is none */
    bool    limit = sok && (dis ? soc <= rq->soc_min : soc >= rq->soc_max);
    s_st.step_s   = p->state == STEP_PENDING ? 0 : (now - s_step_t0_ms) / 1000u;

    switch (p->state) {
    case STEP_PENDING:
        if (!online || !sok) return false;               /* wait for the Deye and its SoC */
        if (limit) {
            skip_mode(s_st.cur, p->mode);
            while (s_st.cur < s_st.nsteps && s_st.step[s_st.cur].state == STEP_SKIPPED)
                s_st.cur++;
            ESP_LOGI(TAG, "SoC %u %% -> %s steps skipped", soc, dis ? "discharge" : "charge");
            return false;
        }
        if (s_applied && s_exp_mode != DEYE_MODE_NORMAL && s_exp_mode != p->mode) {
            /* Direction change: through Normal (see eff_sweep.h). */
            if (put(DEYE_MODE_NORMAL, s_user_power0) != ESP_OK) {
                finish(SWEEP_ABORTED, "Deye hat die Rückkehr zu Normal abgelehnt", true);
                return false;
            }
            s_st.paused      = true;
            s_pause_until_ms = now + SWEEP_PAUSE_S * 1000u;
            return false;
        }
        if (put(p->mode, p->target_w) != ESP_OK) {
            /* Refused at acceptance: the step is not in force and never will
             * be. Measuring on would book whatever the inverter does on its
             * own under this step's watts. */
            finish(SWEEP_ABORTED, "Deye hat den Auftrag abgelehnt \u2013 Grund im Protokoll", true);
            return false;
        }
        p->state     = STEP_SETTLE;
        p->soc0      = soc;
        s_step_t0_ms = now;
        s_conf_ms    = 0;
        s_st.step_s  = 0;
        ESP_LOGI(TAG, "step %u/%u: %s %u W", s_st.cur + 1, s_st.nsteps,
                 dis ? "discharge" : "charge", p->target_w);
        return false;

    case STEP_SETTLE:
        if (limit) {                                /* nothing measured yet */
            p->state = STEP_SKIPPED;
            skip_mode(s_st.cur, p->mode);
            while (s_st.cur < s_st.nsteps && s_st.step[s_st.cur].state == STEP_SKIPPED)
                s_st.cur++;
            return false;
        }
        if (step_confirmed(cs)) { if (!s_conf_ms) s_conf_ms = now ? now : 1; }
        else                      s_conf_ms = 0;
        if (cs->power_w < cs->user_power_w) p->throttled = 1;
        if (now - s_step_t0_ms >= rq->settle_s * 1000u) {
            /* Normally deye_ctrl has written and read back the step's power
             * long before this. A step whose power the inverter did not take
             * measures some other power -- worse than no step. So:
             *   refused (the read-back differs)  -> end the sweep;
             *   still to be written or on the bus (slow bus, an SLS throttle
             *   in between) -> keep waiting, SWEEP_CONFIRM_MAX_S at most;
             *   confirmed, but only just -> let the inverter get there first.
             * The measuring window keeps its full length: its clock is set
             * back to "settling just over" when it finally starts. */
            uint32_t over = now - s_step_t0_ms - rq->settle_s * 1000u;
            if (!s_conf_ms) {
                if (cs->seq == s_exp_seq && cs->state == DEYE_ST_FAILED) {
                    finish(SWEEP_ABORTED, "Wechselrichter hat die Leistung nicht best\u00e4tigt", true);
                    return false;
                }
                if (over >= SWEEP_CONFIRM_MAX_S * 1000u) {
                    finish(SWEEP_ABORTED, "Best\u00e4tigung der Leistung blieb aus", true);
                    return false;
                }
                return false;
            }
            if (now - s_conf_ms < SWEEP_CONFIRM_SETTLE_S * 1000u) return false;
            p->state     = STEP_MEASURE;
            p->soc0      = soc;
            p->late_s    = (uint16_t)(over / 1000u);
            s_step_t0_ms = now - rq->settle_s * 1000u;
            s_st.step_s  = rq->settle_s;
            s_last_round = l->rounds;       /* rounds from the settling don't count */
        }
        return false;

    case STEP_MEASURE:
        if (online && sok && l->rounds != s_last_round) {
            s_last_round = l->rounds;
            p->soc1 = soc;
            /* Only rounds the curve counted too (steady, plausible), and only
             * in the step's direction -- a zero crossing is no measurement. */
            /* ... and only while the power in the inverter is the one
             * asked for: a throttle or retune still on its way makes the
             * round a measurement of the power before it. A throttled step
             * measures the power it got (eff_sweep.h) and says so. */
            if (cs->power_w < cs->user_power_w) p->throttled = 1;
            if (step_confirmed(cs) && l->eff_ok && (dis ? l->bat_p > 0.0f : l->bat_p < 0.0f)) {
                float dc = l->bat_p + l->pv_total;   /* + = feeds the inverter */
                float ac = -l->inv_total;            /* + = delivers on AC     */
                p->in_sum  += dis ? dc : -ac;
                p->out_sum += dis ? (ac > 0.0f ? ac : 0.0f) : -dc;
                p->ac_sum  += ac;
                p->pv_sum  += l->pv_total;
                p->n++;
                if (grid_ok) {
                    p->grid_sum += grid_w;
                    p->ac_g_sum += ac;
                    p->n_grid++;
                }
            }
        }
        if (limit || now - s_step_t0_ms >= rq->dwell_s * 1000u) {
            p->state = STEP_DONE;
            s_st.cur++;
            if (limit) {
                skip_mode(s_st.cur, p->mode);
                while (s_st.cur < s_st.nsteps && s_st.step[s_st.cur].state == STEP_SKIPPED)
                    s_st.cur++;
            }
            return true;                            /* next step in this same second */
        }
        return false;

    default:
        s_st.cur++;                                 /* done/skipped: move on */
        return true;
    }
}

/* One second of the sweep. Pure apart from deye_ctrl: the live values and
 * the grid reading are handed in, so the host test can drive it. */
static void sweep_tick(uint32_t now, const mb_deye_live_t *l, bool grid_ok, float grid_w)
{
    if (s_st.state != SWEEP_RUNNING) { s_stop_req = false; return; }

    deye_ctrl_status_t cs;
    deye_ctrl_get_status(&cs);
    s_st.elapsed_s = (now - s_t0_ms) / 1000u;
    s_st.writes    = cs.writes - s_writes0;

    /* A takeover from outside comes FIRST, before the sweep's own stop: the
     * order's number tells it even when mode and watts are the same. */
    if (s_applied && (deye_ctrl_get_seq() != s_exp_seq ||
                      deye_ctrl_get_mode() != (deye_mode_t)s_exp_mode ||
                      deye_ctrl_get_user_power() != s_exp_power)) {
        s_stop_req = false;
        finish(SWEEP_ABORTED, "Betriebsart oder Leistung von außen geändert", false);
        return;
    }
    if (s_stop_req) {
        s_stop_req = false;
        finish(SWEEP_ABORTED, "abgebrochen", true);
        return;
    }

    bool online = l->valid && l->online && l->age_ms < 10000;
    if (online) {
        s_offline_ms = 0;
    } else if (!s_offline_ms) {
        s_offline_ms = now ? now : 1;
    } else if (now - s_offline_ms >= SWEEP_OFFLINE_S * 1000u) {
        finish(SWEEP_ABORTED, "Deye antwortet nicht mehr", true);
        return;
    }

    /* F04: the SoC limits cannot be watched without a valid SoC. A short
     * gap is waited out (no step is released meanwhile, no round counted);
     * after SWEEP_OFFLINE_S the sweep ends and goes back to Normal. */
    if (soc_valid(l, NULL)) {
        s_nosoc_ms = 0;
    } else if (online) {
        if (!s_nosoc_ms) s_nosoc_ms = now ? now : 1;
        else if (now - s_nosoc_ms >= SWEEP_OFFLINE_S * 1000u) {
            finish(SWEEP_ABORTED, "kein g\u00fcltiger Ladestand vom Deye", true);
            return;
        }
    }

    if (s_st.paused) {
        if ((int32_t)(now - s_pause_until_ms) < 0) return;
        s_st.paused = false;
    }
    for (int pass = 0; pass < 2; pass++) {
        if (s_st.cur >= s_st.nsteps) {
            finish(SWEEP_DONE, "fertig", true);
            return;
        }
        if (!step_tick(now, l, online, &cs, grid_ok, grid_w)) return;
    }
}

/* Sort ascending, drop duplicates. Returns the new count. */
static int sort_powers(uint16_t *p, int n)
{
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && p[j - 1] > p[j]; j--) {
            uint16_t t = p[j]; p[j] = p[j - 1]; p[j - 1] = t;
        }
    int m = 0;
    for (int i = 0; i < n; i++)
        if (!m || p[m - 1] != p[i]) p[m++] = p[i];
    return m;
}

static esp_err_t refuse(char *err, size_t len, const char *why)
{
    if (err && len) snprintf(err, len, "%s", why);
    return ESP_ERR_INVALID_ARG;
}

esp_err_t eff_sweep_start(const eff_sweep_req_t *in, char *err, size_t errlen)
{
    if (!in) return refuse(err, errlen, "keine Angaben");
    eff_sweep_req_t rq = *in;

    if (!(rq.dirs & (SWEEP_DIR_DIS | SWEEP_DIR_CHG)))
        return refuse(err, errlen, "Laden, Entladen oder beides wählen");
    if (rq.npow < 1 || rq.npow > SWEEP_MAX_POWERS)
        return refuse(err, errlen, "1 bis 20 Leistungsstufen");
    for (int i = 0; i < rq.npow; i++)
        if (rq.pow[i] < DEYE_POWER_FLOOR || rq.pow[i] > DEYE_POWER_MAX)
            return refuse(err, errlen, "Leistungen von 250 bis 20000 W");
    rq.npow = (uint8_t)sort_powers(rq.pow, rq.npow);
    /* 30 s is enough for an electrical operating point: the inverter takes
     * its new power within a few seconds, the battery register lags by about
     * three rounds, and the steadiness test drops those rounds anyway. 20 s
     * of measuring are ten poll rounds. */
    if (rq.dwell_s < 30 || rq.dwell_s > 1800)
        return refuse(err, errlen, "Dauer je Stufe 30 s bis 30 min");
    if (rq.settle_s < 10 || rq.settle_s + 20 > rq.dwell_s)
        return refuse(err, errlen, "Einschwingzeit ab 10 s und mindestens 20 s kürzer als die Stufe");
    if (rq.soc_min < 5 || rq.soc_max > 100 || rq.soc_min + 10 > rq.soc_max)
        return refuse(err, errlen, "SoC-Grenzen: unten ab 5 %, oben bis 100 %, 10 % Abstand");
    if ((uint32_t)rq.npow * rq.dwell_s > SWEEP_DIR_MAX_S)
        return refuse(err, errlen, "Eine Richtung darf höchstens 110 min dauern (2-h-Grenze der Zwangsmodi)");

    mb_deye_live_t l;
    modbus_rtu_get_deye_live(&l);
    if (!(l.valid && l.online && l.age_ms < 10000))
        return refuse(err, errlen, "Deye antwortet nicht");

    lock();
    if (s_st.state == SWEEP_RUNNING) { unlock(); return refuse(err, errlen, "läuft schon"); }
    if (deye_ctrl_get_mode() != DEYE_MODE_NORMAL) {
        unlock();
        return refuse(err, errlen, "Erst die laufende Zwangsladung/-entladung beenden");
    }
    uint8_t pct = 0;
    if (!soc_valid(&l, &pct)) {
        unlock();
        return refuse(err, errlen, "kein g\u00fcltiger Ladestand vom Deye");
    }
    float soc = (float)pct;
    bool can_dis = (rq.dirs & SWEEP_DIR_DIS) && soc > rq.soc_min;
    bool can_chg = (rq.dirs & SWEEP_DIR_CHG) && soc < rq.soc_max;
    if (!can_dis && !can_chg) {
        unlock();
        return refuse(err, errlen, "SoC liegt schon an der Grenze der gewählten Richtung");
    }

    memset(&s_st, 0, sizeof(s_st));
    s_st.req = rq;
    /* Both directions: the one with more room first, so the second one
     * finds the battery back in the middle. */
    uint8_t order[2] = { DEYE_MODE_FORCE_DISCHARGE, DEYE_MODE_FORCE_CHARGE };
    if (soc < 50.0f) { order[0] = DEYE_MODE_FORCE_CHARGE; order[1] = DEYE_MODE_FORCE_DISCHARGE; }
    for (int d = 0; d < 2; d++) {
        uint8_t m = order[d];
        if (!(rq.dirs & (m == DEYE_MODE_FORCE_DISCHARGE ? SWEEP_DIR_DIS : SWEEP_DIR_CHG))) continue;
        for (int i = 0; i < rq.npow; i++) {
            eff_sweep_step_t *p = &s_st.step[s_st.nsteps++];
            p->mode     = m;
            p->target_w = rq.pow[i];
        }
    }
    deye_ctrl_status_t cs;
    deye_ctrl_get_status(&cs);
    s_writes0     = cs.writes;
    s_user_power0 = deye_ctrl_get_user_power();
    s_t0_ms       = now_ms();
    s_offline_ms  = 0;
    s_nosoc_ms    = 0;
    s_applied     = false;
    s_stop_req    = false;
    time_t t = time(NULL);
    s_st.start_unix = t > 1700000000 ? (uint32_t)t : 0;
    s_st.state      = SWEEP_RUNNING;
    snprintf(s_st.why, sizeof(s_st.why), "läuft");
    unlock();

    ESP_LOGW(TAG, "sweep started: %u steps, %u s each (%u s settling), SoC %u..%u %%",
             s_st.nsteps, rq.dwell_s, rq.settle_s, rq.soc_min, rq.soc_max);
    if (s_task) xTaskNotifyGive(s_task);
    return ESP_OK;
}

void eff_sweep_stop(void)
{
    s_stop_req = true;
    if (s_task) xTaskNotifyGive(s_task);
}

bool eff_sweep_running(void) { return s_st.state == SWEEP_RUNNING; }

void eff_sweep_get(eff_sweep_status_t *out)
{
    if (!out) return;
    lock();
    *out = s_st;
    unlock();
    if (out->state != SWEEP_RUNNING) { out->left_s = 0; return; }
    /* What is left: the rest of the current step, every pending step, and a
     * pause where the direction still changes. An estimate -- a SoC limit
     * ends a direction early. */
    uint32_t left = 0;
    for (int i = out->cur; i < out->nsteps; i++) {
        const eff_sweep_step_t *p = &out->step[i];
        if (p->state == STEP_SKIPPED || p->state == STEP_DONE) continue;
        left += (i == out->cur && p->state != STEP_PENDING)
                ? (out->step_s < out->req.dwell_s ? out->req.dwell_s - out->step_s : 0)
                : out->req.dwell_s;
        if (i > out->cur && out->step[i - 1].mode != p->mode) left += SWEEP_PAUSE_S;
    }
    out->left_s = left;
}

static void sweep_task(void *arg)
{
    (void)arg;
    static EXT_RAM_BSS_ATTR mb_deye_live_t l;             /* off the task stack */
    for (;;) {
        ulTaskNotifyTake(pdTRUE, eff_sweep_running() || s_stop_req
                                 ? pdMS_TO_TICKS(1000) : portMAX_DELAY);
        modbus_rtu_get_deye_live(&l);
        float g = 0.0f;
        bool  gok = modbus_tcp_grid_w_fresh(&g, MB_GRID_MAX_AGE_MS);
        lock();
        sweep_tick(now_ms(), &l, gok, g);
        unlock();
    }
}

void eff_sweep_init(void)
{
    if (s_task) return;
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    xTaskCreatePinnedToCore(sweep_task, "eff_sweep", 3072, NULL, 3, &s_task, 0);
}
