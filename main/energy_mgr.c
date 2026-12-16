#include "energy_mgr.h"
#include "em_cfg.h"
#include "price_feed.h"
#include "pv_forecast.h"
#include "load_profile.h"
#include "fronius_storage.h"
#include "deye_ctrl.h"
#include "eff_sweep.h"
#include "modbus_rtu.h"
#include "bat_lock.h"
#include "deye_force.h"
#include "em_hist.h"
#include "modbus_tcp.h"
#include "bat_cost.h"
#include "em_loss.h"
#include "em_byd_plan.h"
#include "em_byd_grid.h"
#include "em_thr.h"
#include "load_weather.h"
#include "em_savings.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

static const char *TAG = "energy_mgr";

#define TICK_MS          10000      /* feeds and actions                      */
#define HOLD_RENEW_S     120        /* hold expires this long after the last tick */
#define BYD_REVERT_S     1800       /* Fronius falls back on its own after this */
#define CLOCK_OK         1700000000LL

/* Big state lives here, not on the task stack. The plan is computed into
 * s_work and swapped into s_plan under the lock, so readers never see half a
 * plan. */
static EXT_RAM_BSS_ATTR em_plan_in_t   s_in;
static EXT_RAM_BSS_ATTR em_plan_t      s_work, s_plan;
static EXT_RAM_BSS_ATTR em_plan_work_t s_pw;      /* the planner's scratch */
static em_status_t       s_st;
static SemaphoreHandle_t s_lock;
static TaskHandle_t      s_task;
static volatile uint8_t  s_req;            /* REQ_* bits from the web/MQTT */
#define REQ_PRICES   0x01
#define REQ_FORECAST 0x02
#define REQ_PLAN     0x04

/* What we put into the Deye ourselves, so an outside change can be told
 * apart (the same idea as eff_sweep). */
static bool     s_own_charge;              /* our forced charge is in force   */
static int      s_own_power;
static int      s_own_w, s_own_soc;        /* what our charge asked for (status) */
static int64_t  s_block_end;               /* end of the block we serve       */
static bool     s_own_hold, s_own_byd;
static int64_t  s_paused_until;            /* user took over until then       */

static int64_t  s_last_plan_slot = -1;
static volatile int64_t s_fronius_wanted;  /* the web page shows the Fronius card */
static int64_t  s_price_seen, s_pv_seen;   /* fetched stamps the plan used    */
static int64_t  s_fc_seen;                 /* ... and of the price forecast   */
static EXT_RAM_BSS_ATTR uint8_t s_byd_block[EM_MAX_SLOTS]; /* BYD plan: keep it from discharging */
static int64_t  s_byd_t0;                  /* slot 0 of s_byd_block           */
static uint16_t s_byd_n;
static float    s_byd_thr = NAN;
static bool     s_loss_measured;
static uint32_t s_plan_steps;              /* work of the last plan            */
static bool     s_plan_cut;                /* ... it ran out of budget          */

/* The BYD's grid charge (em_byd_grid.h): slots on the plan's grid, whether a
 * charge is wanted at all (hysteresis), and the forced charge we started --
 * told apart from the operator's by its end time. */
static EXT_RAM_BSS_ATTR uint8_t s_byd_chg[EM_MAX_SLOTS];
static bool     s_byd_chg_want;            /* below target - 5 %, until the target */
static int64_t  s_byd_chg_until;           /* our forced charge's end, 0 = none */
static float    s_byd_chg_need = NAN;      /* kWh AC to the target, NAN unknown */

/* "Charge below X ct" (em_thr.h), per battery. The Deye's charge is told
 * apart from anyone else's by the user power deye_ctrl reports, the BYD's
 * by the end time of the Fronius forced charge -- as for the plan's own. */
static bool     s_thr_deye;                /* our threshold charge runs in the Deye */
static int      s_thr_deye_pw;
static int64_t  s_thr_deye_at;             /* last (re)apply                   */
static int      s_thr_deye_w, s_thr_deye_soc;  /* the settings it was applied with */
static int64_t  s_thr_deye_off_until;      /* someone took over: hands off until then */
static int64_t  s_thr_byd_until, s_thr_byd_at;
static bool     s_thr_full[2];             /* hysteresis (em_thr_want)          */
static bool     s_thr_blk;                 /* we block the BYD's discharge for it */
#define THR_RENEW_S  1800                  /* renew the charge this often       */
#define THR_LIMIT_S  3600                  /* ... which ends on its own after this */
#define BYD_PMAX_KW  2.0f                  /* its discharge limit (OutWRte, set in the Fronius) */

