#include "energy_mgr.h"
#include "nvs_store.h"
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
#include "em_byd_order.h"
#include "modbus_tcp.h"
#include "bat_cost.h"
#include "em_loss.h"
#include "em_byd_plan.h"
#include "em_byd_grid.h"
#include "em_thr.h"
#include "load_weather.h"
#include "em_savings.h"
#include "ctl_log.h"
#include "ctl_who.h"
#include "https_get.h"
#include "keep_ram.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_attr.h"
#ifndef MALLOC_CAP_SPIRAM          /* the host suite brings its own */
#include "esp_heap_caps.h"
#endif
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
static volatile uint32_t s_beat;           /* loops of em_task since start  */
static volatile int64_t  s_round_ms;       /* uptime when the last loop began */
#define REQ_PRICES   0x01
#define REQ_FORECAST 0x02
#define REQ_PLAN     0x04

/* What we put into the Deye ourselves, so an outside change can be told
 * apart (the same idea as eff_sweep). */
static bool     s_own_charge;              /* our forced charge is in force   */
static uint32_t s_own_seq;                 /* deye_ctrl's number of our order  */
static int      s_own_w, s_own_soc;        /* what our charge asked for (status) */
static int64_t  s_block_end;               /* end of the block we serve       */
static bool     s_own_hold, s_own_byd;
static int64_t  s_paused_until;            /* user took over until then       */
/* The operator's "no automatic charging until ..." (em_mgr_pause): the plan
 * and both price thresholds, for both batteries, keep still and end what
 * they run. RAM only -- a restart ends the pause. Locks and limits set by
 * hand are not the automation's and stay as they are. */
static volatile int64_t s_auto_pause_until;

static int64_t  s_last_plan_slot = -1;
static volatile int64_t s_fronius_wanted;  /* the web page shows the Fronius card */
static int64_t  s_pv_seen;                 /* fetched stamp the plan used     */
/* The version of the price series the plan used (price_feed_rev): its
 * CONTENT, not the fetch stamps -- Energy-Charts fills in tomorrow under
 * Tibber's unchanged stamp. */
static uint32_t s_price_rev_seen;
/* The plan's inputs come in two parts, judged apart: what both batteries
 * need (prices, PV, load) and what only the Deye's plan needs (the Deye
 * answering, its capacity). A silent Deye empties the Deye's plan and
 * nothing of the BYD's. */
static bool     s_common_ok;               /* prices etc. of the last plan round */
static bool     s_byd_alone;               /* ... and the Deye's part was missing */
static bool     s_plan_retry;              /* a part is missing: try every tick  */
static bool     s_byd_retry;               /* the BYD's SoC was missing: its part again */
/* The task for the internet fetches could not be created: they are suspended
 * (feed_task_create), never run on the control task. */
static volatile bool s_feeds_off;
/* The feed watchdog's finding ("" = fine). Written by the em task under
 * s_lock (feed_watch), read there and through em_mgr_feeds_trouble(). */
static char s_feed_trouble_txt[96];
static EXT_RAM_BSS_ATTR uint8_t s_byd_block[EM_MAX_SLOTS]; /* BYD plan: keep it from discharging */
static int64_t  s_byd_t0;                  /* slot 0 of s_byd_block           */
static uint16_t s_byd_n;
static float    s_byd_thr = NAN;
static bool     s_loss_measured;
static uint32_t s_plan_ms;                 /* how long the last plan took      */
static uint32_t s_plan_steps;              /* work of the last plan            */
static bool     s_plan_cut;                /* ... it ran out of budget          */

/* The BYD's grid charge (em_byd_grid.h): slots on the plan's grid, whether a
 * charge is wanted at all (hysteresis), and the forced charge we started --
 * told apart from the operator's by its end time. */
static EXT_RAM_BSS_ATTR uint8_t s_byd_chg[EM_MAX_SLOTS];
static bool     s_byd_chg_want;            /* below target - 5 %, until the target */
static int64_t  s_byd_chg_until;           /* our forced charge's end, 0 = none */
/* The Fronius module's number of that order: "ours" is decided by it, not by
 * mode and end time -- two charges of the same length started in the same
 * second (the plan's and a person's) are two orders. */
static uint32_t s_byd_seq, s_thr_byd_seq;
/* 4.4: the one-off reserve with a deadline (em_rsv_plan). Its charge slots
 * and what the plan expects of it; needs AUTO and the BYD control. */
static EXT_RAM_BSS_ATTR uint8_t s_rsv_mask[EM_MAX_SLOTS];
static em_rsv_out_t s_rsv;
static bool         s_rsv_hold;             /* we block the BYD's discharge for it */
/* F18: the reserve's deadline has passed, but deleting it from the settings
 * failed (the store refused the write). It is void for the plan all the
 * same; the deletion is tried again every RSV_DEL_RETRY_MS and reported once
 * when it begins to be owed and once when it is done (rsv_expire). */
static bool         s_rsv_del_pending;
static int64_t      s_rsv_del_try_ms;       /* uptime of the last attempt */
#define RSV_DEL_RETRY_MS 60000
static float    s_byd_chg_need = NAN;      /* kWh AC to the target, NAN unknown */

/* "Charge below X ct" (em_thr.h), per battery. The Deye's charge is told
 * apart from anyone else's by the user power deye_ctrl reports, the BYD's
 * by the end time of the Fronius forced charge -- as for the plan's own. */
static bool     s_thr_deye;                /* our threshold charge runs in the Deye */
static uint32_t s_thr_deye_seq;            /* deye_ctrl's number of our order  */
static int64_t  s_thr_deye_at;             /* last (re)apply                   */
static int      s_thr_deye_w, s_thr_deye_soc;  /* the settings it was applied with */
static int64_t  s_thr_deye_off_until;      /* someone took over: hands off until then */
static int64_t  s_thr_byd_until, s_thr_byd_at;
static bool     s_thr_full[2];             /* hysteresis (em_thr_want)          */
static bool     s_thr_blk;                 /* we block the BYD's discharge for it */
static bool     s_thr_fc;                  /* the price of now is only a forecast (thr_tick) */
static int64_t  s_sls_byd_hold;            /* SLS import guard: no BYD grid charge until then */
static int64_t  s_byd_wrong_hold;          /* the BYD ran against our charge: no new one until then */
static int      s_byd_wrong_n;             /* how often in a row (1: retried once, 2: given up) */
static int64_t  s_byd_wrong_last;          /* when it last ran against it */
#define EM_THR_FC_CT 1.0e6f
#define EM_FC_MAX_AGE_S (12 * 3600)        /* an older price forecast is not planned with */                /* ... and reads as this: above every threshold */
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
 * of price, PV or load on its own.
 * This is the part BOTH batteries plan on: prices, PV forecast, load. */
static bool build_common(int64_t now, const em_cfg_t *c, char *err, size_t errlen)
{
    static EXT_RAM_BSS_ATTR price_set_t ps;
    static EXT_RAM_BSS_ATTR pv_fc_t     pv;
    static EXT_RAM_BSS_ATTR em_series_t load;
    /* The version before the copy: a change in between replans once more. */
    s_price_rev_seen = price_feed_rev();
    price_feed_get(&ps);
    pv_forecast_get(&pv);
    s_pv_seen = pv.fetched;
    /* A forecast older than EM_FC_MAX_AGE_S is no basis for a plan: the plan
     * ends where the real prices end (2026-12-24: a two-day-old forecast
     * planned a whole day). Re-judged every quarter hour (replan). */
    if (ps.known < ps.total.n && (!ps.fc_fetched || now - ps.fc_fetched > EM_FC_MAX_AGE_S)) {
        for (int i = ps.known; i < ps.total.n; i++) ps.total.v[i] = ps.energy.v[i] = NAN;
        ps.total.n = ps.energy.n = ps.known;
    }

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
    /* Where the real prices end and the forecast begins (price_feed.h), on
     * the plan's grid. Everything a forecast: only slot 0 counts as real. */
    {
        int64_t k = (int64_t)ps.known - (s_in.t0 - ps.total.t0) / EM_SLOT_S;
        s_in.fc_from      = k >= n ? 0 : (uint16_t)(k < 1 ? 1 : k);
        s_in.fc_margin_ct = c->fc_margin_ct;
        s_in.max_chg_ct   = c->max_chg_ct;
    }
    if (n < 4) {
        s_in.n = s_in.n_ext = 0;           /* nothing to plan on, for either battery */
        snprintf(err, errlen, "zu wenige Preise für einen Plan");
        return false;
    }
    return true;
}

/* F04: the Deye's state of charge as the plan, the price threshold and the
 * status may use it -- the live value while the Deye answers AND it is a
 * percentage, else NAN. A register that reads 65535 ("not implemented") or
 * 101 is no measurement: the poll counts as successful with it, and the
 * planner used to clamp it to a full battery. */
static float deye_soc_now(const mb_deye_live_t *l)
{
    /* bat_soc_ok: measured as a percentage in a round that still counts
     * (modbus_rtu.h); without it bat_soc is NAN or an OLDER value. */
    return bat_soc_or_nan(l->valid && l->online && l->bat_soc_ok, l->bat_soc);
}

/* What only the Deye's plan needs: the Deye answering and its settings. */
static bool build_deye(const em_cfg_t *c, char *err, size_t errlen)
{
    mb_deye_live_t l;
    modbus_rtu_get_deye_live(&l);
    if (!(l.valid && l.online)) { snprintf(err, errlen, "Deye antwortet nicht"); return false; }
    /* It answers, but not with a state of charge: no plan for the Deye
     * (tried again with every tick) -- the BYD's part goes on. */
    if (!isfinite(deye_soc_now(&l))) { snprintf(err, errlen, "Ladestand des Deye ung\xc3\xbcltig"); return false; }
    s_in.soc_pct       = deye_soc_now(&l);        /* checked above: 0..100 */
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
    return true;
}

/* A plan over six days takes seconds on this task (core 0, priority 3):
 * let the idle task and everything below run now and then, or the task
 * watchdog bites.
 *
 * That alone is not enough. Three of the feeds' hosts present chains with
 * three P-384 signatures (Let's Encrypt YE1/YE2 -> Root YE -> X2); checking
 * them is seconds of arithmetic without a pause. The feed task (priority 2,
 * same core) took every gap the planner left (core dump of build 457,
 * 2026-12-27), and with the planner below it the check alone kept the idle
 * task out for 5 s (build 458). So:
 *  - the feeds run at the IDLE priority: equal tasks take turns tick by tick,
 *    the idle task gets its share however long a handshake lasts;
 *  - the planner computes just above them, and its gaps are shared by both.
 * /api/em/plan reports the longest stretch without the idle task (idle_gap). */
#define EM_FEED_PRIO 0          /* tskIDLE_PRIORITY */
#define EM_TASK_PRIO 3
#define EM_PLAN_PRIO 1
static void plan_yield(void) { vTaskDelay(1); }

/* The BYD's grid charge for this plan (em_byd_grid.h), into blk[] on the
 * plan's grid. Needs the switch, the permission to control the BYD, a known
 * SoC and a capacity. */
static void rsv_fill(em_rsv_in_t *ri, int64_t now, const em_cfg_t *c, bool on, uint8_t soc, uint32_t until);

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

/* The BYD's part of the plan: its grid charge, the one-off reserve and the
 * slots it is kept from discharging. It needs the common inputs (prices, PV,
 * load) and the BYD's own values -- NOT the Deye: with the Deye silent this
 * still runs, a running charge window is kept and the discharge block stays.
 * common = false: there is nothing to plan on; everything of the BYD's is
 * cleared and a stored reserve reads "not computable", never the last
 * "reachable". */
static void plan_byd(int64_t now, const em_cfg_t *c, bool common)
{
    static EXT_RAM_BSS_ATTR uint8_t blk[EM_MAX_SLOTS];
    static EXT_RAM_BSS_ATTR uint8_t gch[EM_MAX_SLOTS];
    static EXT_RAM_BSS_ATTR uint8_t rmask[EM_MAX_SLOTS];
    float need = NAN, thr = NAN;
    em_rsv_out_t ro;
    memset(&ro, 0, sizeof(ro));
    ro.first = ro.last = -1;
    ro.soc_at_pct = NAN;
    ro.target_pct = c->rsv_soc;
    memset(blk, 0, sizeof(blk));
    memset(gch, 0, sizeof(gch));
    memset(rmask, 0, sizeof(rmask));
    float bsoc = em_byd_soc_now();
    if (common) {
        byd_grid_plan(c, gch, &need);
        em_rsv_in_t ri;
        rsv_fill(&ri, now, c, c->rsv_on, c->rsv_soc, c->rsv_until);
        em_rsv_plan(&ri, rmask, &ro);
        /* The BYD's share: its energy above the reserve for the dearest
         * deficit slots before the next sun (em_byd_plan.h). Only with the
         * switch and the permission to block it. B5: an EMPTY battery (0 %)
         * is planned like any other; only an unknown SoC is not. */
        if (c->byd_plan && c->byd_ctrl && c->byd_kwh > 0 && isfinite(bsoc)) {
            float eta = sqrtf((c->byd_eff_pct ? c->byd_eff_pct : EM_DEF_BYD_EFF) / 100.0f);
            float e = (bsoc - c->byd_reserve_pct) / 100.0f * c->byd_kwh * eta;
            thr = em_byd_plan(s_in.price_ct, s_in.pv_kw, s_in.load_kw, s_in.n, e, BYD_PMAX_KW, blk);
        }
    } else if (c->rsv_on && c->byd_ctrl) {
        ro.state = EM_RSV_NOCALC;
    }
    /* F18: past its deadline the reserve is void whatever else is missing.
     * It only still stands in the settings because deleting it has not
     * succeeded yet (rsv_expire reports that; no line of its own here). */
    bool expired = em_cfg_rsv_expired(c, now);
    if (expired) ro.state = EM_RSV_EXPIRED;
    /* The SoC was missing where it is needed: this part again at the next
     * tick (cheap), not in a quarter of an hour. */
    s_byd_retry = common && !isfinite(bsoc) && c->byd_ctrl && c->byd_kwh > 0 &&
                  ((c->rsv_on && !expired) || c->byd_grid || c->byd_plan);
    lock();
    memcpy(s_byd_block, blk, sizeof(blk));
    memcpy(s_byd_chg, gch, sizeof(gch));
    memcpy(s_rsv_mask, rmask, sizeof(rmask));
    if (ro.state != s_rsv.state && c->rsv_on && !expired)
        ctl_log("Ladeplan", "Reserve %u %% bis Termin: %s (erreichbar %.0f %%, %.1f kWh Netz)", (unsigned)c->rsv_soc,
                ro.state == EM_RSV_OK ? "erreichbar" : ro.state == EM_RSV_SHORT ? "NICHT erreichbar"
                : ro.state == EM_RSV_PENDING ? "wartet auf Preise"
                : ro.state == EM_RSV_NOCALC ? "derzeit nicht berechenbar (keine Preise)"
                : ro.state == EM_RSV_NODATA ? "derzeit nicht berechenbar (BYD-Werte fehlen)" : "keine Daten",
                isfinite(ro.soc_at_pct) ? (double)ro.soc_at_pct : 0.0, (double)ro.grid_kwh);
    s_rsv = ro;
    s_st.rsv_state = ro.state; s_st.rsv_soc_at = ro.soc_at_pct; s_st.rsv_grid_kwh = ro.grid_kwh;
    s_st.rsv_cost_ct = ro.cost_ct; s_st.rsv_slots = ro.slots;
    s_st.rsv_from = ro.first >= 0 ? s_in.t0 + (int64_t)ro.first * EM_SLOT_S : 0;
    s_st.rsv_to   = ro.last  >= 0 ? s_in.t0 + (int64_t)(ro.last + 1) * EM_SLOT_S : 0;
    memset(&s_st.rsv_win, 0, sizeof(s_st.rsv_win));
    s_st.rsv_win.n = em_rsv_windows(rmask, common ? s_in.n : 0, s_in.t0, s_st.rsv_win.from, s_st.rsv_win.to,
                                    EM_RSV_WIN_MAX);
    s_byd_t0 = s_in.t0; s_byd_n = common ? s_in.n : 0; s_byd_thr = thr;
    s_byd_chg_need = need;
    unlock();
}