static void lock(void)   { xSemaphoreTake(s_lock, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGive(s_lock); }

/* "14,2" -- the page and MQTT are German. */
static void ct_str(char *b, size_t n, float v)
{
    snprintf(b, n, "%.1f", v);
    for (char *p = b; *p; p++) if (*p == '.') *p = ',';
}

static void hhmm(char *b, size_t n, int64_t t)
{
    time_t tt = (time_t)t;
    struct tm tm;
    localtime_r(&tt, &tm);
    snprintf(b, n, "%02d:%02d", tm.tm_hour, tm.tm_min);
}

/* ------------------------------ planning ------------------------------- */

/* Gather the inputs for a plan starting at the current quarter hour. The
 * horizon is as long as the prices reach; the planner stops at the first NAN
 * of price, PV or load on its own. */
static bool build_inputs(int64_t now, const em_cfg_t *c, char *err, size_t errlen)
{
    static EXT_RAM_BSS_ATTR price_set_t ps;
    static EXT_RAM_BSS_ATTR pv_fc_t     pv;
    static EXT_RAM_BSS_ATTR em_series_t load;
    price_feed_get(&ps);
    pv_forecast_get(&pv);

    memset(&s_in, 0, sizeof(s_in));
    s_in.t0 = em_slot_floor(now);
    if (ps.total.n == 0 || isnan(em_series_at(&ps.total, s_in.t0))) {
        snprintf(err, errlen, "keine Strompreise%s%.60s", ps.err[0] ? ": " : "", ps.err);
        return false;
    }
    load_profile_forecast(s_in.t0, EM_MAX_SLOTS, &load);
    /* The weather: a cold day draws more where a heat pump runs
     * (load_weather.h; factor 1 when there is no clear relation). */
    {
        int32_t dk = 0; float f = 1.0f;
        for (int i = 0; i < load.n; i++) {
            int64_t t = load.t0 + (int64_t)i * EM_SLOT_S;
            int32_t k = load_weather_day_key(t);
            if (k != dk) { dk = k; f = load_weather_factor(k); }
            if (!isnan(load.v[i])) load.v[i] *= f;
        }
    }

    /* The load profile learns for two weeks. Until a slot is known, use the
     * mean of what is known, or 0.6 kW for a house that has not been watched
     * at all -- a plan with a rough load beats no plan. */
    float sum = 0; int cnt = 0;
    for (int i = 0; i < load.n; i++) if (!isnan(load.v[i])) { sum += load.v[i]; cnt++; }
    float load_fb = cnt ? sum / cnt : 0.6f;

    mb_deye_live_t l;
    modbus_rtu_get_deye_live(&l);
    if (!(l.valid && l.online)) { snprintf(err, errlen, "Deye antwortet nicht"); return false; }

    uint16_t n = 0;
    for (; n < EM_MAX_SLOTS; n++) {
        int64_t t = s_in.t0 + (int64_t)n * EM_SLOT_S;
        float p = em_series_at(&ps.total, t);
        if (isnan(p)) break;
        float v = em_series_at(&pv.total_kw, t);
        float ld = em_series_at(&load, t);
        s_in.price_ct[n] = p;
        s_in.pv_kw[n]    = isnan(v) ? 0.0f : v;      /* no forecast: plan without PV */
        s_in.load_kw[n]  = isnan(ld) ? load_fb : ld;
    }
    s_in.n             = n;
    /* After the last price: the rest of the PV forecast (up to tomorrow
     * 24:00) with the load profile, so the planner values energy left at the
     * end by what it saves -- not flat. No forecast there: n_ext stays 0. */
    uint16_t m = n;
    for (; m < EM_MAX_SLOTS; m++) {
        int64_t t = s_in.t0 + (int64_t)m * EM_SLOT_S;
        float v = em_series_at(&pv.total_kw, t);
        if (isnan(v)) break;
        float ld = em_series_at(&load, t);
        s_in.price_ct[m] = NAN;
        s_in.pv_kw[m]    = v;
        s_in.load_kw[m]  = isnan(ld) ? load_fb : ld;
    }
    /* Past the forecast as well, to the end of the table: the same quarter
     * hour one day earlier ("tomorrow like today"). Once the prices reach as
     * far as the forecast, nothing followed the horizon and the energy left
     * at the end was worth the flat median -- on a flat price day that made
     * holding a full battery through the night look right (operator,
     * 2026-10-25). A guess, but a day with PV in it: energy carried over is
     * worth what it saves until the sun comes, not a whole battery. */
    for (; m < EM_MAX_SLOTS; m++) {
        int64_t t = s_in.t0 + (int64_t)m * EM_SLOT_S;
        float v = em_series_at(&pv.total_kw, t - 86400);
        if (isnan(v) && m >= 96) v = s_in.pv_kw[m - 96];
        if (isnan(v)) break;
        float ld = em_series_at(&load, t);
        s_in.price_ct[m] = NAN;
        s_in.pv_kw[m]    = v;
        s_in.load_kw[m]  = isnan(ld) ? load_fb : ld;
    }
    s_in.n_ext         = (uint16_t)(m - n);
    s_in.soc_pct       = l.bat_soc;
    s_in.cap_kwh       = c->deye_kwh;
    s_in.soc_min_pct   = c->soc_min_pct;
    s_in.soc_max_pct   = c->soc_max_pct;
    s_in.charge_kw     = c->charge_kw;
    s_in.dis_kw_max    = 10.0f;
    s_in.min_spread_ct = c->min_spread_ct;
    s_in.cycle_cost_ct = em_cfg_deye_wear_ct(c);   /* from its price and cycles, else by hand */
    /* What exported PV earns -- without it, PV that a grid charge pushes out
     * was worth nothing to the planner and a charge before a sunny morning
     * looked cheaper than it is. § 51: nothing at negative prices. */
    s_in.feedin_ct     = c->feedin_ct;
    s_in.feedin_neg0   = c->feedin_neg0;
    /* Where the real prices end and the forecast begins (price_feed.h), on
     * the plan's grid. Everything a forecast: only slot 0 counts as real. */
    {
        int64_t k = (int64_t)ps.known - (s_in.t0 - ps.total.t0) / EM_SLOT_S;
        s_in.fc_from      = k >= n ? 0 : (uint16_t)(k < 1 ? 1 : k);
        s_in.fc_margin_ct = c->fc_margin_ct;
        s_in.max_chg_ct   = c->max_chg_ct;
    }
    s_in.pv_confidence = 0.8f;
    /* The Deye's own losses, fitted to its efficiency curve exactly like the
     * chart on /deye; until the curve has enough bins, the planner's defaults. */
    {
        static EXT_RAM_BSS_ATTR mb_eff_curve_t ec;
        modbus_rtu_get_eff_curve(&ec);
        _Static_assert(sizeof(em_loss_bin_t) == sizeof(mb_eff_bin_t), "bin layout");
        float ld[3], lc[3];
        bool okd = em_loss_fit((const em_loss_bin_t *)ec.dis, MB_EFF_BINS, true, ld);
        bool okc = em_loss_fit((const em_loss_bin_t *)ec.chg, MB_EFF_BINS, false, lc);
        if (okd && okc) {
            memcpy(s_in.loss_dis, ld, sizeof(ld));
            memcpy(s_in.loss_chg, lc, sizeof(lc));
        }
        s_loss_measured = okd && okc;
        /* The draw of the running inverter that converts nothing (also
         * what a HOLD costs the battery): the idle bin, from one hour of
         * rounds on; until then the planner's default. */
        if (ec.idle.s >= 3600 && ec.idle.in_wh > ec.idle.out_wh)
            s_in.idle_kw = (ec.idle.in_wh - ec.idle.out_wh) * 3.6f / (float)ec.idle.s;
    }
    if (c->deye_kwh <= 0.0f) { snprintf(err, errlen, "Speichergröße des Deye fehlt (Einstellungen)"); return false; }
    if (n < 4) { snprintf(err, errlen, "zu wenige Preise für einen Plan"); return false; }
    s_price_seen = ps.fetched;
    s_fc_seen    = ps.fc_fetched;
    s_pv_seen    = pv.fetched;
    return true;
}

/* A plan over six days takes seconds on this task (core 0, priority 3):
 * let the idle task and everything below run now and then, or the task
 * watchdog bites. */
static void plan_yield(void) { vTaskDelay(1); }

/* The BYD's grid charge for this plan (em_byd_grid.h), into blk[] on the
 * plan's grid. Needs the switch, the permission to control the BYD, a known
 * SoC and a capacity. */
static void byd_grid_plan(const em_cfg_t *c, uint8_t *blk, float *need_out)
{
    memset(blk, 0, EM_MAX_SLOTS);
    *need_out = NAN;
    if (!c->byd_grid || !c->byd_ctrl || c->byd_kwh <= 0.0f) { s_byd_chg_want = false; return; }
    float soc = em_byd_soc_now();
    if (isnan(soc)) return;
    float target = c->byd_max_soc ? c->byd_max_soc : 100.0f;
    if (soc >= target - 0.5f)                         s_byd_chg_want = false;
    else if (soc < target - BYD_GRID_HYST_PCT)        s_byd_chg_want = true;
    float eta  = sqrtf((c->byd_eff_pct ? c->byd_eff_pct : EM_DEF_BYD_EFF) / 100.0f);
    float need = (target - soc) / 100.0f * c->byd_kwh / eta;
    *need_out = need > 0.0f ? need : 0.0f;
    if (!s_byd_chg_want) return;
    em_byd_grid_plan(s_in.price_ct, s_in.pv_kw, s_in.load_kw, s_in.n, need,
                     c->byd_grid_w / 1000.0f, c->max_chg_ct, blk);
}

static void plan_now(int64_t now, const em_cfg_t *c)
{
    char err[96] = "";
    if (!build_inputs(now, c, err, sizeof(err))) {
        lock();
        snprintf(s_st.err, sizeof(s_st.err), "%s", err);
        s_plan.n = 0;
        unlock();
        return;
    }
    int64_t t0 = esp_timer_get_time();
    s_pw.max_steps = 0;
    s_pw.yield     = plan_yield;
    em_plan_compute(&s_in, &s_work, &s_pw);
    int ms = (int)((esp_timer_get_time() - t0) / 1000);
    /* The BYD's share: its energy above the reserve for the dearest deficit
     * slots before the next sun (em_byd_plan.h). Only with the switch and
     * the permission to block it. */
    static EXT_RAM_BSS_ATTR uint8_t blk[EM_MAX_SLOTS];
    static EXT_RAM_BSS_ATTR uint8_t gch[EM_MAX_SLOTS];
    float need;
    byd_grid_plan(c, gch, &need);
    float thr = NAN;
    memset(blk, 0, sizeof(blk));
    if (c->byd_plan && c->byd_ctrl && c->byd_kwh > 0) {
        modbus_tcp_status_t ts;
        modbus_tcp_get_status(&ts);
        if (ts.dev_count && ts.connected && ts.byd_soc > 0.0f) {
            float eta = sqrtf((c->byd_eff_pct ? c->byd_eff_pct : EM_DEF_BYD_EFF) / 100.0f);
            float e = (ts.byd_soc - c->byd_reserve_pct) / 100.0f * c->byd_kwh * eta;
            thr = em_byd_plan(s_in.price_ct, s_in.pv_kw, s_in.load_kw, s_in.n, e, BYD_PMAX_KW, blk);
        }
    }
    lock();
    s_plan = s_work;
    s_st.updated = now;
    s_st.err[0] = '\0';
    memcpy(s_byd_block, blk, sizeof(blk));
    memcpy(s_byd_chg, gch, sizeof(gch));
    s_byd_t0 = s_in.t0; s_byd_n = s_in.n; s_byd_thr = thr;
    s_byd_chg_need = need;
    s_plan_steps = s_pw.steps; s_plan_cut = s_pw.budget_hit;
    unlock();
    int bc = 0;
    for (int i = 0; i < s_in.n; i++) bc += gch[i];
    ESP_LOGI(TAG, "plan: %u slots (prices real to %u, +%u forecast only), %u iterations, %.2f M steps%s, %d ms, "
             "%.0f -> %.0f ct, end value %.0f ct, BYD grid %d slots",
             s_work.n, s_in.fc_from ? s_in.fc_from : s_work.n, s_in.n_ext, s_work.iterations,
             s_pw.steps / 1e6, s_pw.budget_hit ? " (budget)" : "", ms, s_work.cost_base_ct, s_work.cost_plan_ct,
             s_work.end_value_ct, bc);
}

/* ------------------------------ acting --------------------------------- */

/* End of the block of identical actions starting at slot i. */
static int block_end(const em_plan_t *p, int i)
{
    int j = i;
    while (j + 1 < p->n && p->s[j + 1].act == p->s[i].act) j++;
    return j;
}

static void release(const char *why)
{
    if (s_own_charge && deye_ctrl_get_mode() == DEYE_MODE_FORCE_CHARGE &&
        deye_ctrl_get_user_power() == s_own_power) {
        deye_ctrl_apply(DEYE_MODE_NORMAL, deye_ctrl_get_user_power());
        ESP_LOGI(TAG, "charge released (%s)", why);
    }
    s_own_charge = false;
    if (s_own_hold) { modbus_rtu_set_hold(0); s_own_hold = false; }
    if (s_own_byd)  { if (!s_thr_blk) fronius_storage_block_discharge(false, 0); s_own_byd = false; }
}

/* Our forced charge of the BYD is in force (or requested): the Fronius
 * module holds a charge whose end is the one we set. */
static bool byd_chg_ours(const fronius_storage_status_t *fs)
{
    return s_byd_chg_until && fs->force == FRONIUS_FORCE_CHARGE && fs->force_until == s_byd_chg_until;
}

static void byd_grid_stop(const char *why)
{
    fronius_storage_status_t fs;
    fronius_storage_get(&fs);
    if (byd_chg_ours(&fs)) {
        fronius_storage_force_stop(why);
        ESP_LOGI(TAG, "BYD grid charge stopped (%s)", why);
    }
    s_byd_chg_until = 0;
}

/* Carry out the BYD's grid charge: a forced charge (fronius_storage_force)
 * at byd_grid_w to the target for the block of planned slots we are in; the
 * Fronius ends it at the SoC or the time on its own. Hands off while the
 * operator runs a forced mode of their own. */
static void byd_grid_act(int64_t now, const em_cfg_t *c)
{
    fronius_storage_status_t fs;
    fronius_storage_get(&fs);
    if (s_byd_chg_until && !byd_chg_ours(&fs)) {
        /* ended (SoC reached, time up) or replaced by the operator's */
        s_byd_chg_until = 0;
    }
    lock();
    int i = (s_byd_n && now >= s_byd_t0) ? (int)((now - s_byd_t0) / EM_SLOT_S) : -1;
    bool on = i >= 0 && i < s_byd_n && s_byd_chg[i];
    int  j  = i;
    if (on) while (j + 1 < s_byd_n && s_byd_chg[j + 1]) j++;
    int64_t bend = on ? s_byd_t0 + (int64_t)(j + 1) * EM_SLOT_S : 0;
    unlock();
    if (!on || !c->byd_grid || !c->byd_ctrl) {
        if (s_byd_chg_until) byd_grid_stop("Ladefenster zu Ende");
        return;
    }
    if (fs.force != FRONIUS_FORCE_OFF && !byd_chg_ours(&fs)) return;   /* the operator's or the threshold's */
    if (s_thr_byd_until) return;                 /* the threshold charges it: it goes first */
    /* (Re)start when none of ours runs or the block got longer. A block
     * that ends early is cut at its end above (the next slot is not ours). */
    float target = c->byd_max_soc ? c->byd_max_soc : 100.0f;
    /* A changed power or target is taken at once, not with the next block. */
    bool changed = s_byd_chg_until && (fs.force_w != c->byd_grid_w || fabsf(fs.force_soc - target) > 0.5f);
    if (s_byd_chg_until && s_byd_chg_until >= bend && !changed) return;
    uint16_t minutes = (uint16_t)((bend - now + 59) / 60);
    if (minutes < 1) minutes = 1;
    if (minutes > FRONIUS_FORCE_MAX_MIN) minutes = FRONIUS_FORCE_MAX_MIN;
    if (fronius_storage_force(FRONIUS_FORCE_CHARGE, c->byd_grid_w, minutes, target, now) == ESP_OK) {
        s_byd_chg_until = now + (int64_t)minutes * 60;
        ESP_LOGI(TAG, "BYD grid charge %u W to %.0f %% for %u min", c->byd_grid_w, target, minutes);
    }
}

/* ------------------------- charge below X ct --------------------------- */

static void thr_deye(int64_t now, const em_cfg_t *c, float price)
{
    mb_deye_live_t l;
    modbus_rtu_get_deye_live(&l);
    float soc  = (l.valid && l.online) ? l.bat_soc : NAN;
    bool  want = em_thr_want(c->thr_on[EM_THR_DEYE], c->thr_ct[EM_THR_DEYE], price, soc,
                             c->thr_soc[EM_THR_DEYE], &s_thr_full[EM_THR_DEYE]);
    deye_force_t df;
    deye_force_get(&df);
    /* Someone else changed the Deye (display, MQTT, the web page's forced
     * mode): theirs wins, until the next quarter hour. */
    if (s_thr_deye && (df.mode != DEYE_FORCE_OFF || deye_ctrl_get_mode() != DEYE_MODE_FORCE_CHARGE ||
                       deye_ctrl_get_user_power() != s_thr_deye_pw)) {
        s_thr_deye = false;
        s_thr_deye_off_until = em_slot_floor(now) + EM_SLOT_S;
        ESP_LOGW(TAG, "price threshold: the Deye was changed by hand -- leaving it until the next quarter hour");
    }
    bool hands_off = df.mode != DEYE_FORCE_OFF || eff_sweep_running() || now < s_thr_deye_off_until;
    /* Price or SoC unknown for a moment (a restart, a missed poll): a
     * running charge goes on -- "unknown" is not "above the threshold". */
    if (s_thr_deye && c->thr_on[EM_THR_DEYE] && (!isfinite(price) || !isfinite(soc))) return;
    if (want && !hands_off) {
        /* Renewed every THR_RENEW_S -- and at once when the operator changed
         * the power or the target while it runs (2026-12-02: changed from
         * 2000 to 5000 W, it went on with 2000 for half an hour). */
        bool changed = s_thr_deye && (s_thr_deye_w != c->thr_w[EM_THR_DEYE] ||
                                      s_thr_deye_soc != c->thr_soc[EM_THR_DEYE]);
        if (!s_thr_deye || changed || now - s_thr_deye_at >= THR_RENEW_S) {
            int w = c->thr_w[EM_THR_DEYE];
            if (deye_ctrl_apply_auto(DEYE_MODE_FORCE_CHARGE, w, c->thr_soc[EM_THR_DEYE], THR_LIMIT_S) == ESP_OK) {
                if (!s_thr_deye || changed)
                    ESP_LOGI(TAG, "price threshold: %.2f ct < %.2f ct -> Deye charges %d W to %u %%%s",
                             price, c->thr_ct[EM_THR_DEYE], w, c->thr_soc[EM_THR_DEYE], changed ? " (changed)" : "");
                s_thr_deye_w   = w;
                s_thr_deye_soc = c->thr_soc[EM_THR_DEYE];
                s_own_charge  = false;            /* a charge of the plan is replaced */
                s_thr_deye    = true;
                s_thr_deye_pw = deye_ctrl_get_user_power();
                s_thr_deye_at = now;
            }
        }
    } else if (s_thr_deye) {
        if (deye_ctrl_get_mode() == DEYE_MODE_FORCE_CHARGE && deye_ctrl_get_user_power() == s_thr_deye_pw)
            deye_ctrl_apply(DEYE_MODE_NORMAL, deye_ctrl_get_user_power());
        ESP_LOGI(TAG, "price threshold: Deye charge ends (%s)",
                 !c->thr_on[EM_THR_DEYE] ? "switched off" : s_thr_full[EM_THR_DEYE] ? "target reached" : "price");
        s_thr_deye = false;
    }
}

static void thr_byd(int64_t now, const em_cfg_t *c, float price)
{
    float soc  = em_byd_soc_now();
    bool  want = c->byd_ctrl &&
                 em_thr_want(c->thr_on[EM_THR_BYD], c->thr_ct[EM_THR_BYD], price, soc,
                             c->thr_soc[EM_THR_BYD], &s_thr_full[EM_THR_BYD]);
    fronius_storage_status_t fs;
    fronius_storage_get(&fs);
    bool ours = s_thr_byd_until && fs.force == FRONIUS_FORCE_CHARGE && fs.force_until == s_thr_byd_until;
    if (s_thr_byd_until && !ours) s_thr_byd_until = 0;          /* ended or replaced */
    /* A forced mode that is neither ours nor the plan's grid charge is the
     * operator's: hands off. The grid charge gives way to the threshold. */
    bool other = fs.force != FRONIUS_FORCE_OFF && !ours && !byd_chg_ours(&fs);
    /* As for the Deye: unknown is not "stop". After a restart the BYD's SoC
     * is unknown for a minute; that ended the charge and let the plan's grid
     * charge (2 kW) step in for a tick (2026-12-02). */
    if (ours && c->byd_ctrl && c->thr_on[EM_THR_BYD] && (!isfinite(price) || !isfinite(soc))) return;
    if (want && !other) {
        /* as for the Deye: a changed power or target is taken at once */
        bool changed = ours && (fs.force_w != c->thr_w[EM_THR_BYD] ||
                                fabsf(fs.force_soc - c->thr_soc[EM_THR_BYD]) > 0.5f);
        if (!ours || changed || now - s_thr_byd_at >= THR_RENEW_S) {
            uint16_t w = c->thr_w[EM_THR_BYD];
            if (fronius_storage_force(FRONIUS_FORCE_CHARGE, w, THR_LIMIT_S / 60, c->thr_soc[EM_THR_BYD], now) == ESP_OK) {
                if (!ours || changed)
                    ESP_LOGI(TAG, "price threshold: %.2f ct < %.2f ct -> BYD charges %u W to %u %%%s",
                             price, c->thr_ct[EM_THR_BYD], w, c->thr_soc[EM_THR_BYD], changed ? " (changed)" : "");
                s_thr_byd_until = now + THR_LIMIT_S;
                s_thr_byd_at    = now;
                s_byd_chg_until = 0;                             /* replaced */
            }
        }
    } else if (ours) {
        fronius_storage_force_stop(s_thr_full[EM_THR_BYD] ? "Ziel der Preisschwelle erreicht"
                                                          : "Preis wieder über der Schwelle");
        s_thr_byd_until = 0;
    }
}

/* Both thresholds, every tick and in every mode -- before the plan acts. */
static void thr_tick(int64_t now, const em_cfg_t *c)
{
    static EXT_RAM_BSS_ATTR price_set_t ps;
    price_feed_get(&ps);
    float price = em_series_at(&ps.total, now);
    thr_deye(now, c, price);
    thr_byd(now, c, price);
    /* While the Deye charges for the threshold, the BYD must not feed it
     * (energy from one battery into the other, at a loss) -- if allowed. */
    bool blk = s_thr_deye && c->byd_ctrl;
    if (blk) {
        fronius_storage_block_discharge(true, BYD_REVERT_S);
        s_thr_blk = true;
    } else if (s_thr_blk) {
        if (!s_own_byd) fronius_storage_block_discharge(false, 0);
        s_thr_blk = false;
    }
}

static void act(int64_t now, const em_cfg_t *c)
{
    lock();
    int i = (s_plan.n && now >= s_plan.t0) ? (int)((now - s_plan.t0) / EM_SLOT_S) : -1;
    if (i >= s_plan.n) i = -1;
    em_slot_plan_t sp = i >= 0 ? s_plan.s[i] : (em_slot_plan_t){ .act = EM_ACT_NORMAL, .for_slot = -1 };
    int be = i >= 0 ? block_end(&s_plan, i) : -1;
    int64_t bend = be >= 0 ? s_plan.t0 + (int64_t)(be + 1) * EM_SLOT_S : now;
    float target = sp.soc_end;
    if (i >= 0) for (int k = i; k <= be; k++) if (s_plan.s[k].soc_end > target) target = s_plan.s[k].soc_end;
    unlock();

    bool auto_on = c->mode == EM_MODE_AUTO && !eff_sweep_running();

    /* The user took over: our charge is no longer what deye_ctrl holds --
     * or a forced mode from the web page runs (same power as ours or not). */
    deye_force_t df;
    deye_force_get(&df);
    if (s_own_charge && (df.mode || deye_ctrl_get_mode() != DEYE_MODE_FORCE_CHARGE ||
                         deye_ctrl_get_user_power() != s_own_power)) {
        s_own_charge   = false;
        s_paused_until = s_block_end > now ? s_block_end : now + 3600;
        ESP_LOGW(TAG, "manual change -- automation paused until the block ends");
    }
    bool paused = now < s_paused_until;
    /* The BYD's grid charge is its own: the operator taking over the Deye
     * does not pause it. */
    if (auto_on && i >= 0)   byd_grid_act(now, c);
    else if (s_byd_chg_until) byd_grid_stop(!auto_on ? "Automatik aus" : "kein Plan");
    /* The operator's price threshold charges the Deye (thr_tick): the plan
     * keeps its hands off the Deye. */
    if (s_thr_deye) {
        s_own_charge = false;
        if (s_own_hold) { modbus_rtu_set_hold(0); s_own_hold = false; }
        lock(); s_st.acting = false; s_st.paused = false; unlock();
        return;
    }
    if (!auto_on || paused || i < 0) {
        release(!auto_on ? "not in AUTO" : (paused ? "paused" : "no plan"));
        lock(); s_st.acting = false; s_st.paused = paused; unlock();
        return;
    }
    /* A manual forced mode in force (not ours) also means: hands off. */
    if (!s_own_charge && deye_ctrl_get_mode() != DEYE_MODE_NORMAL) {
        release("manual forced mode");
        lock(); s_st.acting = false; s_st.paused = true; unlock();
        return;
    }

    switch (sp.act) {
    case EM_ACT_CHARGE: {
        if (s_own_hold) { modbus_rtu_set_hold(0); s_own_hold = false; }
        int w = (int)(sp.charge_kw * 1000.0f + 0.5f);
        int soc = (int)(target + 0.5f);
        if (soc > c->soc_max_pct) soc = c->soc_max_pct;
        if (!s_own_charge || s_block_end != bend) {
            uint32_t lim = (uint32_t)(bend - now + 600);
            deye_ctrl_apply_auto(DEYE_MODE_FORCE_CHARGE, w, soc, lim);
            s_own_charge = true;
            s_own_power  = deye_ctrl_get_user_power();
            s_own_w      = w;
            s_own_soc    = soc;
            s_block_end  = bend;
            ESP_LOGI(TAG, "charge %d W to %d %% until block end", w, soc);
        }
        break;
    }
    case EM_ACT_HOLD:
        if (s_own_charge) release("hold follows");
        modbus_rtu_set_hold(HOLD_RENEW_S);
        s_own_hold  = true;
        s_block_end = bend;
        break;
    default:
        release("normal");
        break;
    }

    bool byd_keep = false;
    lock();
    int bi = (s_byd_n && now >= s_byd_t0) ? (int)((now - s_byd_t0) / EM_SLOT_S) : -1;
    if (bi >= 0 && bi < s_byd_n) byd_keep = s_byd_block[bi];
    unlock();
    bool want_byd = c->byd_ctrl && (sp.act != EM_ACT_NORMAL || (c->byd_plan && byd_keep));
    if (want_byd) { fronius_storage_block_discharge(true, BYD_REVERT_S); s_own_byd = true; }
    else if (s_own_byd) { if (!s_thr_blk) fronius_storage_block_discharge(false, 0); s_own_byd = false; }

    lock(); s_st.acting = true; s_st.paused = false; unlock();
}

/* ------------------- signals for flexible loads ------------------------ */

/* Cheapest window of w slots among the known prices from `now` on (at most
 * 36 h ahead), and whether `now` is in the cheapest quarter of the next 24 h. */
static void price_signals(const price_set_t *ps, int64_t now, int w, bool *cheap,
                          int64_t *from, int64_t *to, float *avg)
{
    *cheap = false; *from = *to = 0; *avg = NAN;
    int i0 = em_series_index(&ps->total, now);
    if (i0 < 0) return;
    float p_now = ps->total.v[i0];
    /* the cheapest quarter of the next 24 h */
    static float v[96];
    int n = 0;
    for (int i = i0; i < ps->total.n && n < 96; i++) if (isfinite(ps->total.v[i])) v[n++] = ps->total.v[i];
    if (n >= 8 && isfinite(p_now)) {
        int below = 0;
        for (int k = 0; k < n; k++) if (v[k] < p_now) below++;
        *cheap = below < n / 4;
    }
    /* the window */
    int last = ps->total.n;
    if (last > i0 + 144) last = i0 + 144;
    float best = INFINITY;
    for (int a = i0; a + w <= last; a++) {
        float sum = 0; bool ok = true;
        for (int k = a; k < a + w; k++) { if (!isfinite(ps->total.v[k])) { ok = false; break; } sum += ps->total.v[k]; }
        if (!ok) break;
        if (sum < best) { best = sum; *from = ps->total.t0 + (int64_t)a * EM_SLOT_S; }
    }
    if (isfinite(best)) { *to = *from + (int64_t)w * EM_SLOT_S; *avg = best / w; }
}

/* PV surplus with hysteresis: on after 5 min at >= 1.5 kW, off after 10 min
 * below 0.2 kW -- a load that switches on eats the surplus, and without the
 * delay it would switch itself off again at once. */
#define SURPLUS_ON_KW   1.5f
#define SURPLUS_OFF_KW  0.2f
static bool surplus_track(int64_t now, float kw)
{
    static bool on;
    static int64_t since;
    bool want = on ? !(kw < SURPLUS_OFF_KW) : kw >= SURPLUS_ON_KW;
    if (!isfinite(kw)) { since = 0; return on; }
    if (want == on) { since = 0; return on; }
    if (!since) since = now;
    if (now - since >= (on ? 600 : 300)) { on = want; since = 0; }
    return on;
}

/* What is wrong and worth a push message. Each entry only after it has
 * lasted a while, so a restart or a short WiFi gap does not ring. */
static void problems(int64_t now, const em_cfg_t *c, const price_set_t *ps, const pv_fc_t *pv,
                     const mb_deye_live_t *l, char *out, size_t n)
{
    static int64_t deye_bad, grid_bad, boot;
    if (!boot) boot = now;
    out[0] = '\0';
#define ADD(...) do { size_t o_ = strlen(out); snprintf(out + o_, n - o_, "%s", o_ ? "; " : ""); \
                      o_ = strlen(out); snprintf(out + o_, n - o_, __VA_ARGS__); } while (0)
    if (now - boot < 600) return;                 /* settle after a restart */
    if (isnan(em_series_at(&ps->total, now))) ADD("keine Strompreise");
    if (c->mode != EM_MODE_OFF && (!s_plan.n || now - s_st.updated > 1800)) ADD("kein aktueller Plan");
    bool deye_ok = l->valid && l->online;
    if (deye_ok) deye_bad = 0; else if (!deye_bad) deye_bad = now;
    if (deye_bad && now - deye_bad > 300) ADD("Deye antwortet nicht");
    float g;
    if (modbus_tcp_grid_w_fresh(&g, 15000)) grid_bad = 0; else if (!grid_bad) grid_bad = now;
    if (grid_bad && now - grid_bad > 300) ADD("Netzzähler liefert keine Werte");
    if (c->nplanes && (!pv->fetched || now - pv->fetched > 12 * 3600)) ADD("PV-Prognose veraltet");
#undef ADD
}