static void plan_now(int64_t now, const em_cfg_t *c)
{
    char err[96] = "";
    /* Both storages' inputs are judged apart (B1): without prices neither
     * can be planned; without the Deye only the Deye's plan is empty. */
    bool common = build_common(now, c, err, sizeof(err));
    bool deye   = common && build_deye(c, err, sizeof(err));
    int  ms = 0;
    if (deye) {
        int64_t t0 = esp_timer_get_time();
        s_pw.max_steps = 0;
        s_pw.yield     = plan_yield;
        vTaskPrioritySet(NULL, EM_PLAN_PRIO);
        em_plan_compute(&s_in, &s_work, &s_pw);
        vTaskPrioritySet(NULL, EM_TASK_PRIO);
        ms = (int)((esp_timer_get_time() - t0) / 1000);
    }
    plan_byd(now, c, common);
    lock();
    if (deye) {
        s_plan = s_work;
        s_st.updated = now;
        s_st.err[0] = '\0';
        s_plan_ms    = (uint32_t)ms;
        s_plan_steps = s_pw.steps; s_plan_cut = s_pw.budget_hit;
    } else {
        snprintf(s_st.err, sizeof(s_st.err), "%s", err);
        s_plan.n = 0;
    }
    s_common_ok = common;
    s_byd_alone = common && !deye;
    unlock();
    s_plan_retry = !deye;                  /* a missing part: again at the next tick */
    if (!deye) return;
    int bc = 0;
    for (int i = 0; i < s_in.n; i++) bc += s_byd_chg[i];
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

/* End what the plan holds the DEYE to. The BYD's discharge block is not
 * touched: with no plan for the Deye (it does not answer) the BYD's part of
 * the plan still stands. */
static void release_deye(const char *why)
{
    /* By its number: only OUR order is ended, never one that someone else
     * gave since -- not even one with the same mode and power. */
    if (s_own_charge && deye_ctrl_release(s_own_seq, DEYE_SRC_PLAN) == ESP_OK)
        ESP_LOGI(TAG, "charge released (%s)", why);
    s_own_charge = false;
    if (s_own_hold) { modbus_rtu_set_hold(0); s_own_hold = false; }
}

/* ... and the BYD's discharge block of the plan as well. */
static void release_all(const char *why)
{
    release_deye(why);
    if (s_own_byd)  { if (!s_thr_blk) fronius_storage_block_discharge(false, 0); s_own_byd = false; }
    s_rsv_hold = false;
}

/* Our forced charge of the BYD is in force (or requested): the Fronius
 * module holds a charge whose end is the one we set. */
static bool byd_chg_ours(const fronius_storage_status_t *fs)
{
    return s_byd_chg_until && s_byd_seq && fs->force_seq == s_byd_seq;
}

static void rsv_fill(em_rsv_in_t *ri, int64_t now, const em_cfg_t *c, bool on, uint8_t soc, uint32_t until)
{
    *ri = (em_rsv_in_t){ .t0 = s_in.t0, .now = now, .n = s_in.n,
        .price_ct = s_in.price_ct, .pv_kw = s_in.pv_kw, .load_kw = s_in.load_kw,
        .pv_share = 0.0f, .soc_pct = em_byd_soc_now(), .cap_kwh = c->byd_kwh,
        .charge_kw = c->byd_grid_w / 1000.0f,
        .eta_chg = sqrtf((c->byd_eff_pct ? c->byd_eff_pct : EM_DEF_BYD_EFF) / 100.0f),
        .soc_max_pct = c->byd_max_soc ? c->byd_max_soc : 100, .max_chg_ct = c->max_chg_ct,
        .on = on && c->byd_ctrl, .target_pct = soc, .until = until };
}

/* 2026-12-24: a grid charge of the BYD starts only when the connection has
 * room for it (it used to start whatever the car and the Deye drew, and was
 * taken away again only once the Deye could give no more). No fresh meter
 * value with the SLS guard on: no start. The Deye charges and could give:
 * the room is asked for (the import guard throttles it by `w`), and the BYD
 * starts in one of the next rounds. */
static bool byd_sls_room(int w)
{
    uint8_t a = nvs_store_get_sls_a();
    if (a == 0) return true;
    float p[3], tot = 0, worst;
    if (modbus_tcp_grid_phases_fresh(p, MB_GRID_MAX_AGE_MS)) {
        worst = p[0]; if (p[1] > worst) worst = p[1]; if (p[2] > worst) worst = p[2];
    } else if (modbus_tcp_grid_w_fresh(&tot, MB_GRID_MAX_AGE_MS)) {
        worst = tot / 3.0f;
    } else return false;
    float room = 3.0f * ((float)a * 230.0f * 0.9f - 300.0f - worst);
    if (room >= (float)w) return true;
    if (deye_ctrl_get_mode() == DEYE_MODE_FORCE_CHARGE && !modbus_tcp_sls_import_at_floor())
        modbus_tcp_sls_import_reserve(w);
    return false;
}

static void byd_grid_stop(const char *why)
{
    fronius_storage_status_t fs;
    fronius_storage_get(&fs);
    /* by its number: ends our order and no one else's */
    if (s_byd_seq && fronius_storage_force_release(s_byd_seq, why))
        ESP_LOGI(TAG, "BYD grid charge stopped (%s)", why);
    s_byd_chg_until = 0;
    s_byd_seq = 0;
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
        s_byd_seq = 0;
    }
    lock();
    int i = (s_byd_n && now >= s_byd_t0) ? (int)((now - s_byd_t0) / EM_SLOT_S) : -1;
    /* A slot is ours for the regular grid charge (needs its switch) or for
     * the one-off reserve (needs only the BYD control). */
#define BYD_SLOT(k) ((c->byd_grid && s_byd_chg[k]) || s_rsv_mask[k])
    bool in  = i >= 0 && i < s_byd_n;
    bool on  = in && BYD_SLOT(i);
    bool rsv_only = on && !(c->byd_grid && s_byd_chg[i]);
    int  j  = i;
    if (on) while (j + 1 < s_byd_n && BYD_SLOT(j + 1)) j++;
#undef BYD_SLOT
    int64_t bend = on ? s_byd_t0 + (int64_t)(j + 1) * EM_SLOT_S : 0;
    unlock();
    if (!on || !c->byd_ctrl) {
        if (s_byd_chg_until) byd_grid_stop("Ladefenster zu Ende");
        return;
    }
    if (now < s_sls_byd_hold) {                  /* the SLS guard took it away (sls_byd_tick) */
        if (s_byd_chg_until) byd_grid_stop("SLS-Schutz: Netzbezug zu hoch");
        return;
    }
    if (now < s_byd_wrong_hold) return;          /* it ran against our charge (byd_wrong_tick) */
    if (fs.force != FRONIUS_FORCE_OFF && !byd_chg_ours(&fs)) return;   /* the operator's or the threshold's */
    if (s_thr_byd_until) return;                 /* the threshold charges it: it goes first */
    /* (Re)start when none of ours runs or the block got longer. A block
     * that ends early is cut at its end above (the next slot is not ours). */
    float target = c->byd_max_soc ? c->byd_max_soc : 100.0f;
    /* A slot that is there for the reserve alone charges to the reserve. */
    if (rsv_only && c->rsv_soc < target) target = c->rsv_soc;
    /* A changed power or target is taken at once, not with the next block. */
    bool changed = s_byd_chg_until && (fs.force_w != c->byd_grid_w || fabsf(fs.force_soc - target) > 0.5f);
    if (s_byd_chg_until && s_byd_chg_until >= bend && !changed) return;
    if (!s_byd_chg_until && !byd_sls_room(c->byd_grid_w)) return;   /* no room at the connection yet */
    uint16_t minutes = (uint16_t)((bend - now + 59) / 60);
    if (minutes < 1) minutes = 1;
    if (minutes > FRONIUS_FORCE_MAX_MIN) minutes = FRONIUS_FORCE_MAX_MIN;
    uint32_t seq = 0;
    if (fronius_storage_force_start(FRONIUS_FORCE_CHARGE, c->byd_grid_w, minutes, target, now,
                                    FRONIUS_SRC_PLAN, &seq) == ESP_OK) {
        s_byd_chg_until = now + (int64_t)minutes * 60;
        s_byd_seq       = seq;
        ESP_LOGI(TAG, "BYD grid charge %u W to %.0f %% for %u min%s", c->byd_grid_w, target, minutes,
                 rsv_only ? " (reserve)" : "");
        ctl_log("Ladeplan", "BYD l\xc3\xa4" "dt %u W bis %.0f %%, %u min%s", (unsigned)c->byd_grid_w, (double)target,
                (unsigned)minutes, rsv_only ? " (Reserve mit Termin)" : "");
    }
}

/* ------------------------- charge below X ct --------------------------- */

static void thr_deye(int64_t now, const em_cfg_t *c, float price)
{
    mb_deye_live_t l;
    modbus_rtu_get_deye_live(&l);
    /* F04: a number that is no percentage is "unknown", not "full": 65535
     * read as "target reached" and ended the charge under that name. */
    float soc  = deye_soc_now(&l);
    bool  want = em_thr_want(c->thr_on[EM_THR_DEYE], c->thr_ct[EM_THR_DEYE], price, soc,
                             c->thr_soc[EM_THR_DEYE], &s_thr_full[EM_THR_DEYE]);
    deye_force_t df;
    deye_force_get(&df);
    /* Someone else changed the Deye (display, MQTT, the web page's forced
     * mode): theirs wins, until the next quarter hour. */
    if (s_thr_deye && (df.mode != DEYE_FORCE_OFF || deye_ctrl_get_seq() != s_thr_deye_seq)) {
        s_thr_deye = false;
        s_thr_deye_off_until = em_slot_floor(now) + EM_SLOT_S;
        ESP_LOGW(TAG, "price threshold: the Deye was changed by hand -- leaving it until the next quarter hour");
        ctl_log("Preisschwelle", "Deye von anderer Stelle geändert – Pause bis zur nächsten Viertelstunde");
    }
    /* A forced mode a person stands behind (display, MQTT, web, sweep) is in
     * force and it is not ours: theirs wins. This used to be noticed only
     * while the threshold was ALREADY charging -- a discharge started at the
     * display was turned into a charge the moment the price fell. */
    bool manual = !s_thr_deye && deye_ctrl_get_mode() != DEYE_MODE_NORMAL &&
                  deye_src_is_manual(deye_ctrl_get_source());
    bool hands_off = df.mode != DEYE_FORCE_OFF || eff_sweep_running() || now < s_thr_deye_off_until || manual ||
                     now < s_auto_pause_until;
    /* Price or SoC unknown for a moment (a restart, a missed poll): a
     * running charge goes on -- "unknown" is not "above the threshold". */
    if (s_thr_deye && c->thr_on[EM_THR_DEYE] && now >= s_auto_pause_until &&
        (!isfinite(price) || !isfinite(soc))) return;
    if (want && !hands_off) {
        /* Renewed every THR_RENEW_S -- and at once when the operator changed
         * the power or the target while it runs (2026-12-02: changed from
         * 2000 to 5000 W, it went on with 2000 for half an hour). */
        bool changed = s_thr_deye && (s_thr_deye_w != c->thr_w[EM_THR_DEYE] ||
                                      s_thr_deye_soc != c->thr_soc[EM_THR_DEYE]);
        if (!s_thr_deye || changed || now - s_thr_deye_at >= THR_RENEW_S) {
            int w = c->thr_w[EM_THR_DEYE];
            if (deye_ctrl_apply_auto_from(DEYE_SRC_THRESHOLD, DEYE_MODE_FORCE_CHARGE, w, c->thr_soc[EM_THR_DEYE],
                                          THR_LIMIT_S, &s_thr_deye_seq) == ESP_OK) {
                if (!s_thr_deye || changed) {
                    ESP_LOGI(TAG, "price threshold: %.2f ct < %.2f ct -> Deye charges %d W to %u %%%s",
                             price, c->thr_ct[EM_THR_DEYE], w, c->thr_soc[EM_THR_DEYE], changed ? " (changed)" : "");
                    ctl_log("Preisschwelle", "Deye lädt %d W bis %u %%: %.1f ct < %.1f ct%s", w,
                            c->thr_soc[EM_THR_DEYE], price, c->thr_ct[EM_THR_DEYE], changed ? " (geändert)" : "");
                }
                s_thr_deye_w   = w;
                s_thr_deye_soc = c->thr_soc[EM_THR_DEYE];
                s_own_charge  = false;            /* a charge of the plan is replaced */
                s_thr_deye    = true;
                s_thr_deye_at = now;
            }
        }
    } else if (s_thr_deye) {
        deye_ctrl_release(s_thr_deye_seq, DEYE_SRC_THRESHOLD);
        ESP_LOGI(TAG, "price threshold: Deye charge ends (%s)",
                 !c->thr_on[EM_THR_DEYE] ? "switched off" : s_thr_full[EM_THR_DEYE] ? "target reached" : "price");
        ctl_log("Preisschwelle", "Deye-Ladung endet: %s",
                !c->thr_on[EM_THR_DEYE] ? "ausgeschaltet" : s_thr_full[EM_THR_DEYE] ? "Ziel erreicht"
                : hands_off ? "Handbetrieb hat Vorrang"
                : s_thr_fc ? "nur Prognosepreis, kein echter Preis" : "Preis über der Schwelle");
        s_thr_deye = false;
    }
}