/* --------------------------- status in words --------------------------- */

static void describe(int64_t now)
{
    static EXT_RAM_BSS_ATTR price_set_t ps;
    static EXT_RAM_BSS_ATTR grid_mix_t  mx;
    static EXT_RAM_BSS_ATTR pv_fc_t     pv;
    price_feed_get(&ps);
    price_feed_get_mix(&mx);
    pv_forecast_get(&pv);
    mb_deye_live_t l;
    modbus_rtu_get_deye_live(&l);
    float pv_today = 0, pv_tom = 0;
    for (int k = 0; k < pv.n; k++) { pv_today += pv.p[k].kwh_today; pv_tom += pv.p[k].kwh_tomorrow; }

    static em_cfg_t c;
    em_cfg_get(&c);
    bool cheap; int64_t wf, wt; float wavg;
    price_signals(&ps, now, (c.win_hours ? c.win_hours : EM_DEF_WIN_HOURS) * 4, &cheap, &wf, &wt, &wavg);
    modbus_tcp_status_t ts;
    modbus_tcp_get_status(&ts);
    float sur = (ts.dev_count && ts.connected) ? (ts.pv_w - ts.house_w) / 1000.0f : NAN;
    bool sur_on = surplus_track(now, sur);
    char prob[160];
    problems(now, &c, &ps, &pv, &l, prob, sizeof(prob));
    bat_cost_status_t bc;
    bat_cost_get(&bc);

    lock();
    em_status_t *st = &s_st;
    st->cheap_now  = cheap;
    st->win_from   = wf; st->win_to = wt; st->win_ct = wavg;
    st->surplus_kw = sur; st->surplus_on = sur_on;
    st->problem    = prob[0] != '\0';
    snprintf(st->problems, sizeof(st->problems), "%s", prob);
    st->loss_measured = s_loss_measured;
    {
        int bi = (s_byd_n && now >= s_byd_t0) ? (int)((now - s_byd_t0) / EM_SLOT_S) : -1;
        st->byd_grid_on  = c.byd_grid && c.byd_ctrl;
        st->byd_chg_now  = st->byd_grid_on && bi >= 0 && bi < s_byd_n && s_byd_chg[bi];
        st->byd_chg_ours = s_byd_chg_until != 0;
        st->byd_chg_need = st->byd_grid_on ? s_byd_chg_need : NAN;
        st->byd_chg_from = st->byd_chg_to = 0;
        if (st->byd_grid_on)
            for (int k = bi < 0 ? 0 : bi; k < s_byd_n; k++)
                if (s_byd_chg[k]) {
                    int e = k;
                    while (e + 1 < s_byd_n && s_byd_chg[e + 1]) e++;
                    st->byd_chg_from = s_byd_t0 + (int64_t)k * EM_SLOT_S;
                    st->byd_chg_to   = s_byd_t0 + (int64_t)(e + 1) * EM_SLOT_S;
                    break;
                }
        /* What charges each battery right now, and on whose behalf -- the
         * cards show it alike for both (the Deye's charge of the plan or the
         * threshold bypasses its forced-mode panel; the BYD's goes through
         * the Fronius forced mode in every case). */
        st->deye_run_by = s_thr_deye ? EM_RUN_THR : s_own_charge ? EM_RUN_PLAN : EM_RUN_NONE;
        st->deye_run_w     = s_thr_deye ? s_thr_deye_w : s_own_w;
        st->deye_run_soc   = s_thr_deye ? s_thr_deye_soc : s_own_soc;
        st->deye_run_until = s_thr_deye ? s_thr_deye_at + THR_LIMIT_S : s_block_end;
        st->byd_run_by  = s_thr_byd_until ? EM_RUN_THR : s_byd_chg_until ? EM_RUN_PLAN : EM_RUN_NONE;
        st->thr_active[EM_THR_DEYE] = s_thr_deye;
        st->thr_active[EM_THR_BYD]  = s_thr_byd_until != 0;
        st->thr_full[EM_THR_DEYE]   = c.thr_on[EM_THR_DEYE] && s_thr_full[EM_THR_DEYE];
        st->thr_full[EM_THR_BYD]    = c.thr_on[EM_THR_BYD] && s_thr_full[EM_THR_BYD];
        st->plan_steps = s_plan_steps;
        st->plan_cut   = s_plan_cut;
        st->plan_end   = s_plan.n ? s_plan.t0 + (int64_t)s_plan.n * EM_SLOT_S : 0;
        st->fc_from    = s_plan.n && s_in.fc_from ? s_plan.t0 + (int64_t)s_in.fc_from * EM_SLOT_S : 0;
    }
    st->load_factor   = load_weather_factor(load_weather_day_key(now));
    {
        int bi = (s_byd_n && now >= s_byd_t0) ? (int)((now - s_byd_t0) / EM_SLOT_S) : -1;
        st->byd_plan_on  = c.byd_plan && c.byd_ctrl;
        st->byd_hold_now = st->byd_plan_on && bi >= 0 && bi < s_byd_n && s_byd_block[bi];
        st->byd_thr_ct   = st->byd_plan_on ? s_byd_thr : NAN;
    }
    st->price_now_ct  = em_series_at(&ps.total, now);
    st->ren_now_pct   = em_series_at(&mx.ren, now);
    st->solar_now_pct = em_series_at(&mx.solar, now);
    float won = em_series_at(&mx.wind_on, now), woff = em_series_at(&mx.wind_off, now);
    st->wind_now_pct  = (isnan(won) && isnan(woff)) ? NAN : (isnan(won) ? 0 : won) + (isnan(woff) ? 0 : woff);
    st->pv_today_kwh = pv.n ? pv_today : NAN;
    st->pv_tomorrow_kwh = pv.n ? pv_tom : NAN;
    st->deye_soc = (l.valid && l.online) ? l.bat_soc : NAN;

    const em_plan_t *p = &s_plan;
    int i = (p->n && now >= p->t0) ? (int)((now - p->t0) / EM_SLOT_S) : -1;
    if (i >= p->n) i = -1;
    st->act_now   = i >= 0 ? p->s[i].act : EM_ACT_NORMAL;
    st->saving_ct = p->n ? p->cost_base_ct - p->cost_plan_ct : 0.0f;
    st->next_charge_from = st->next_charge_to = 0;
    for (int k = i < 0 ? 0 : i; k < p->n; k++)
        if (p->s[k].act == EM_ACT_CHARGE) {
            int e = block_end(p, k);
            st->next_charge_from = p->t0 + (int64_t)k * EM_SLOT_S;
            st->next_charge_to   = p->t0 + (int64_t)(e + 1) * EM_SLOT_S;
            break;
        }

    char a[16], b[16], t[8];
    if (st->err[0] && !p->n) {
        snprintf(st->why, sizeof(st->why), "kein Plan: %.100s", st->err);
    } else if (i < 0) {
        snprintf(st->why, sizeof(st->why), "kein Plan für jetzt");
    } else {
        const em_slot_plan_t *s = &p->s[i];
        int f = s->for_slot;
        ct_str(a, sizeof(a), p->n ? s_in.price_ct[i] : NAN);
        if (s->act != EM_ACT_NORMAL && f == EM_FOR_END) {
            /* energy for after the known prices (tomorrow is not out yet) */
            snprintf(st->why, sizeof(st->why), "%s: jetzt %s ct, Vorrat für nach dem Planungshorizont",
                     s->act == EM_ACT_HOLD ? "Halten" : "Laden", a);
        } else if (s->act == EM_ACT_NORMAL || f < 0 || f >= p->n) {
            snprintf(st->why, sizeof(st->why), s->act == EM_ACT_NORMAL ? "Normalbetrieb"
                     : (s->act == EM_ACT_HOLD ? "Halten" : "Laden"));
        } else {
            ct_str(b, sizeof(b), s_in.price_ct[f]);
            hhmm(t, sizeof(t), p->t0 + (int64_t)f * EM_SLOT_S);
            if (s->act == EM_ACT_CHARGE) {
                char kw[16]; ct_str(kw, sizeof(kw), s->charge_kw);
                snprintf(st->why, sizeof(st->why), "Laden mit %s kW: jetzt %s ct, gebraucht um %s (%s ct)", kw, a, t, b);
            } else {
                snprintf(st->why, sizeof(st->why), "Halten: jetzt %s ct, Energie für %s (%s ct)", a, t, b);
            }
        }
        /* What the energy in the Deye cost (bat_cost.h) -- context for the
         * decision, not a rule: what it cost is paid, only what it can still
         * save counts, and that is what the plan weighs. */
        if (bc.deye.valid) {
            char bcs[16]; ct_str(bcs, sizeof(bcs), bc.deye.out_ct);
            size_t o = strlen(st->why);
            snprintf(st->why + o, sizeof(st->why) - o, " · Akku %s ct", bcs);
        }
        if (st->byd_chg_now)
            strncat(st->why, st->mode == EM_MODE_AUTO ? " · BYD lädt aus dem Netz" : " · BYD würde laden",
                    sizeof(st->why) - strlen(st->why) - 1);
        if (s_st.paused) strncat(st->why, " – pausiert (Handbedienung)", sizeof(st->why) - strlen(st->why) - 1);
        else if (st->mode == EM_MODE_SHADOW && s->act != EM_ACT_NORMAL)
            strncat(st->why, " – nur geplant", sizeof(st->why) - strlen(st->why) - 1);
    }
    /* The operator's threshold beats whatever the plan says -- also with
     * the manager off or without a plan. */
    if (s_thr_deye || s_thr_byd_until) {
        char pn[16];
        ct_str(pn, sizeof(pn), st->price_now_ct);
        const char *who = s_thr_deye && s_thr_byd_until ? "Deye und BYD laden" : s_thr_deye ? "Deye lädt" : "BYD lädt";
        if (s_thr_deye || i < 0 || (st->err[0] && !p->n))
            snprintf(st->why, sizeof(st->why), "%s unter der Preisschwelle: jetzt %s ct", who, pn);
        else
            strncat(st->why, " · BYD lädt unter der Preisschwelle", sizeof(st->why) - strlen(st->why) - 1);
    }
    unlock();
}