static void thr_byd(int64_t now, const em_cfg_t *c, float price)
{
    float soc  = em_byd_soc_now();
    bool  want = c->byd_ctrl && now >= s_auto_pause_until && now >= s_sls_byd_hold &&
                 now >= s_byd_wrong_hold &&
                 em_thr_want(c->thr_on[EM_THR_BYD], c->thr_ct[EM_THR_BYD], price, soc,
                             c->thr_soc[EM_THR_BYD], &s_thr_full[EM_THR_BYD]);
    fronius_storage_status_t fs;
    fronius_storage_get(&fs);
    bool ours = s_thr_byd_until && s_thr_byd_seq && fs.force_seq == s_thr_byd_seq;
    if (s_thr_byd_until && !ours) { s_thr_byd_until = 0; s_thr_byd_seq = 0; }   /* ended or replaced */
    /* A forced mode that is neither ours nor the plan's grid charge is the
     * operator's: hands off. The grid charge gives way to the threshold. */
    bool other = fs.force != FRONIUS_FORCE_OFF && !ours && !byd_chg_ours(&fs);
    /* As for the Deye: unknown is not "stop". After a restart the BYD's SoC
     * is unknown for a minute; that ended the charge and let the plan's grid
     * charge (2 kW) step in for a tick (2026-12-02). */
    if (ours && c->byd_ctrl && c->thr_on[EM_THR_BYD] && now >= s_auto_pause_until &&
        (!isfinite(price) || !isfinite(soc))) return;
    if (want && !other) {
        /* as for the Deye: a changed power or target is taken at once */
        bool changed = ours && (fs.force_w != c->thr_w[EM_THR_BYD] ||
                                fabsf(fs.force_soc - c->thr_soc[EM_THR_BYD]) > 0.5f);
        if (!ours || changed || now - s_thr_byd_at >= THR_RENEW_S) {
            uint16_t w = c->thr_w[EM_THR_BYD];
            if (!ours && !byd_sls_room(w)) return;               /* no room at the connection yet */
            if (fronius_storage_force_start(FRONIUS_FORCE_CHARGE, w, THR_LIMIT_S / 60, c->thr_soc[EM_THR_BYD], now,
                                            FRONIUS_SRC_THRESHOLD, &s_thr_byd_seq) == ESP_OK) {
                if (!ours || changed)
                    ESP_LOGI(TAG, "price threshold: %.2f ct < %.2f ct -> BYD charges %u W to %u %%%s",
                             price, c->thr_ct[EM_THR_BYD], w, c->thr_soc[EM_THR_BYD], changed ? " (changed)" : "");
                s_thr_byd_until = now + THR_LIMIT_S;
                s_thr_byd_at    = now;
                s_byd_chg_until = 0;                             /* replaced */
                s_byd_seq       = 0;
            }
        }
    } else if (ours) {
        fronius_storage_force_release(s_thr_byd_seq, s_thr_full[EM_THR_BYD] ? "Ziel der Preisschwelle erreicht"
                                                    : s_thr_fc ? "nur Prognosepreis, kein echter Preis"
                                                               : "Preis wieder über der Schwelle");
        s_thr_byd_until = 0;
        s_thr_byd_seq   = 0;
    }
}

/* SLS import guard, second stage (2026-12-24). The first stage throttles the
 * Deye's charge (modbus_tcp.c). When that is not enough -- the Deye is at its
 * charge floor, or not charging at all -- and the worst phase still draws
 * more than 90 % of the SLS rating for two rounds in a row, OUR grid charge
 * of the BYD ends (plan and price rule) and none starts for SLS_BYD_HOLD_S.
 * A forced charge started by hand ends too (same breaker), without a pause. */
#define SLS_BYD_HOLD_S (15 * 60)
static void sls_byd_tick(int64_t now)
{
    static int over_n;
    uint8_t a = nvs_store_get_sls_a();
    float p[3], tot = 0, worst;
    if (a == 0) { over_n = 0; return; }
    if (modbus_tcp_grid_phases_fresh(p, MB_GRID_MAX_AGE_MS)) {
        worst = p[0]; if (p[1] > worst) worst = p[1]; if (p[2] > worst) worst = p[2];
    } else if (modbus_tcp_grid_w_fresh(&tot, MB_GRID_MAX_AGE_MS)) {
        worst = tot / 3.0f;
    } else {
        /* No meter value: a guard that sees nothing lets nothing through.
         * Two rounds, then our BYD charges end until the meter is back. */
        over_n = 0;
        static int blind_n;
        bool ours_b = s_thr_byd_until || s_byd_chg_until;
        blind_n = ours_b ? blind_n + 1 : 0;
        if (blind_n < 2) return;
        blind_n = 0;
        ctl_log("SLS-Schutz", "Kein frischer Netzz\xc3\xa4hler-Messwert: BYD-Netzladung beendet, bis der "
                "Z\xc3\xa4hler wieder misst");
        if (s_thr_byd_until) {
            fronius_storage_force_release(s_thr_byd_seq, "SLS-Schutz: kein Netzz\xc3\xa4hler-Messwert");
            s_thr_byd_until = 0;
            s_thr_byd_seq   = 0;
        }
        if (s_byd_chg_until) byd_grid_stop("SLS-Schutz: kein Netzz\xc3\xa4hler-Messwert");
        return;
    }
    float limit = (float)a * 230.0f * 0.9f;
    bool deye_can = deye_ctrl_get_mode() == DEYE_MODE_FORCE_CHARGE && !modbus_tcp_sls_import_at_floor();
    over_n = worst > limit && !deye_can ? over_n + 1 : 0;
    if (over_n < 2) return;
    bool ours = s_thr_byd_until || s_byd_chg_until;
    if (now >= s_sls_byd_hold && ours)
        ctl_log("SLS-Schutz", "Netzbezug %.1f A je Phase \xc3\xbc" "ber %.1f A (SLS %u A): BYD-Netzladung beendet, "
                "15 min Pause", worst / 230.0f, limit / 230.0f, (unsigned)a);
    s_sls_byd_hold = now + SLS_BYD_HOLD_S;
    if (s_thr_byd_until) {
        fronius_storage_force_release(s_thr_byd_seq, "SLS-Schutz: Netzbezug zu hoch");
        s_thr_byd_until = 0;
        s_thr_byd_seq   = 0;
    }
    if (s_byd_chg_until) byd_grid_stop("SLS-Schutz: Netzbezug zu hoch");
    /* A forced CHARGE someone started by hand draws from the same breaker:
     * it ends too (a discharge relieves it and stays). */
    fronius_storage_status_t fs;
    fronius_storage_get(&fs);
    if (!ours && fs.force == FRONIUS_FORCE_CHARGE) {
        ctl_log("SLS-Schutz", "Netzbezug %.1f A je Phase \xc3\xbc" "ber %.1f A (SLS %u A): BYD-Zwangsladen von Hand "
                "beendet", worst / 230.0f, limit / 230.0f, (unsigned)a);
        fronius_storage_force_stop("SLS-Schutz: Netzbezug zu hoch");
    }
}

/* The BYD runs AGAINST our grid charge (2026-12-24: the Fronius held
 * StorCtl_Mod 3, OutWRte -65 %, ChaGriSet 1 -- read back as written -- and
 * discharged at exactly the 5 kW of the order, ChaSt DISCHARGING). The
 * registers are no proof; what the battery does is. After 2 min: withdraw
 * the order and set it again after a pause, once. If it runs against it
 * again within 30 min: the grid charge ends for an hour, with a log line.
 * Only our own charges -- the operator's forced mode is left alone. */
#define BYD_WRONG_AFTER_S  120
#define BYD_WRONG_RETRY_S  60
#define BYD_WRONG_GIVEUP_S (60 * 60)
#define BYD_WRONG_FORGET_S (30 * 60)
static void byd_wrong_tick(int64_t now)
{
    uint32_t since = 0; float w = NAN;
    bool ours = s_thr_byd_until || s_byd_chg_until;
    if (s_byd_wrong_n && s_byd_wrong_last && now - s_byd_wrong_last > BYD_WRONG_FORGET_S && now >= s_byd_wrong_hold)
        s_byd_wrong_n = 0;
    if (!ours || ctl_who_effect_byd(&since, &w) != CTL_FX_WRONG || since < BYD_WRONG_AFTER_S) return;
    s_byd_wrong_last = now;
    s_byd_wrong_n++;
    bool give_up = s_byd_wrong_n >= 2;
    s_byd_wrong_hold = now + (give_up ? BYD_WRONG_GIVEUP_S : BYD_WRONG_RETRY_S);
    if (give_up)
        ctl_log("BYD-Pr\xc3\xbc" "fung", "BYD entl\xc3\xa4" "dt wieder trotz Ladeauftrag (%.1f kW seit %u s): "
                "Netzladung beendet, 60 min Pause. Einstellungen am Fronius pr\xc3\xbc" "fen.",
                isfinite(w) ? fabsf(w) / 1000.0f : 0.0f, (unsigned)since);
    else
        ctl_log("BYD-Pr\xc3\xbc" "fung", "BYD arbeitet gegen den Ladeauftrag (%.1f kW seit %u s): Auftrag "
                "zur\xc3\xbc" "ckgenommen, in 60 s neu gesetzt", isfinite(w) ? fabsf(w) / 1000.0f : 0.0f,
                (unsigned)since);
    const char *why = give_up ? "BYD arbeitet wiederholt gegen den Auftrag" : "BYD arbeitet gegen den Auftrag";
    if (s_thr_byd_until) {
        fronius_storage_force_release(s_thr_byd_seq, why);
        s_thr_byd_until = 0;
        s_thr_byd_seq   = 0;
    }
    if (s_byd_chg_until) byd_grid_stop(why);
}

/* Both thresholds, every tick and in every mode -- before the plan acts. */
static void thr_tick(int64_t now, const em_cfg_t *c)
{
    sls_byd_tick(now);
    byd_wrong_tick(now);
    static EXT_RAM_BSS_ATTR price_set_t ps;
    price_feed_get(&ps);
    float price = em_series_at(&ps.total, now);
    /* Only a REAL price (the auction's) may start or keep a charge from the
     * grid. A forecast is no price: on 2026-12-24 a two-day-old one stood
     * at 33 ct while Tibber billed 20 -- with the next stale forecast the
     * other way round the rule would charge at the dearest hour. A forecast
     * reads as "above the threshold" (a known price, not an unknown one:
     * a running charge ends instead of going on). */
    bool real = isfinite(price) && now >= ps.total.t0 && (now - ps.total.t0) / EM_SLOT_S < (int64_t)ps.known;
    s_thr_fc = isfinite(price) && !real;
    if (s_thr_fc) price = EM_THR_FC_CT;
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

    /* The settings store could not be read at boot (nvs_store_degraded): the
     * manager runs on defaults and cannot know what an inverter still owes
     * us, nor store a marker for a new intervention. No automatic order. */
    bool auto_on = c->mode == EM_MODE_AUTO && !eff_sweep_running() && !nvs_store_degraded();

    /* The user took over: our charge is no longer what deye_ctrl holds --
     * or a forced mode from the web page runs (same power as ours or not). */
    deye_force_t df;
    deye_force_get(&df);
    if (s_own_charge && (df.mode || deye_ctrl_get_seq() != s_own_seq)) {
        s_own_charge   = false;
        s_paused_until = s_block_end > now ? s_block_end : now + 3600;
        ESP_LOGW(TAG, "manual change -- automation paused until the block ends");
        ctl_log("Ladeplan", "Deye von anderer Stelle geändert (%s) – Plan pausiert bis zum Blockende",
                deye_ctrl_src_name(deye_ctrl_get_source()));
    }
    bool paused = now < s_paused_until || now < s_auto_pause_until;
    /* The BYD's grid charge is its own: the operator taking over the Deye
     * does not pause it -- and it runs on the BYD's own slots (s_byd_n), not
     * on the Deye's plan: a Deye that does not answer has no plan, and that
     * used to end a running BYD charge window (B1). */
    if (auto_on && s_byd_n && now >= s_auto_pause_until) byd_grid_act(now, c);
    else if (s_byd_chg_until) byd_grid_stop(now < s_auto_pause_until ? "Automatik pausiert"
                                            : !auto_on ? "Automatik aus" : "kein Plan");
    /* A refusal belongs to the plan's own attempt of THIS tick. On every
     * path below that does not try (threshold, pause, hand operation) it is
     * void -- left standing, it marked the operator's own order as "failed"
     * in the history for as long as they kept it. */
    /* The operator's price threshold charges the Deye (thr_tick): the plan
     * keeps its hands off the Deye. */
    if (s_thr_deye) {
        s_own_charge = false;
        if (s_own_hold) { modbus_rtu_set_hold(0); s_own_hold = false; }
        lock(); s_st.acting = false; s_st.paused = false; s_st.refused = false; unlock();
        return;
    }
    if (!auto_on || paused) {
        release_all(!auto_on ? "not in AUTO" : "paused");
        lock(); s_st.acting = false; s_st.paused = paused; s_st.refused = false; unlock();
        return;
    }
    /* A manual forced mode in force (not ours) also means: hands off. */
    if (i >= 0 && !s_own_charge && deye_ctrl_get_mode() != DEYE_MODE_NORMAL) {
        release_all("manual forced mode");
        lock(); s_st.acting = false; s_st.paused = true; s_st.refused = false; unlock();
        return;
    }

    bool charge_refused = false;
    /* No plan for the Deye (it does not answer, its capacity is missing):
     * nothing of ours stays in it -- the BYD's part below goes on. */
    if (i < 0) release_deye("no plan");
    else switch (sp.act) {
    case EM_ACT_CHARGE: {
        if (s_own_hold) { modbus_rtu_set_hold(0); s_own_hold = false; }
        int w = (int)(sp.charge_kw * 1000.0f + 0.5f);
        int soc = (int)(target + 0.5f);
        if (soc > c->soc_max_pct) soc = c->soc_max_pct;
        if (!s_own_charge || s_block_end != bend) {
            uint32_t lim = (uint32_t)(bend - now + 600);
            esp_err_t ae = deye_ctrl_apply_auto_from(DEYE_SRC_PLAN, DEYE_MODE_FORCE_CHARGE, w, soc, lim, &s_own_seq);
            if (ae != ESP_OK) {
                /* Refused (marker not storable, undo owed elsewhere): the plan
                 * is NOT being carried out, and must not be recorded as if. */
                s_own_charge = false;
                charge_refused = true;
            } else {
                s_own_charge = true;
                s_own_w      = w;
                s_own_soc    = soc;
                s_block_end  = bend;
                ESP_LOGI(TAG, "charge %d W to %d %% until block end", w, soc);
                ctl_log("Ladeplan", "Deye lädt %d W bis %d %%, Block noch %d min", w, soc, (int)((bend - now) / 60));
            }
        } else if (w != s_own_w || soc != s_own_soc) {
            /* The same block, another quarter hour: the plan sets the power
             * per slot and may have moved the target in a replan. The order
             * used to be sent only when the block END moved -- 2 kW, then
             * 5 kW in one block stayed at 2 kW. Only what changed is written,
             * and the block's window does not start over. */
            /* A3: by OUR order's number. Between the takeover check above
             * and this call someone else's charge may have replaced ours; it
             * must not get our set-points. And only what deye_ctrl accepted
             * is taken over here -- refused, the same values are offered
             * again with the next tick. */
            esp_err_t re = deye_ctrl_retune_charge_seq(s_own_seq, w, soc);
            if (re == ESP_OK) {
                ESP_LOGI(TAG, "charge retuned: %d W to %d %% (was %d W to %d %%)", w, soc, s_own_w, s_own_soc);
                ctl_log("Ladeplan", "Deye-Ladung nachgeführt: %d W bis %d %% (vorher %d W, %d %%)",
                        w, soc, s_own_w, s_own_soc);
                s_own_w   = w;
                s_own_soc = soc;
            } else if (re == ESP_ERR_INVALID_STATE) {
                /* no longer our order: the takeover check sees it next tick */
                ESP_LOGW(TAG, "retune skipped: order %u is not in force any more", (unsigned)s_own_seq);
            }
        }
        break;
    }
    case EM_ACT_HOLD:
        if (s_own_charge) release_deye("hold follows");
        modbus_rtu_set_hold(HOLD_RENEW_S);
        s_own_hold  = true;
        s_block_end = bend;
        break;
    default:
        release_deye("normal");
        break;
    }

    bool byd_keep = false;
    lock();
    int bi = (s_byd_n && now >= s_byd_t0) ? (int)((now - s_byd_t0) / EM_SLOT_S) : -1;
    if (bi >= 0 && bi < s_byd_n) byd_keep = s_byd_block[bi];
    unlock();
    /* The reserve: until its deadline the BYD is not discharged below the
     * target -- the plan's "reachable" assumes exactly that. */
    float bsoc = em_byd_soc_now();
    s_rsv_hold = c->byd_ctrl && c->rsv_on && s_rsv.in_force && isfinite(bsoc) &&
                 bsoc <= em_rsv_floor_pct(&s_rsv, c->byd_reserve_pct) + 0.5f;
    bool want_byd = c->byd_ctrl && (sp.act != EM_ACT_NORMAL || (c->byd_plan && byd_keep) || s_rsv_hold);
    if (want_byd) { fronius_storage_block_discharge(true, BYD_REVERT_S); s_own_byd = true; }
    else if (s_own_byd) { if (!s_thr_blk) fronius_storage_block_discharge(false, 0); s_own_byd = false; }

    lock(); s_st.acting = i >= 0 && !charge_refused; s_st.paused = false; s_st.refused = charge_refused; unlock();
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
    static EXT_RAM_BSS_ATTR float v[96];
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
    /* Not something that settles by itself: said at once. */
    if (s_feeds_off) ADD("Internetabrufe ausgesetzt (eingeschr\xc3\xa4nkter Betrieb)");
    if (s_feed_trouble_txt[0]) ADD("%s", s_feed_trouble_txt);
    if (nvs_store_degraded()) ADD("Einstellungsspeicher nicht lesbar \xe2\x80\x93 keine Automatik");
    if (s_rsv_del_pending) ADD("Reserve abgelaufen, L\xc3\xb6schen ausstehend (Speichern fehlgeschlagen)");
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

/* One of the three alert states. A state must have lasted `on_s` before it
 * begins (a restart, one missed poll) and clears at once; begin and end each
 * leave ONE line in the decision log. */
static bool alert_edge(bool *state, int64_t *since, bool cond, int64_t now, int on_s, const char *name)
{
    if (!cond) {
        *since = 0;
        if (*state) { *state = false; ctl_log("Meldung", "Entwarnung: %s", name); }
        return false;
    }
    if (!*since) *since = now;
    if (!*state && now - *since >= on_s) { *state = true; ctl_log("Meldung", "Beginn: %s", name); }
    return *state;
}

static void alerts(int64_t now, bool *undo, bool *meter, bool *lockfx, bool *dir, bool *dir_byd)
{
    static bool    s_undo, s_meter, s_lockfx, s_dir, s_dir_byd;
    static int64_t t_undo, t_meter, t_lockfx, t_dir, t_dir_byd;
    *dir = alert_edge(&s_dir, &t_dir, ctl_who_effect(NULL, NULL) == CTL_FX_WRONG, now, 0,
                      "Deye-Akku arbeitet gegen den Auftrag");
    *dir_byd = alert_edge(&s_dir_byd, &t_dir_byd, ctl_who_effect_byd(NULL, NULL) == CTL_FX_WRONG, now, 0,
                          "BYD-Akku arbeitet gegen den Auftrag");
    deye_ctrl_status_t cs;
    deye_ctrl_get_status(&cs);
    fronius_storage_status_t fs;
    fronius_storage_get(&fs);
    /* 2.3: a restore that FAILED is owed however readable the Fronius is --
     * a good first read used to hide the refused write behind `ok`. */
    bool byd_owed = fs.restore_failed || fs.dev_pending || (fs.restore_needed && !fs.ok);
    mb_served_t sv;
    modbus_rtu_get_served(&sv);
    mb_hold_state_t hs;
    modbus_rtu_get_hold_state(&hs);
    *undo   = alert_edge(&s_undo,   &t_undo,   cs.owed || byd_owed, now, 30, "R\xc3\xbc" "cknahme offen");
    /* 2.4: by the AGE of the measurement the emulation feeds on, not by its
     * "quiet" state -- with unlimited bridging that state is never reached,
     * and without a slave request it is never updated. Bridging and the
     * deliberate silence both mean: the Deye regulates on no fresh value. */
    uint32_t gage = 0;
    mb_grid_feed_t gf = modbus_rtu_grid_feed_state(&gage);
    bool meter_stale = gf == MB_GRID_FEED_BRIDGED || gf == MB_GRID_FEED_SILENT ||
                       (gf == MB_GRID_FEED_STALE && sv.slave_running);
    *meter  = alert_edge(&s_meter,  &t_meter,  meter_stale, now, 30, "Regelz\xc3\xa4hler veraltet");
    *lockfx = alert_edge(&s_lockfx, &t_lockfx, hs.requested && hs.violated, now, 0, "Sperre ohne messbare Wirkung");
}

/* --------------------------- status in words --------------------------- */

/* What the automation does about the stored reserve right now (EM_RSV_X_*).
 * Under the lock (reads the BYD's slots). */
static uint8_t rsv_exec(int64_t now, const em_cfg_t *c)
{
    if (!c->rsv_on)                 return EM_RSV_X_NONE;
    if (em_cfg_rsv_expired(c, now)) return EM_RSV_X_EXPIRED;   /* in every mode */
    if (c->mode == EM_MODE_OFF)     return EM_RSV_X_OFF;
    if (!c->byd_ctrl)               return EM_RSV_X_NOCTRL;
    if (c->mode != EM_MODE_AUTO)    return EM_RSV_X_PLAN;
    if (now < s_auto_pause_until || eff_sweep_running()) return EM_RSV_X_PAUSED;
    int bi = (s_byd_n && now >= s_byd_t0) ? (int)((now - s_byd_t0) / EM_SLOT_S) : -1;
    if (s_byd_chg_until && bi >= 0 && bi < s_byd_n && s_rsv_mask[bi]) return EM_RSV_X_CHARGE;
    if (s_rsv_hold)                 return EM_RSV_X_HOLD;
    return EM_RSV_X_WAIT;
}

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

    static EXT_RAM_BSS_ATTR em_cfg_t c;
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
    bool al_undo, al_meter, al_lock, al_dir, al_dir_byd;
    alerts(now, &al_undo, &al_meter, &al_lock, &al_dir, &al_dir_byd);

    lock();
    em_status_t *st = &s_st;
    st->alert_undo = al_undo; st->alert_meter = al_meter; st->alert_lock = al_lock; st->alert_dir = al_dir;
    st->alert_dir_byd = al_dir_byd;
    st->feeds_off     = s_feeds_off;
    st->byd_plan_alone = s_byd_alone && s_byd_n > 0;
    /* B2: the reserve as STORED, in every mode and whatever the plan says,
     * and what the automation does about it -- apart from rsv_state, which
     * is the computed reachability. */
    st->rsv_stored = c.rsv_on != 0;
    st->rsv_soc    = c.rsv_soc;
    st->rsv_until  = c.rsv_on ? c.rsv_until : 0;
    st->rsv_exec   = rsv_exec(now, &c);
    st->rsv_del_pending = s_rsv_del_pending && c.rsv_on;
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
        st->plan_ms    = s_plan_ms;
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
    st->deye_soc = deye_soc_now(&l);          /* F04: NAN unless it is a percentage */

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
        /* the Deye's plan is missing -- the BYD's may well be there (B1) */
        snprintf(st->why, sizeof(st->why), "kein Plan: %.80s%s", st->err,
                 st->byd_plan_alone && st->mode != EM_MODE_OFF ? " \xc2\xb7 BYD-Plan l\xc3\xa4uft weiter" : "");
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

/* F11: the end price valid AT `t`, straight from the published series, NAN
 * when none is known for that time. History and battery cost used to take
 * s_st.price_now_ct -- set by describe() in the PREVIOUS round, so the first
 * round of a quarter hour without a price wrote the price of the quarter hour
 * before into it. Asked for the sample's own timestamp instead, a gap in the
 * prices stays a gap. Own copy (PSRAM): this runs before describe(). */
static float price_at(int64_t t)
{
    static EXT_RAM_BSS_ATTR price_set_t ps;
    price_feed_get(&ps);
    return em_series_at(&ps.total, t);
}

/* One sample for the quarter-hour record (em_hist.h). The plan's view is the
 * one describe() left in s_st on the previous tick -- ten seconds late, which
 * a quarter hour does not notice. The price is not: it is the one of `now`
 * (price_at), passed in so history and battery cost use the same value. */
static void hist_tick(int64_t now, const em_cfg_t *c, float price_ct)
{
    eh_sample_t s;
    mb_deye_live_t l;
    modbus_rtu_get_deye_live(&l);
    bool deye = l.valid && l.online;
    s.deye_soc   = deye_soc_now(&l);              /* F04: NAN unless a measured percentage */
    s.deye_bat_w = deye ? l.bat_p : NAN;
    modbus_tcp_status_t ts;
    modbus_tcp_get_status(&ts);
    bool tcp = ts.dev_count && ts.connected;
    /* B5: a fresh 0 % is recorded as 0 %, only NAN is a gap. */
    s.byd_soc = bat_soc_or_nan(tcp, ts.byd_soc);
    s.grid_w  = tcp ? ts.grid_w : NAN;
    s.pv_w    = tcp ? ts.pv_w : NAN;
    s.house_w = tcp ? ts.house_w : NAN;
    lock();
    s.price_ct = price_ct;
    s.act      = (c->mode == EM_MODE_OFF || !s_plan.n) ? EH_ACT_NONE : s_st.act_now;
    s.mode     = c->mode;
    s.acting   = s_st.acting;
    s.paused   = s_st.paused;
    unlock();
    /* 2.6: the order actually in force at the Deye and whether the inverter
     * confirmed it, recorded apart from "the plan is active". */
    {
        _Static_assert(DEYE_SRC_PLAN + 1 == EH_SRC_PLAN, "EH_SRC_* follows DEYE_SRC_* + 1");
        deye_ctrl_status_t cs;
        deye_ctrl_get_status(&cs);
        uint8_t conf = cs.state == DEYE_ST_CONFIRMED ? EH_CONF_OK
                     : cs.state == DEYE_ST_FAILED || cs.owed ? EH_CONF_FAILED
                     : cs.state == DEYE_ST_WAITING || cs.state == DEYE_ST_WRITING ? EH_CONF_PENDING
                     : EH_CONF_UNKNOWN;
        /* The plan's order was refused this tick: THAT is the pair to record
         * ("plan, failed"), not the refusal next to whoever's order stands in
         * the inverter. act() clears the flag on every path where the plan
         * does not try (hand operation, pause, threshold). */
        if (s_st.refused) em_hist_set_order(EH_SRC_PLAN, EH_CONF_FAILED);
        else              em_hist_set_order(EH_SRC_OF_DEYE(cs.src), conf);
    }
    /* 2.6: the same for the BYD -- who asked the Fronius for what, and did
     * it read back (em_byd_order.h). The discharge block is ours while the
     * plan or the price threshold asks for it. */
    {
        fronius_storage_status_t fs;
        fronius_storage_get(&fs);
        uint8_t bsrc, bconf, bkind;
        em_byd_order(&fs, s_own_byd ? EH_BSRC_PLAN : s_thr_blk ? EH_BSRC_THRESHOLD : 0, &bsrc, &bconf, &bkind);
        em_hist_set_byd_order(bsrc, bconf, bkind);
    }
    em_hist_tick(now, &s);
}

/* -------------------------------- task --------------------------------- */

/* The feeds fetch over HTTPS and can each hold their task for more than a
 * minute (https_get waits for its turn and for memory). They used to run on
 * the manager's own task: for that long no SoC floor was watched, no Fronius
 * cycle ran, no time limit of the plan was looked at. Now they have a task of
 * their own and hand over finished results through their getters; em_task
 * only does LOCAL work, so its round time says something about the firmware
 * and nothing about the internet.
 * Without the second task (no memory at start) the fetches are SUSPENDED --
 * they never run on the control task again. What was fetched stays in use,
 * the state is shown (em_status_t.feeds_off, "Wer regelt gerade?", the
 * problems line) and the task is tried again every minute. */
static TaskHandle_t s_feed_task;
static int64_t       s_feed_try_ms;        /* uptime of the last attempt to create it */
#define FEED_RETRY_MS 60000
static void feeds_run(int64_t now)
{
    static EXT_RAM_BSS_ATTR em_cfg_t fc;
    em_cfg_get(&fc);
    price_feed_tick(now);
    pv_forecast_tick(now);
    load_weather_tick(now, &fc);
}

/* Uptime (ms) at which the feed task last finished a pass; 0 = no task. */
static volatile int64_t s_feed_beat_ms;

static void feed_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(TICK_MS));
        feeds_run((int64_t)time(NULL));
        s_feed_beat_ms = esp_timer_get_time() / 1000;
    }
}