/* ------------------------------ history -------------------------------- */

/* One sample for the quarter-hour record (em_hist.h). The plan's view is the
 * one describe() left in s_st on the previous tick -- ten seconds late, which
 * a quarter hour does not notice. */
static void hist_tick(int64_t now, const em_cfg_t *c)
{
    eh_sample_t s;
    mb_deye_live_t l;
    modbus_rtu_get_deye_live(&l);
    bool deye = l.valid && l.online;
    s.deye_soc   = deye ? l.bat_soc : NAN;
    s.deye_bat_w = deye ? l.bat_p : NAN;
    modbus_tcp_status_t ts;
    modbus_tcp_get_status(&ts);
    bool tcp = ts.dev_count && ts.connected;
    s.byd_soc = tcp && ts.byd_soc > 0.0f ? ts.byd_soc : NAN;
    s.grid_w  = tcp ? ts.grid_w : NAN;
    s.pv_w    = tcp ? ts.pv_w : NAN;
    s.house_w = tcp ? ts.house_w : NAN;
    lock();
    s.price_ct = s_st.price_now_ct;
    s.act      = (c->mode == EM_MODE_OFF || !s_plan.n) ? EH_ACT_NONE : s_st.act_now;
    s.mode     = c->mode;
    s.acting   = s_st.acting;
    s.paused   = s_st.paused;
    unlock();
    em_hist_tick(now, &s);
}