static void feed_task_create(void)
{
    s_feed_try_ms = esp_timer_get_time() / 1000;
    if (xTaskCreatePinnedToCore(feed_task, "em_feeds", 8192, NULL, EM_FEED_PRIO, &s_feed_task, 0) != pdPASS) {
        s_feed_task = NULL;
        if (!s_feeds_off) {
            ESP_LOGE(TAG, "no task for the feeds -- fetches SUSPENDED, local control goes on (retry every minute)");
            ctl_log("Meldung", "Beginn: Internetabrufe ausgesetzt (keine Aufgabe f\xc3\xbcr die Abrufe, zu wenig Speicher)");
        }
        s_feeds_off = true;
        return;
    }
    s_feed_beat_ms = esp_timer_get_time() / 1000;
    if (s_feeds_off) {
        ESP_LOGW(TAG, "feed task created after all -- fetches resume");
        ctl_log("Meldung", "Entwarnung: Internetabrufe laufen wieder");
    }
    s_feeds_off = false;
}

bool em_mgr_feeds_suspended(void) { return s_feeds_off; }

/* ------------------------------ feed watchdog ----------------------------
 * The fetches can stop while their task exists:
 *  - the task hangs inside a request: no pass completes;
 *  - every request is postponed for lack of internal RAM (https_get). Build
 *    442 ran like that from 22.12. to 24.12.2026: no Tibber price and no
 *    new forecast for a whole day, the plan and the price rule worked on a
 *    two-day-old forecast, and nothing said so.
 * After FEED_WARN_MS either one is reported (problems line, "Wer regelt
 * gerade?", control log). After FEED_RESTART_MS the device restarts -- a
 * fresh heap ended the 2026-12-24 case -- but only while nothing is forced:
 * the Deye on Normal, no forced mode at the display, no BYD force, nothing
 * owed to the Fronius. Otherwise it waits for that. The reason survives the
 * restart in LP RAM and goes into the control log after it. */
#define FEED_WARN_MS    (20LL * 60 * 1000)
#define FEED_RESTART_MS (60LL * 60 * 1000)
#define FEED_WD_MAGIC   0x46454544u                    /* "FEED" */
typedef struct {
    uint32_t magic;
    char     why[100];
} feed_wd_t;
_Static_assert(sizeof(feed_wd_t) <= sizeof(g_keep_ram.wd), "feed_wd_t fits its keep area");
/* The keep area is only ever accessed through this type (a pointer, not a
 * cast in every expression: no strict-aliasing warning). */
static feed_wd_t *wd_keep(void) { return (feed_wd_t *)(void *)g_keep_ram.wd; }
#define s_wd_keep (*wd_keep())
static uint8_t s_feed_trouble;               /* 0 none, 1 hangs, 2 postponed (em task) */
static bool    s_feed_restart_held;          /* "restart waits" logged once            */

static void feed_watch(void)
{
    int64_t now_ms = esp_timer_get_time() / 1000;
    int64_t beat = s_feed_beat_ms, pp = https_postponed_since_ms(), since = 0;
    uint8_t t = 0;
    if (s_feed_task && beat && now_ms - beat >= FEED_WARN_MS)  { t = 1; since = beat; }
    else if (s_feed_task && pp && now_ms - pp >= FEED_WARN_MS) { t = 2; since = pp; }
    char txt[96] = "";
    if (t == 1)
        snprintf(txt, sizeof(txt), "Internetabrufe h\xc3\xa4ngen seit %lld min", (long long)((now_ms - since) / 60000));
    else if (t == 2)
        snprintf(txt, sizeof(txt), "Internetabrufe seit %lld min verschoben (zu wenig interner Speicher)",
                 (long long)((now_ms - since) / 60000));
    lock();
    snprintf(s_feed_trouble_txt, sizeof(s_feed_trouble_txt), "%s", txt);
    unlock();
    if (t != s_feed_trouble) {
        if (t) {
            ESP_LOGE(TAG, "feed watchdog: %s", t == 1 ? "the feed task hangs" : "every request is postponed");
            ctl_log("Meldung", "Beginn: %s \xe2\x80\x93 Preise und Prognosen veralten", txt);
        } else {
            ESP_LOGW(TAG, "feed watchdog: fetches run again");
            ctl_log("Meldung", "Entwarnung: Internetabrufe laufen wieder");
        }
        s_feed_trouble      = t;
        s_feed_restart_held = false;
    }
    if (!t || now_ms - since < FEED_RESTART_MS) return;

    static EXT_RAM_BSS_ATTR fronius_storage_status_t fs;
    deye_force_t df;
    deye_force_get(&df);
    fronius_storage_get(&fs);
    if (deye_ctrl_get_mode() != DEYE_MODE_NORMAL || df.mode != DEYE_FORCE_OFF || fs.forcing ||
        fronius_storage_owed()) {
        if (!s_feed_restart_held) {
            ESP_LOGW(TAG, "feed watchdog: restart waits until nothing is forced");
            ctl_log("Meldung", "Neustart wegen h\xc3\xa4ngender Internetabrufe wartet, bis kein Zwangsbetrieb mehr l\xc3\xa4uft");
            s_feed_restart_held = true;
        }
        return;
    }
    s_wd_keep.magic = FEED_WD_MAGIC;
    snprintf(s_wd_keep.why, sizeof(s_wd_keep.why), "%s", txt);
    ESP_LOGE(TAG, "feed watchdog: restarting (%s)", txt);
    ctl_log("Meldung", "Neustart: %s", txt);
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
}

/* After a restart by the watchdog: say so once. Clears the record. */
static void feed_watch_boot(void)
{
    if (s_wd_keep.magic != FEED_WD_MAGIC) return;
    s_wd_keep.why[sizeof(s_wd_keep.why) - 1] = '\0';
    ESP_LOGW(TAG, "restarted by the feed watchdog: %s", s_wd_keep.why);
    ctl_log("Meldung", "Neustart durch den Abruf-W\xc3\xa4" "chter (%s)", s_wd_keep.why);
    memset(&s_wd_keep, 0, sizeof(s_wd_keep));
}

bool em_mgr_feeds_trouble(char *out, size_t len)
{
    if (!out || !len) return false;
    if (!s_lock) { out[0] = '\0'; return false; }
    lock();
    snprintf(out, len, "%s", s_feed_trouble_txt);
    unlock();
    return out[0] != '\0';
}

/* The reserve is gone or not computed: nothing of it stays in the plan. */
static void rsv_void(uint8_t state)
{
    memset(s_rsv_mask, 0, sizeof(s_rsv_mask));
    memset(&s_rsv, 0, sizeof(s_rsv));
    s_rsv.state = state;
    s_rsv.first = s_rsv.last = -1;
    s_rsv_hold = false;
    lock();
    s_st.rsv_state = state; s_st.rsv_slots = 0; s_st.rsv_from = s_st.rsv_to = 0;
    s_st.rsv_soc_at = NAN; s_st.rsv_grid_kwh = 0; s_st.rsv_cost_ct = 0;
    memset(&s_st.rsv_win, 0, sizeof(s_st.rsv_win));
    unlock();
}

/* A reserve whose deadline has passed is void and is removed from the
 * settings -- in EVERY mode (B2): checked only while planning, a deadline
 * that passed with the manager off stayed stored and came back to life with
 * the next switch to automatic.
 * F18: "removed" is said only after the store has taken the write. Refused,
 * the state is "abgelaufen, Löschen ausstehend": reported ONCE (decision
 * log, em_status_t.rsv_del_pending, the problems line), tried again every
 * RSV_DEL_RETRY_MS, and the reserve stays void for the plan meanwhile
 * (plan_byd and rsv_exec judge the deadline themselves). The result of
 * em_cfg_rsv_clear() used to be ignored: the log said "removed" with every
 * round while the reserve was still stored.
 * Returns true when the settings or the plan have to be looked at again. */
static bool rsv_expire(const em_cfg_t *c, int64_t now)
{
    if (!em_cfg_rsv_expired(c, now)) {
        if (!s_rsv_del_pending) return false;
        /* Deleted or replaced by the operator in the meantime: THEIR save
         * went through, nothing is owed any more. */
        s_rsv_del_pending = false;
        ctl_log("Ladeplan", "Abgelaufene Reserve: ausstehendes L\xc3\xb6schen erledigt (Einstellung wurde ge\xc3\xa4ndert)");
        return true;
    }
    int64_t up = esp_timer_get_time() / 1000;
    if (s_rsv_del_pending && up - s_rsv_del_try_ms < RSV_DEL_RETRY_MS) return false;
    s_rsv_del_try_ms = up;
    if (em_cfg_rsv_clear() == ESP_OK) {
        rsv_void(EM_RSV_OFF);
        ctl_log("Ladeplan", s_rsv_del_pending ? "Abgelaufene Reserve mit Termin entfernt (L\xc3\xb6schen nachgeholt)"
                                              : "Reserve mit Termin abgelaufen und entfernt");
        s_rsv_del_pending = false;
        return true;
    }
    if (s_rsv_del_pending) return false;       /* still owed -- said when it began */
    s_rsv_del_pending = true;
    rsv_void(EM_RSV_EXPIRED);
    ESP_LOGW(TAG, "reserve expired, but deleting it from the settings failed -- tried again every minute");
    ctl_log("Ladeplan", "Reserve mit Termin abgelaufen, L\xc3\xb6schen ausstehend (Speichern fehlgeschlagen, "
            "wird wiederholt)");
    return true;
}