/* -------------------------------- task --------------------------------- */

static void em_task(void *arg)
{
    (void)arg;
    load_profile_init();
    em_hist_init();
    bat_cost_init();
    bat_lock_init();
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(TICK_MS));
        int64_t now = (int64_t)time(NULL);
        /* The operator's locks first and in every state -- also before the
         * clock is set: a lock "until lifted" must not lapse after a restart. */
        static em_cfg_t lc;
        em_cfg_get(&lc);
        bat_lock_tick(now, lc.byd_ctrl);
        if (now < CLOCK_OK) continue;
        deye_force_tick(now);

        static em_cfg_t c;
        em_cfg_get(&c);
        lock(); s_st.mode = c.mode; float price_now = s_st.price_now_ct; unlock();
        hist_tick(now, &c);
        bat_cost_tick(now, &c, price_now);
        em_savings_tick(now, &c);

        uint8_t req = s_req; s_req = 0;
        if (req & REQ_PRICES)   price_feed_request();
        if (req & REQ_FORECAST) pv_forecast_request();

        /* Feeds run in every mode: the page shows prices and the forecast
         * even with the manager off, and the profile keeps learning. */
        price_feed_tick(now);
        pv_forecast_tick(now);
        load_profile_tick(now);
        load_weather_tick(now, &c);
        thr_tick(now, &c);
        /* The Fronius storage module runs on the poll's connection to the
         * datalogger (modbus_tcp_borrow) and holds up that poll while it
         * reads. So it only talks to the Fronius when there is something to
         * control, a block of ours to keep or restore, or someone looks at
         * the card -- the BYD's SoC for display comes from the regular poll. */
        if (!c.byd_ctrl) fronius_storage_force_stop("BYD-Steuerung ausgeschaltet");
        fronius_storage_set_charge_cap(c.byd_ctrl ? c.byd_max_soc : 0);
        if ((c.byd_ctrl && c.mode == EM_MODE_AUTO) || s_own_byd || s_thr_blk || s_thr_byd_until ||
            now < s_fronius_wanted || fronius_storage_owed())
            fronius_storage_tick(now);

        if (c.mode == EM_MODE_OFF) {
            release("off");
            if (s_byd_chg_until) byd_grid_stop("Energiemanager aus");
            lock(); s_plan.n = 0; s_st.acting = false; snprintf(s_st.err, sizeof(s_st.err), "Energiemanager aus"); unlock();
            describe(now);
            continue;
        }

        /* Replan at every new quarter hour, on request, and when a feed
         * brought new data. */
        static EXT_RAM_BSS_ATTR price_set_t ps;
        static EXT_RAM_BSS_ATTR pv_fc_t     pv;
        price_feed_get(&ps);
        pv_forecast_get(&pv);
        int64_t slot = em_slot_floor(now);
        if (slot != s_last_plan_slot || (req & REQ_PLAN) ||
            ps.fetched != s_price_seen || ps.fc_fetched != s_fc_seen || pv.fetched != s_pv_seen) {
            plan_now(now, &c);
            s_last_plan_slot = slot;
        }
        act(now, &c);
        describe(now);
    }
}

static void em_shutdown(void) { load_profile_save_now(); bat_cost_save_now(); }

/* cJSON builds a node per value: parsing one feed answer is hundreds of
 * small allocations, which the IDF heap places in INTERNAL RAM (everything
 * under SPIRAM_MALLOC_ALWAYSINTERNAL). That is the memory WiFi (esp_hosted)
 * and TLS live on, so cJSON goes to PSRAM -- for the whole firmware, the
 * settings import included; none of it is time-critical. */
static void *cj_malloc(size_t n)
{
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : malloc(n);
}

void em_mgr_start(void)
{
    if (s_task) return;
    cJSON_Hooks hooks = { .malloc_fn = cj_malloc, .free_fn = free };
    cJSON_InitHooks(&hooks);
    s_lock = xSemaphoreCreateMutex();
    memset(&s_st, 0, sizeof(s_st));
    s_st.price_now_ct = s_st.ren_now_pct = s_st.solar_now_pct = s_st.wind_now_pct = NAN;
    s_st.pv_today_kwh = s_st.pv_tomorrow_kwh = s_st.deye_soc = NAN;
    /* IDF keeps at most five shutdown handlers; a sixth fails silently
     * unless the result is looked at. */
    if (esp_register_shutdown_handler(em_shutdown) != ESP_OK)
        ESP_LOGE(TAG, "no room for the shutdown handler: load profile and battery price are not saved on restart");
    /* 8 kB: the HTTPS fetches (mbedTLS) run on this task. */
    xTaskCreatePinnedToCore(em_task, "energy_mgr", 8192, NULL, 3, &s_task, 0);
}