/* One round of the manager's LOCAL work (every TICK_MS or on a request). */
static void em_round(void)
{
    /* Counted at the TOP: n >= 2 means at least one whole local round
     * was completed (see em_mgr_started). */
    s_beat++;
    s_round_ms = esp_timer_get_time() / 1000;
    int64_t now = (int64_t)time(NULL);
    /* The operator's locks first and in every state -- also before the
     * clock is set: a lock "until lifted" must not lapse after a restart. */
    static EXT_RAM_BSS_ATTR em_cfg_t lc;
    em_cfg_get(&lc);
    bat_lock_tick(now, lc.byd_ctrl);
    if (!s_feed_task && s_round_ms - s_feed_try_ms >= FEED_RETRY_MS) feed_task_create();
    feed_watch();
    if (now < CLOCK_OK) {
        /* No clock yet (cold start, time server unreachable): what a
         * previous run left in the Fronius is still taken back, and the
         * operator's lock and charge cap are kept -- none of that needs
         * the time of day, and this Fronius has no revert timer that
         * would do it for us. Only new time-dependent plans wait. */
        fronius_storage_set_charge_cap(lc.byd_ctrl ? lc.byd_max_soc : 0);
        if (fronius_storage_owed()) fronius_storage_tick(now);
        return;
    }
    deye_force_tick(now);

    static EXT_RAM_BSS_ATTR em_cfg_t c;
    em_cfg_get(&c);
    lock(); s_st.mode = c.mode; unlock();
    /* F11: the price of THIS moment, determined before anything is recorded
     * with it -- not the previous round's (price_at). */
    float price_now = price_at(now);
    hist_tick(now, &c, price_now);
    bat_cost_tick(now, &c, price_now);
    em_savings_tick(now, &c);

    uint8_t req = s_req; s_req = 0;
    if (req & REQ_PRICES)   price_feed_request();
    if (req & REQ_FORECAST) pv_forecast_request();

    /* Feeds run in every mode: the page shows prices and the forecast
     * even with the manager off, and the profile keeps learning. They run
     * on their own task ONLY: without it nothing is fetched here -- this
     * task watches SoC floors and time limits and must not wait for the
     * internet (see s_feeds_off). */
    if (s_feed_task && (req & (REQ_PRICES | REQ_FORECAST))) xTaskNotifyGive(s_feed_task);
    load_profile_tick(now);
    em_cfg_get(&c);
    lock(); s_st.mode = c.mode; unlock();
    ctl_who_effect_tick();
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

    /* A reserve whose deadline has passed is void and removed -- in every
     * mode, and "removed" only once the store has taken it (rsv_expire). */
    if (rsv_expire(&c, now)) {
        em_cfg_get(&c);
        req |= REQ_PLAN;
    }

    if (c.mode == EM_MODE_OFF) {
        release_all("off");
        if (s_byd_chg_until) byd_grid_stop("Energiemanager aus");
        /* Nothing is planned in this mode: nothing of an earlier plan may
         * stand as if it were (the BYD's slots, the reserve's
         * "reachable"). The stored reserve itself stays, visible and
         * deletable (describe: rsv_stored) -- one past its deadline whose
         * deletion is still owed reads "expired", not "not computable". */
        rsv_void(em_cfg_rsv_expired(&c, now) ? EM_RSV_EXPIRED : c.rsv_on ? EM_RSV_NOCALC : EM_RSV_OFF);
        lock();
        s_plan.n = 0; s_byd_n = 0; s_common_ok = false; s_byd_alone = false;
        s_st.acting = false; s_st.paused = false; s_st.refused = false;
        snprintf(s_st.err, sizeof(s_st.err), "Energiemanager aus");
        unlock();
        s_last_plan_slot = -1;             /* back in a planning mode: plan at once */
        describe(now);
        return;
    }

    /* Replan at every new quarter hour, on request, and when a feed
     * brought new data. B3: the prices by the VERSION of the published
     * series -- its content can change under unchanged fetch stamps. */
    static EXT_RAM_BSS_ATTR pv_fc_t pv;
    pv_forecast_get(&pv);
    int64_t slot = em_slot_floor(now);
    if (slot != s_last_plan_slot || (req & REQ_PLAN) || s_plan_retry ||
        price_feed_rev() != s_price_rev_seen || pv.fetched != s_pv_seen) {
        plan_now(now, &c);
        s_last_plan_slot = slot;
        /* Planning takes seconds: act on the settings as they are now. */
        now = (int64_t)time(NULL);
        em_cfg_get(&c);
        if (c.mode == EM_MODE_OFF) return;        /* switched off meanwhile: the next pass releases */
    } else if (s_byd_retry) {
        plan_byd(now, &c, s_common_ok);           /* the BYD's SoC was missing: its part only */
    }
    act(now, &c);
    describe(now);
}

static void em_task(void *arg)
{
    (void)arg;
    load_profile_init();
    em_hist_init();
    bat_cost_init();
    bat_lock_init();
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(TICK_MS));
        em_round();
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
    /* Load what a previous run left in the Fronius before any task runs:
     * the OTA rollback check asks for it from the first second. */
    (void)fronius_storage_owed();
    if (!s_lock) {
        /* Without the mutex the task would crash on its first lock(). Leave it
         * unstarted: em_mgr_started() stays false and a firmware on probation
         * is not confirmed (ota.c). */
        ESP_LOGE(TAG, "no mutex -- energy manager NOT started");
        return;
    }
    feed_watch_boot();
    memset(&s_st, 0, sizeof(s_st));
    s_st.price_now_ct = s_st.ren_now_pct = s_st.solar_now_pct = s_st.wind_now_pct = NAN;
    s_st.pv_today_kwh = s_st.pv_tomorrow_kwh = s_st.deye_soc = NAN;
    /* IDF keeps at most five shutdown handlers; a sixth fails silently
     * unless the result is looked at. */
    if (esp_register_shutdown_handler(em_shutdown) != ESP_OK)
        ESP_LOGE(TAG, "no room for the shutdown handler: load profile and battery price are not saved on restart");
    if (xTaskCreatePinnedToCore(em_task, "energy_mgr", 8192, NULL, EM_TASK_PRIO, &s_task, 0) != pdPASS) {
        s_task = NULL;
        ESP_LOGE(TAG, "task not created -- energy manager NOT started");
        return;
    }
    feed_task_create();
}

/* Start check for the OTA probation: the mutex and the task exist, and the
 * task has been round its loop at least `min_ticks` times. The loop count
 * says nothing about prices, the clock or the inverter -- a missing time
 * server or a silent Deye must not look like a broken firmware. */
bool em_mgr_started(uint32_t min_ticks)
{
    return s_lock != NULL && s_task != NULL && s_beat >= min_ticks;
}

uint32_t em_mgr_round_age_s(void)
{
    if (!s_task || !s_beat) return UINT32_MAX;
    int64_t d = esp_timer_get_time() / 1000 - s_round_ms;
    return d < 0 ? 0 : (uint32_t)(d / 1000);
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

esp_err_t em_mgr_pause(uint32_t minutes)
{
    int64_t now = (int64_t)time(NULL);
    if (minutes == 0) {
        if (s_auto_pause_until) ctl_log("Bedienung", "Pause des automatischen Ladens aufgehoben");
        s_auto_pause_until = 0;
    } else {
        if (now < CLOCK_OK) return ESP_ERR_INVALID_STATE;
        if (minutes > EM_PAUSE_MAX_MIN) return ESP_ERR_INVALID_ARG;
        s_auto_pause_until = now + (int64_t)minutes * 60;
        ctl_log("Bedienung", "Automatisches Laden pausiert für %u min (Plan und Preisschwellen)", (unsigned)minutes);
    }
    if (s_task) xTaskNotifyGive(s_task);
    return ESP_OK;
}

/* The next hh:00 in the PLANT's time zone (the ESP's TZ), strictly in the
 * future. mktime() resolves the local wall clock, so a DST change in between
 * is covered. */
int64_t em_mgr_next_hour(int hour)
{
    time_t now = time(NULL);
    if ((int64_t)now < CLOCK_OK || hour < 0 || hour > 23) return 0;
    struct tm tm;
    localtime_r(&now, &tm);
    tm.tm_hour = hour; tm.tm_min = 0; tm.tm_sec = 0; tm.tm_isdst = -1;
    time_t t = mktime(&tm);
    if (t <= now) {
        tm.tm_mday += 1; tm.tm_hour = hour; tm.tm_min = 0; tm.tm_sec = 0; tm.tm_isdst = -1;
        t = mktime(&tm);
    }
    return t > now ? (int64_t)t : 0;
}

esp_err_t em_mgr_pause_to(int64_t until)
{
    int64_t now = (int64_t)time(NULL);
    if (now < CLOCK_OK) return ESP_ERR_INVALID_STATE;
    if (until <= now || until > now + (int64_t)EM_PAUSE_MAX_MIN * 60 + 3600) return ESP_ERR_INVALID_ARG;
    s_auto_pause_until = until;
    struct tm tm; time_t t = (time_t)until;
    localtime_r(&t, &tm);
    ctl_log("Bedienung", "Automatisches Laden pausiert bis %02d.%02d. %02d:%02d Uhr (Plan und Preisschwellen)",
            tm.tm_mday, tm.tm_mon + 1, tm.tm_hour, tm.tm_min);
    if (s_task) xTaskNotifyGive(s_task);
    return ESP_OK;
}

int64_t em_mgr_pause_until(void)
{
    int64_t u = s_auto_pause_until;
    return u > (int64_t)time(NULL) ? u : 0;
}

float em_byd_soc_now(void)
{
    modbus_tcp_status_t ts;
    modbus_tcp_get_status(&ts);
    /* B5: a fresh 0 % from the poll is THE value. Asking for "> 0" sent an
     * empty battery to the fallback below, which could answer with the
     * storage module's older, positive reading. */
    float soc = bat_soc_or_nan(ts.dev_count && ts.connected, ts.byd_soc);
    if (isfinite(soc)) return soc;
    /* ~400 bytes by now and called from the web, MQTT and LVGL tasks: heap,
     * not their stacks. */
    fronius_storage_status_t *fs = malloc(sizeof(*fs));
    if (!fs) return NAN;
    fronius_storage_get(fs);
    int64_t age = (int64_t)time(NULL) - fs->read_at;
    /* F04: only what the storage module itself calls a usable state of
     * charge (soc_valid), and only as a percentage -- soc_pct is the scaled
     * register as it came, 655.35 for "not implemented" (NAN by now). */
    soc = bat_soc_or_nan(fs->ok && fs->soc_valid && fs->read_at && age >= 0 && age <= 120, fs->soc_pct);
    free(fs);
    return soc;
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

bool em_mgr_rsv_preview(uint8_t soc, uint32_t until, em_rsv_out_t *out, int64_t *t0, em_rsv_win_t *win)
{
    if (!out || !s_lock) return false;
    static EXT_RAM_BSS_ATTR em_cfg_t pc;                /* httpd task only */
    static EXT_RAM_BSS_ATTR uint8_t pm[EM_MAX_SLOTS];
    em_cfg_get(&pc);
    int64_t now = (int64_t)time(NULL);
    /* Only on the inputs of the CURRENT plan round: with the manager off
     * nothing is gathered, and without prices there is nothing to compute
     * on -- then the answer is "not computable now", not a number from
     * inputs of hours ago. The Deye is not asked (B1). */
    if (pc.mode == EM_MODE_OFF || !s_common_ok || !s_in.n || now - s_in.t0 >= 2 * EM_SLOT_S) return false;
    em_rsv_in_t ri;
    /* s_in is rewritten by the manager's task while it plans; the numbers of
     * a preview taken in that moment are redone by the page's next poll. */
    rsv_fill(&ri, now, &pc, true, soc, until);
    if (!ri.n) return false;
    em_rsv_plan(&ri, pm, out);
    if (t0) *t0 = ri.t0;
    if (win) {
        memset(win, 0, sizeof(*win));
        win->n = em_rsv_windows(pm, ri.n, ri.t0, win->from, win->to, EM_RSV_WIN_MAX);
    }
    return true;
}