void em_mgr_get_status(em_status_t *out)
{
    if (!out || !s_lock) return;
    lock(); *out = s_st; unlock();
}

void em_mgr_get_plan(em_plan_t *out)
{
    if (!out || !s_lock) return;
    lock(); *out = s_plan; unlock();
}

esp_err_t em_mgr_set_mode(uint8_t mode, char *err, size_t errlen)
{
    em_cfg_t c;
    em_cfg_get(&c);
    c.mode = mode;
    esp_err_t e = em_cfg_set(&c, err, errlen);
    if (e == ESP_OK) {
        ESP_LOGI(TAG, "mode -> %u", mode);
        s_req |= REQ_PLAN;
        if (s_task) xTaskNotifyGive(s_task);
    }
    return e;
}

float em_byd_soc_now(void)
{
    modbus_tcp_status_t ts;
    modbus_tcp_get_status(&ts);
    if (ts.dev_count && ts.connected && ts.byd_soc > 0.0f) return ts.byd_soc;
    fronius_storage_status_t fs;             /* ~250 bytes, called from web and MQTT */
    fronius_storage_get(&fs);
    int64_t age = (int64_t)time(NULL) - fs.read_at;
    return fs.ok && fs.read_at && age >= 0 && age <= 120 ? fs.soc_pct : NAN;
}

uint16_t em_mgr_get_byd_chg(uint8_t *out, int64_t *t0)
{
    if (!out || !s_lock) return 0;
    lock();
    memcpy(out, s_byd_chg, EM_MAX_SLOTS);
    if (t0) *t0 = s_byd_t0;
    uint16_t n = s_byd_n;
    unlock();
    return n;
}

void em_mgr_want_fronius(void)
{
    s_fronius_wanted = (int64_t)time(NULL) + 120;
}

void em_mgr_request(const char *what)
{
    if (!what) return;
    if (!strcmp(what, "prices"))        s_req |= REQ_PRICES | REQ_PLAN;
    else if (!strcmp(what, "forecast")) s_req |= REQ_FORECAST | REQ_PLAN;
    else if (!strcmp(what, "plan"))     s_req |= REQ_PLAN;
    else if (!strcmp(what, "all"))      s_req |= REQ_PRICES | REQ_FORECAST | REQ_PLAN;
    if (s_task) xTaskNotifyGive(s_task);
}
