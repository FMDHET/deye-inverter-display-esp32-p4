#include "harness.h"
#include "fakes.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>

/* The energy manager's own loop (energy_mgr.c, one round = em_round()) with
 * everything it talks to faked in this file: the two inverters, the feeds,
 * the settings, the clock. The reserve planner (em_rsv_plan) is the real one;
 * the Deye's planner is replaced by a table the test fills, so a test says
 * "charge in slots 0..3" instead of arranging prices until the optimiser
 * happens to agree.
 *
 * What is checked here are the findings of the review that live BETWEEN the
 * modules: the BYD's part of the plan without a Deye (B1), the reserve's
 * three states in every mode (B2), the replan on a new price version (B3),
 * a fresh 0 % SoC (B5), the retune by order number (A3), the stale refusal
 * (2.6) and the suspended feeds. */

#define MALLOC_CAP_SPIRAM (1u << 10)
#define MALLOC_CAP_8BIT   (1u << 2)
static void *heap_caps_malloc(size_t n, uint32_t caps) { (void)caps; return malloc(n); }

/* ---- the clock ---- */
static int64_t f_now;
static time_t  f_time(time_t *out) { if (out) *out = (time_t)f_now; return (time_t)f_now; }
#define time(x) f_time(x)

/* ---- tasks: the feed task can be made to fail ---- */
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
static bool f_feed_task_fails;
static int  f_feed_task_tries;
static BaseType_t f_task_create(void (*fn)(void *), const char *name, uint32_t stack, void *arg,
                                unsigned prio, TaskHandle_t *out, int core)
{
    (void)fn; (void)stack; (void)arg; (void)prio; (void)core;
    if (!strcmp(name, "em_feeds")) {
        f_feed_task_tries++;
        if (f_feed_task_fails) return pdFAIL;
    }
    if (out) *out = (TaskHandle_t)1;
    return pdPASS;
}
#define xTaskCreatePinnedToCore f_task_create

/* ---- the real reserve planner, the Deye's plan from a table ---- */
#define em_plan_compute real_em_plan_compute
#include "../main/em_planner.c"
#undef em_plan_compute

static uint8_t f_act[EM_MAX_SLOTS];
static float   f_kw[EM_MAX_SLOTS], f_soc_end[EM_MAX_SLOTS];
static int     f_plans;
static void em_plan_compute(const em_plan_in_t *in, em_plan_t *out, em_plan_work_t *w)
{
    memset(out, 0, sizeof(*out));
    out->t0 = in->t0;
    out->n  = in->n;
    for (int i = 0; i < in->n; i++) {
        out->s[i].act       = f_act[i];
        out->s[i].charge_kw = f_kw[i];
        out->s[i].soc_end   = f_soc_end[i];
        out->s[i].for_slot  = -1;
    }
    w->steps = 1; w->budget_hit = false;
    f_plans++;
}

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
#include "load_weather.h"
#include "em_savings.h"
#include "ctl_log.h"
#include "ctl_who.h"
#include "cJSON.h"

/* ---- settings ---- */
static em_cfg_t  f_cfg;
static int       f_rsv_cleared, f_rsv_clear_tries;
static esp_err_t f_rsv_clear_rc;                  /* the store refuses the write (F18) */
void em_cfg_get(em_cfg_t *out) { *out = f_cfg; }
esp_err_t em_cfg_set(const em_cfg_t *in, char *err, size_t n) { (void)err; (void)n; f_cfg = *in; return ESP_OK; }
esp_err_t em_cfg_rsv_clear(void)
{
    f_rsv_clear_tries++;
    if (f_rsv_clear_rc != ESP_OK) return f_rsv_clear_rc;      /* refused: nothing changed */
    f_cfg.rsv_on = 0; f_cfg.rsv_until = 0; f_rsv_cleared++;
    return ESP_OK;
}

/* ---- SLS import guard (second stage) ---- */
static uint8_t f_sls_a;
static bool    f_imp_floor;
uint8_t nvs_store_get_sls_a(void) { return f_sls_a; }
bool modbus_tcp_sls_import_at_floor(void) { return f_imp_floor; }

/* ---- feeds ---- */
static price_set_t f_ps;
static pv_fc_t     f_pv;
static uint32_t    f_rev;
static int         f_fetches, f_inputs;
void price_feed_get(price_set_t *out) { *out = f_ps; }
void price_feed_get_mix(grid_mix_t *out) { memset(out, 0, sizeof(*out)); }
uint32_t price_feed_rev(void) { return f_rev; }
void price_feed_request(void) {}
void price_feed_tick(int64_t now) { (void)now; f_fetches++; }
void pv_forecast_get(pv_fc_t *out) { *out = f_pv; }
void pv_forecast_request(void) {}
void pv_forecast_tick(int64_t now) { (void)now; f_fetches++; }
void load_weather_tick(int64_t now, const em_cfg_t *c) { (void)now; (void)c; f_fetches++; }
float load_weather_factor(int32_t day) { (void)day; return 1.0f; }
int32_t load_weather_day_key(int64_t t) { return (int32_t)(t / 86400); }
void load_profile_forecast(int64_t t0, uint16_t n, em_series_t *out)
{
    f_inputs++;                                   /* once per gathering of plan inputs */
    out->t0 = t0; out->n = n;
    for (int i = 0; i < EM_MAX_SLOTS; i++) out->v[i] = i < n ? 0.5f : NAN;
}
void load_profile_init(void) {}
void load_profile_tick(int64_t now) { (void)now; }
void load_profile_save_now(void) {}

/* ---- the Deye ---- */
static mb_deye_live_t     f_live;
static deye_ctrl_status_t f_cs;
static int       f_applies, f_releases, f_retunes;
static esp_err_t f_apply_rc, f_retune_rc;
static uint32_t  f_retune_seq;
static int       f_apply_w, f_apply_soc, f_retune_w, f_retune_soc;
static bool      f_retune_swaps;                  /* someone else's order arrives just before */
void modbus_rtu_get_deye_live(mb_deye_live_t *out) { *out = f_live; }
void modbus_rtu_get_eff_curve(mb_eff_curve_t *out) { memset(out, 0, sizeof(*out)); }
void modbus_rtu_get_hold_state(mb_hold_state_t *out) { memset(out, 0, sizeof(*out)); }
void modbus_rtu_get_served(mb_served_t *out) { memset(out, 0, sizeof(*out)); }
mb_grid_feed_t modbus_rtu_grid_feed_state(uint32_t *age) { if (age) *age = 0; return MB_GRID_FEED_FRESH; }
void modbus_rtu_set_hold(uint32_t s) { (void)s; }
bool em_loss_fit(const em_loss_bin_t *b, int n, bool dis, float out[3]) { (void)b; (void)n; (void)dis; (void)out; return false; }
deye_mode_t deye_ctrl_get_mode(void) { return f_cs.mode; }
uint32_t    deye_ctrl_get_seq(void) { return f_cs.seq; }
deye_src_t  deye_ctrl_get_source(void) { return (deye_src_t)f_cs.src; }
const char *deye_ctrl_src_name(deye_src_t s) { (void)s; return "jemand"; }
void deye_ctrl_get_status(deye_ctrl_status_t *out) { *out = f_cs; }
esp_err_t deye_ctrl_apply_auto_from(deye_src_t src, deye_mode_t mode, int w, int soc, uint32_t lim, uint32_t *seq)
{
    (void)lim;
    f_applies++;
    if (f_apply_rc != ESP_OK) return f_apply_rc;
    f_cs.mode = mode; f_cs.src = (uint8_t)src; f_cs.seq++; f_cs.state = DEYE_ST_CONFIRMED;
    f_apply_w = w; f_apply_soc = soc;
    if (seq) *seq = f_cs.seq;
    return ESP_OK;
}
esp_err_t deye_ctrl_release(uint32_t seq, deye_src_t src)
{
    (void)src;
    if (seq != f_cs.seq) return ESP_ERR_INVALID_STATE;
    f_releases++;
    f_cs.mode = DEYE_MODE_NORMAL; f_cs.src = DEYE_SRC_NONE; f_cs.seq++;
    return ESP_OK;
}
esp_err_t deye_ctrl_retune_charge_seq(uint32_t seq, int w, int soc)
{
    f_retunes++;
    f_retune_seq = seq;
    if (f_retune_swaps) { f_cs.seq++; f_cs.src = DEYE_SRC_WEB; }
    if (seq != f_cs.seq) return ESP_ERR_INVALID_STATE;
    if (f_retune_rc != ESP_OK) return f_retune_rc;
    f_retune_w = w; f_retune_soc = soc;
    return ESP_OK;
}
void deye_force_get(deye_force_t *out) { memset(out, 0, sizeof(*out)); }
void deye_force_tick(int64_t now) { (void)now; }
bool eff_sweep_running(void) { return false; }

/* ---- the Fronius / BYD ---- */
static modbus_tcp_status_t      f_ts;
static fronius_storage_status_t f_fs;
static int   f_starts, f_force_releases, f_block_on, f_block_off;
static bool  f_blocked;
static float f_start_soc;
void modbus_tcp_get_status(modbus_tcp_status_t *out) { *out = f_ts; }
void fronius_storage_get(fronius_storage_status_t *out) { *out = f_fs; }
void fronius_storage_tick(int64_t now) { (void)now; }
bool fronius_storage_owed(void) { return false; }
void fronius_storage_set_charge_cap(uint8_t p) { (void)p; }
static int f_force_stops;
void fronius_storage_force_stop(const char *why) { (void)why; f_force_stops++; }
static int f_reserve_w, f_reserves;
void modbus_tcp_sls_import_reserve(int w) { f_reserve_w = w; f_reserves++; }
esp_err_t fronius_storage_block_discharge(bool on, uint16_t s)
{
    (void)s;
    if (on) f_block_on++; else f_block_off++;
    f_blocked = on;
    return ESP_OK;
}
esp_err_t fronius_storage_force_start(fronius_force_t mode, uint16_t w, uint16_t minutes, float soc, int64_t now,
                                      fronius_src_t src, uint32_t *seq)
{
    (void)minutes; (void)now;
    f_starts++;
    f_start_soc = soc;
    f_fs.force = (uint8_t)mode; f_fs.force_w = w; f_fs.force_soc = soc; f_fs.force_src = (uint8_t)src;
    f_fs.forcing = true; f_fs.force_seq++;
    if (seq) *seq = f_fs.force_seq;
    return ESP_OK;
}
bool fronius_storage_force_release(uint32_t seq, const char *why)
{
    (void)why;
    if (!seq || seq != f_fs.force_seq || f_fs.force == FRONIUS_FORCE_OFF) return false;
    f_force_releases++;
    f_fs.force = FRONIUS_FORCE_OFF; f_fs.forcing = false;
    return true;
}

/* ---- the rest ---- */
static uint8_t     f_h_src, f_h_conf;
static eh_sample_t f_h;
esp_err_t em_hist_init(void) { return ESP_OK; }
void em_hist_set_order(uint8_t src, uint8_t conf) { f_h_src = src; f_h_conf = conf; }
void em_hist_set_byd_order(uint8_t s, uint8_t c, uint8_t k) { (void)s; (void)c; (void)k; }
void em_hist_tick(int64_t now, const eh_sample_t *s) { (void)now; f_h = *s; }
void bat_cost_init(void) {}
static float f_bc_p = -1;                     /* the price bat_cost_tick was given (F11) */
void bat_cost_tick(int64_t now, const em_cfg_t *c, float p) { (void)now; (void)c; f_bc_p = p; }
void bat_cost_get(bat_cost_status_t *out) { memset(out, 0, sizeof(*out)); }
void bat_cost_save_now(void) {}
void bat_lock_init(void) {}
void bat_lock_tick(int64_t now, bool a) { (void)now; (void)a; }
void em_savings_tick(int64_t now, const em_cfg_t *c) { (void)now; (void)c; }
static char f_log[2048];
void ctl_log(const char *src, const char *fmt, ...)
{
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    size_t o = strlen(f_log);
    snprintf(f_log + o, sizeof(f_log) - o, "[%s] %s\n", src, line);
}
static uint8_t f_fx_byd;
static uint32_t f_fx_byd_since = 600;
void    ctl_who_effect_tick(void) {}
uint8_t ctl_who_effect(uint32_t *s, float *w) { (void)s; (void)w; return CTL_FX_NONE; }
uint8_t ctl_who_effect_byd(uint32_t *s, float *w) { if (s) *s = f_fx_byd_since; if (w) *w = 5000.0f; return f_fx_byd; }
void cJSON_InitHooks(cJSON_Hooks *h) { (void)h; }

#include "../main/energy_mgr.c"

/* ------------------------------------------------------------------------ */

#define T0 1798156800LL                 /* a quarter hour, 2026-12-25 00:00 UTC */

static em_status_t st;
static em_plan_t   plan;

static void prices(float ct)
{
    memset(&f_ps, 0, sizeof(f_ps));
    f_ps.total.t0 = f_ps.energy.t0 = T0;
    f_ps.total.n = f_ps.energy.n = 96;
    for (int i = 0; i < EM_MAX_SLOTS; i++) f_ps.total.v[i] = f_ps.energy.v[i] = i < 96 ? ct : NAN;
    f_ps.known = 96;
    f_ps.fetched = T0 - 3600;
    snprintf(f_ps.src, sizeof(f_ps.src), "tibber");
}

/* A manager that has never run, a plant in working order, mode AUTO. */
static void fresh(void)
{
    f_now = T0 + 60;
    fake_now_us = 1000000;
    memset(&f_cfg, 0, sizeof(f_cfg));
    f_cfg.mode = EM_MODE_AUTO; f_cfg.deye_kwh = 20; f_cfg.byd_kwh = 10; f_cfg.byd_ctrl = 1;
    f_cfg.byd_grid_w = 2000; f_cfg.soc_min_pct = 15; f_cfg.soc_max_pct = 95; f_cfg.charge_kw = 6;
    prices(30.0f);
    memset(&f_pv, 0, sizeof(f_pv));
    for (int i = 0; i < EM_MAX_SLOTS; i++) f_pv.total_kw.v[i] = NAN;
    f_rev = 1;
    memset(&f_live, 0, sizeof(f_live));
    f_live.valid = f_live.online = true; f_live.bat_soc = 50; f_live.bat_soc_ok = true;
    memset(&f_cs, 0, sizeof(f_cs));
    f_cs.seq = 100;
    memset(&f_ts, 0, sizeof(f_ts));
    f_ts.dev_count = f_ts.connected = 1;
    f_ts.byd_soc = 40; f_ts.byd_w = 0; f_ts.pv_w = 0; f_ts.house_w = 500; f_ts.grid_w = 500;
    f_ts.deye_w = f_ts.deye_soc = NAN;
    memset(&f_fs, 0, sizeof(f_fs));
    f_fs.force_seq = 500;
    memset(f_act, 0, sizeof(f_act)); memset(f_kw, 0, sizeof(f_kw)); memset(f_soc_end, 0, sizeof(f_soc_end));
    f_plans = f_inputs = f_fetches = f_rsv_cleared = f_rsv_clear_tries = 0;
    f_rsv_clear_rc = ESP_OK;
    f_applies = f_releases = f_retunes = 0;
    f_apply_rc = f_retune_rc = ESP_OK; f_retune_swaps = false;
    f_starts = f_force_releases = f_block_on = f_block_off = 0; f_blocked = false;
    f_h_src = f_h_conf = 0; f_fx_byd = CTL_FX_NONE; f_fx_byd_since = 600;
    f_log[0] = '\0';
    f_feed_task_fails = false; f_feed_task_tries = 0;

    /* energy_mgr.c's own state */
    s_task = NULL; s_feed_task = NULL; s_feeds_off = false; s_feed_try_ms = 0;
    s_beat = 0; s_req = 0;
    s_own_charge = s_own_hold = s_own_byd = false; s_own_seq = 0; s_own_w = s_own_soc = 0; s_block_end = 0;
    s_paused_until = 0; s_auto_pause_until = 0; s_last_plan_slot = -1; s_pv_seen = 0; s_price_rev_seen = 0;
    s_common_ok = s_byd_alone = s_plan_retry = s_byd_retry = false;
    memset(s_byd_block, 0, sizeof(s_byd_block)); memset(s_byd_chg, 0, sizeof(s_byd_chg));
    memset(s_rsv_mask, 0, sizeof(s_rsv_mask)); memset(&s_rsv, 0, sizeof(s_rsv));
    s_byd_n = 0; s_byd_t0 = 0; s_byd_chg_want = false; s_byd_chg_until = 0; s_byd_seq = s_thr_byd_seq = 0;
    s_rsv_hold = false; s_thr_deye = false; s_thr_byd_until = 0; s_thr_blk = false;
    s_rsv_del_pending = false; s_rsv_del_try_ms = 0;
    s_feed_beat_ms = 0; s_feed_trouble = 0; s_feed_trouble_txt[0] = '\0'; s_feed_restart_held = false;
    s_thr_fc = false; fake_https_postponed_ms = 0;
    s_sls_byd_hold = 0; f_sls_a = 0; f_imp_floor = false;
    s_byd_wrong_hold = 0; s_byd_wrong_n = 0; s_byd_wrong_last = 0;
    f_force_stops = 0; f_reserve_w = 0; f_reserves = 0;
    fake_grid_fresh = false; fake_grid_phases_fresh = false;
    s_thr_full[0] = s_thr_full[1] = false; s_thr_deye_off_until = 0; s_thr_deye_at = 0;
    memset(&s_plan, 0, sizeof(s_plan)); memset(&s_in, 0, sizeof(s_in));
    em_mgr_start();
}

static void round_at(int64_t now)
{
    f_now = now;
    fake_time_advance_ms(10000);
    em_round();
    em_mgr_get_status(&st);
    em_mgr_get_plan(&plan);
}

/* A reserve "80 % in six hours" with the first twelve quarter hours cheap:
 * it charges from now on (9 slots at 2 kW for 4 kWh and losses). */
static void reserve_charging_now(void)
{
    for (int i = 0; i < 12; i++) f_ps.total.v[i] = 10.0f;
    f_cfg.rsv_on = 1; f_cfg.rsv_soc = 80; f_cfg.rsv_until = (uint32_t)(T0 + 6 * 3600);
}

/* --------------------------- the suspended feeds ------------------------- */

static void test_without_the_feed_task_nothing_is_fetched_here(void)
{
    f_feed_task_fails = true;
    fresh();                                       /* em_mgr_start(): the task is refused */
    f_feed_task_fails = true;
    s_feed_task = NULL; s_feeds_off = false;
    feed_task_create();
    CHECK(em_mgr_feeds_suspended());
    CHECK(em_mgr_started(0));                      /* the manager itself runs */
    f_fetches = 0;
    em_mgr_request("all");                         /* even on request: not on this task */
    for (int i = 0; i < 5; i++) round_at(T0 + 60 + i * 10);
    CHECK_I(f_fetches, 0);
    CHECK(st.feeds_off);
    CHECK(st.problem);
    CHECK(strstr(st.problems, "Internetabrufe ausgesetzt") != NULL);
    CHECK(strstr(f_log, "Internetabrufe ausgesetzt") != NULL);
    /* local supervision goes on: rounds are counted, the plan is made */
    CHECK(em_mgr_started(5));
    CHECK_I(plan.n, 96);
    CHECK(f_plans >= 1);

    /* tried again every minute, not every round (five rounds = 50 s so far) */
    CHECK_I(f_feed_task_tries, 2);                 /* the start and the call above */
    round_at(T0 + 120);                            /* 60 s after the last attempt */
    CHECK_I(f_feed_task_tries, 3);
    for (int i = 0; i < 5; i++) round_at(T0 + 130 + i * 10);
    CHECK_I(f_feed_task_tries, 3);
    CHECK(st.feeds_off);
    /* memory is back: the task is created, the state ends */
    f_feed_task_fails = false;
    fake_time_advance_ms(FEED_RETRY_MS);
    round_at(T0 + 200);
    CHECK(!em_mgr_feeds_suspended());
    CHECK(!st.feeds_off);
    CHECK(strstr(f_log, "Internetabrufe laufen wieder") != NULL);
    CHECK_I(f_fetches, 0);                         /* still never on the control task */
}

/* ------------------------------ B1 --------------------------------------- */

/* The Prüffall: a valid deadline with charging due soon; at the change of
 * the quarter hour only the Deye drops out. Fronius, BYD SoC and prices stay. */
static void test_byd_reserve_survives_a_silent_deye(void)
{
    fresh();
    reserve_charging_now();
    round_at(T0 + 60);
    CHECK_I(plan.n, 96);
    CHECK_I(st.rsv_state, EM_RSV_OK);
    CHECK_I(f_starts, 1);                          /* the BYD charges for the reserve */
    CHECK_F(f_start_soc, 80, 0.01);
    CHECK_I(st.rsv_exec, EM_RSV_X_CHARGE);
    CHECK(f_blocked);                              /* 40 % <= the floor of 80 %: held */
    CHECK(!st.byd_plan_alone);

    /* the next quarter hour: the Deye does not answer */
    f_live.online = false;
    f_block_off = 0;
    round_at(T0 + 900 + 10);
    CHECK_I(plan.n, 0);                            /* the Deye's plan is empty ...       */
    CHECK(strcmp(st.err, "Deye antwortet nicht") == 0);
    CHECK(!st.acting);
    CHECK_I(st.rsv_state, EM_RSV_OK);              /* ... the reserve is computed anew   */
    CHECK(st.rsv_slots > 0);
    CHECK_I(f_force_releases, 0);                  /* the running charge window stays    */
    CHECK(f_fs.force == FRONIUS_FORCE_CHARGE);
    CHECK_I(st.rsv_exec, EM_RSV_X_CHARGE);
    CHECK_I(f_block_off, 0);                       /* the discharge block is not lifted  */
    CHECK(f_blocked);
    CHECK(st.byd_plan_alone);
    CHECK(strstr(st.why, "BYD-Plan") != NULL);
    CHECK(st.rsv_stored);

    /* ... and for many ticks more: tried again every round, nothing flaps */
    for (int i = 1; i < 30; i++) round_at(T0 + 900 + 10 + i * 10);
    CHECK_I(f_force_releases, 0);
    CHECK_I(f_block_off, 0);
    /* (the window may be EXTENDED by a restart as the slot runs out -- the
     * SoC does not rise in this fake -- but it is never ended) */
    CHECK(f_starts >= 1 && f_starts <= 2);
    CHECK(f_fs.force == FRONIUS_FORCE_CHARGE);
    CHECK_I(f_plans, 1);                           /* no Deye plan was computed meanwhile */

    /* a preview does not need the Deye either */
    em_rsv_out_t r; int64_t t0 = 0; em_rsv_win_t w;
    CHECK(em_mgr_rsv_preview(70, (uint32_t)(T0 + 5 * 3600), &r, &t0, &w));
    CHECK_I(r.state, EM_RSV_OK);
    CHECK(w.n >= 1);

    /* the Deye is back: its plan returns at the next tick, not in 15 min */
    f_live.online = true;
    round_at(T0 + 900 + 400);
    CHECK_I(plan.n, 95);
    CHECK(!st.byd_plan_alone);
    CHECK_I(f_force_releases, 0);
}

/* The BYD plan's discharge block (keep the energy for the dear hours) is
 * the plan's own as well: no Deye plan, the block stays. */
static void test_byd_discharge_block_survives_a_silent_deye(void)
{
    fresh();
    f_cfg.byd_plan = 1; f_cfg.byd_reserve_pct = 10;
    f_ts.byd_soc = 20;                             /* 1 kWh above the reserve */
    for (int i = 40; i < 60; i++) f_ps.total.v[i] = 60.0f;   /* the dear evening */
    round_at(T0 + 60);
    CHECK(st.byd_plan_on);
    CHECK(st.byd_hold_now);                        /* cheap now: kept for later */
    CHECK(f_blocked);
    f_live.valid = false;                          /* the Deye is gone */
    f_block_off = 0;
    for (int i = 0; i < 10; i++) round_at(T0 + 900 + i * 10);
    CHECK_I(plan.n, 0);
    CHECK(st.byd_hold_now);
    CHECK(f_blocked);
    CHECK_I(f_block_off, 0);
}

/* A value the BYD really needs is missing: "not computable", never the last
 * "reachable". The stored reserve stays visible. */
static void test_reserve_says_not_computable_when_its_inputs_are_missing(void)
{
    fresh();
    reserve_charging_now();
    round_at(T0 + 60);
    CHECK_I(st.rsv_state, EM_RSV_OK);
    CHECK_I(f_starts, 1);

    /* the prices are gone (nothing to plan on for either battery) */
    f_ps.total.n = 0;
    f_rev++;
    round_at(T0 + 70);
    CHECK_I(st.rsv_state, EM_RSV_NOCALC);
    CHECK_I(st.rsv_slots, 0);
    CHECK_I(st.rsv_win.n, 0);
    CHECK(st.rsv_stored);                          /* still there, still deletable */
    CHECK_I(st.rsv_soc, 80);
    CHECK(st.rsv_until == (int64_t)f_cfg.rsv_until);
    CHECK_I(f_force_releases, 1);                  /* without a plan its charge ends */
    em_rsv_out_t r; int64_t t0;
    CHECK(!em_mgr_rsv_preview(80, f_cfg.rsv_until, &r, &t0, NULL));
    CHECK(strstr(f_log, "nicht berechenbar") != NULL);

    /* prices back, but the BYD's SoC is unknown: NODATA, and its part is
     * tried again with every tick without a new Deye plan */
    prices(30.0f);
    reserve_charging_now();
    f_rev++;
    f_ts.byd_soc = NAN;
    round_at(T0 + 80);
    CHECK_I(st.rsv_state, EM_RSV_NODATA);
    int plans = f_plans;
    f_ts.byd_soc = 40;
    round_at(T0 + 90);
    CHECK_I(st.rsv_state, EM_RSV_OK);
    CHECK_I(f_plans, plans);                       /* the BYD's part alone */
}

/* ------------------------------ B2 --------------------------------------- */

static void test_reserve_stored_computed_executed_are_three_states(void)
{
    /* a fresh start in mode "Aus": the stored reserve is there */
    fresh();
    reserve_charging_now();
    f_cfg.mode = EM_MODE_OFF;
    round_at(T0 + 60);
    CHECK(st.rsv_stored);
    CHECK_I(st.rsv_soc, 80);
    CHECK(st.rsv_until == (int64_t)f_cfg.rsv_until);
    CHECK_I(st.rsv_state, EM_RSV_NOCALC);          /* nothing is computed in this mode */
    CHECK_I(st.rsv_exec, EM_RSV_X_OFF);
    CHECK_I(f_starts, 0);
    em_rsv_out_t r; int64_t t0;
    CHECK(!em_mgr_rsv_preview(80, f_cfg.rsv_until, &r, &t0, NULL));

    /* "Nur planen": computed, and said to be not executed */
    f_cfg.mode = EM_MODE_SHADOW;
    round_at(T0 + 70);
    CHECK(st.rsv_stored);
    CHECK_I(st.rsv_state, EM_RSV_OK);
    CHECK_I(st.rsv_exec, EM_RSV_X_PLAN);
    CHECK_I(f_starts, 0);
    CHECK(!f_blocked);

    /* automatic: executed */
    f_cfg.mode = EM_MODE_AUTO;
    round_at(T0 + 80);
    CHECK_I(st.rsv_exec, EM_RSV_X_CHARGE);
    CHECK_I(f_starts, 1);

    /* paused by the operator */
    CHECK(em_mgr_pause(30) == ESP_OK);
    round_at(T0 + 90);
    CHECK_I(st.rsv_exec, EM_RSV_X_PAUSED);
    CHECK_I(st.rsv_state, EM_RSV_OK);
    CHECK(st.rsv_stored);
    em_mgr_pause(0);

    /* the BYD may not be controlled any more */
    f_cfg.byd_ctrl = 0;
    round_at(T0 + 100);
    CHECK(st.rsv_stored);
    CHECK_I(st.rsv_exec, EM_RSV_X_NOCTRL);

    /* back to "Aus": the earlier "reachable" does not stand */
    f_cfg.byd_ctrl = 1; f_cfg.mode = EM_MODE_OFF;
    round_at(T0 + 110);
    CHECK_I(st.rsv_state, EM_RSV_NOCALC);
    CHECK_I(st.rsv_exec, EM_RSV_X_OFF);
    CHECK_I(st.rsv_slots, 0);
    CHECK(!st.byd_chg_now);

    /* deleted in "Aus": gone at the next tick */
    f_cfg.rsv_on = 0; f_cfg.rsv_until = 0;
    round_at(T0 + 120);
    CHECK(!st.rsv_stored);
    CHECK_I(st.rsv_exec, EM_RSV_X_NONE);
    CHECK_I(st.rsv_state, EM_RSV_OFF);
}

static void test_reserve_expires_in_every_mode(void)
{
    static const uint8_t modes[] = { EM_MODE_OFF, EM_MODE_SHADOW, EM_MODE_AUTO };
    for (int m = 0; m < 3; m++) {
        fresh();
        reserve_charging_now();
        f_cfg.mode = modes[m];
        round_at(T0 + 60);
        CHECK(st.rsv_stored);
        CHECK_I(f_rsv_cleared, 0);
        round_at((int64_t)f_cfg.rsv_until - 5);
        CHECK(st.rsv_stored);
        CHECK_I(f_rsv_cleared, 0);
        round_at(T0 + 6 * 3600 + 1);               /* the deadline has passed */
        CHECK_I(f_rsv_cleared, 1);
        CHECK(!st.rsv_stored);
        CHECK_I(st.rsv_state, EM_RSV_OFF);
        /* a later switch to automatic does not bring it back */
        f_cfg.mode = EM_MODE_AUTO;
        round_at(T0 + 6 * 3600 + 20);
        CHECK(!st.rsv_stored);
        CHECK(st.rsv_until == 0);
    }
}

static void test_two_cheap_windows_are_two_windows(void)
{
    fresh();
    f_cfg.mode = EM_MODE_SHADOW;
    f_ts.byd_soc = 60;                             /* 2 kWh to 80 %: five quarter hours */
    f_ps.total.v[2] = f_ps.total.v[3] = 5.0f;
    f_ps.total.v[10] = f_ps.total.v[11] = f_ps.total.v[12] = 6.0f;
    f_cfg.rsv_on = 1; f_cfg.rsv_soc = 80; f_cfg.rsv_until = (uint32_t)(T0 + 6 * 3600);
    round_at(T0 + 60);
    CHECK_I(st.rsv_state, EM_RSV_OK);
    CHECK_I(st.rsv_slots, 5);
    CHECK_I(st.rsv_win.n, 2);
    CHECK(st.rsv_win.from[0] == T0 + 2 * 900);
    CHECK(st.rsv_win.to[0]   == T0 + 4 * 900);
    CHECK(st.rsv_win.from[1] == T0 + 10 * 900);
    CHECK(st.rsv_win.to[1]   == T0 + 13 * 900);
    /* the old pair spans both -- which is why it must not be shown as one window */
    CHECK(st.rsv_from == T0 + 2 * 900);
    CHECK(st.rsv_to   == T0 + 13 * 900);
    em_rsv_out_t r; int64_t t0; em_rsv_win_t w;
    CHECK(em_mgr_rsv_preview(80, f_cfg.rsv_until, &r, &t0, &w));
    CHECK_I(w.n, 2);
    CHECK(w.from[1] == T0 + 10 * 900);
}

/* ------------------------------ B3 --------------------------------------- */

static void test_a_new_price_version_replans_at_once(void)
{
    fresh();
    round_at(T0 + 60);
    CHECK_I(f_inputs, 1);
    for (int i = 1; i < 6; i++) round_at(T0 + 60 + i * 10);
    CHECK_I(f_inputs, 1);                          /* same quarter hour, nothing new */

    /* Energy-Charts fills in tomorrow: the content changes, Tibber's stamp
     * and the forecast's stay as they are */
    f_ps.total.n = f_ps.energy.n = 192;
    for (int i = 96; i < 192; i++) f_ps.total.v[i] = f_ps.energy.v[i] = 25.0f;
    f_ps.known = 192;
    round_at(T0 + 130);
    CHECK_I(f_inputs, 1);                          /* (the stamps alone say nothing) */
    f_rev++;
    round_at(T0 + 140);
    CHECK_I(f_inputs, 2);
    CHECK_I(plan.n, 192);                          /* the plan reaches into tomorrow now */
    round_at(T0 + 150);
    CHECK_I(f_inputs, 2);                          /* once */
}

/* ------------------------------ B5 --------------------------------------- */

static void test_soc_5_then_0_then_outage(void)
{
    fresh();
    f_cfg.mode = EM_MODE_SHADOW;
    f_cfg.byd_plan = 1; f_cfg.byd_reserve_pct = 0;
    f_cfg.rsv_on = 1; f_cfg.rsv_soc = 20; f_cfg.rsv_until = (uint32_t)(T0 + 6 * 3600);
    /* the storage module's own copy: an OLDER, positive reading, still "fresh" */
    f_fs.ok = true; f_fs.soc_valid = true; f_fs.soc_pct = 37.0f; f_fs.read_at = T0;

    /* 5 % */
    f_ts.byd_soc = 5.0f;
    round_at(T0 + 60); round_at(T0 + 70);
    CHECK_F(em_byd_soc_now(), 5.0, 1e-6);
    CHECK_F(f_h.byd_soc, 5.0, 1e-6);
    CHECK_I(st.rsv_state, EM_RSV_OK);
    CHECK_F(bat_soc_or_nan(true, 5.0f), 5.0, 1e-6);
    uint16_t slots5 = st.rsv_slots;
    CHECK(!s_byd_retry);
    {
        /* the BYD plan keeps the 0.5 kWh for later */
        int kept = 0;
        for (int i = 0; i < s_byd_n; i++) kept += s_byd_block[i];
        CHECK(kept > 0);
    }

    /* a fresh 0 %: a value -- not unknown, and not the fallback's 37 % */
    f_ts.byd_soc = 0.0f;
    em_mgr_request("plan");
    round_at(T0 + 80); round_at(T0 + 90);
    CHECK_F(em_byd_soc_now(), 0.0, 1e-6);
    CHECK_F(f_h.byd_soc, 0.0, 1e-6);
    CHECK(!isnan(f_h.byd_soc));
    CHECK_I(st.rsv_state, EM_RSV_OK);              /* planned from 0 %, not "no data" */
    CHECK(st.rsv_slots > slots5);                  /* ... and from 0, not from 37 */
    CHECK(st.byd_plan_on);
    CHECK(isfinite(bat_soc_or_nan(true, 0.0f)));
    /* the BYD plan ran on the empty battery (nothing to keep, so nothing is
     * blocked) -- it did not wait for a value as it does for an unknown SoC */
    CHECK(!s_byd_retry);

    /* a real outage: unknown everywhere */
    f_ts.byd_soc = NAN;
    f_fs.read_at = T0 - 3600;                      /* the copy is old now */
    em_mgr_request("plan");
    round_at(T0 + 100); round_at(T0 + 110);
    CHECK(isnan(em_byd_soc_now()));
    CHECK(isnan(f_h.byd_soc));
    CHECK_I(st.rsv_state, EM_RSV_NODATA);
    CHECK(s_byd_retry);                            /* waits for the value */
    CHECK(isnan(bat_soc_or_nan(true, NAN)));
    CHECK(isnan(bat_soc_or_nan(false, 0.0f)));     /* not connected: unknown whatever the number */
    {
        int kept = 0;
        for (int i = 0; i < s_byd_n; i++) kept += s_byd_block[i];
        CHECK_I(kept, 0);                          /* no BYD plan without its SoC */
    }

    /* the poll has no value, the storage module a fresh one: that is used */
    f_fs.read_at = T0 + 100;
    f_now = T0 + 120;
    CHECK_F(em_byd_soc_now(), 37.0, 1e-6);
    /* disconnected with a stale 0 in the struct: not a value */
    f_ts.connected = 0; f_ts.byd_soc = 0.0f; f_fs.read_at = 0;
    CHECK(isnan(em_byd_soc_now()));
}

/* ------------------------------ A3 --------------------------------------- */

static void charge_block(float kw, float soc)
{
    for (int i = 0; i < 4; i++) { f_act[i] = EM_ACT_CHARGE; f_kw[i] = kw; f_soc_end[i] = soc; }
}

/* ------------------------------ F04 -------------------------------------- */

/* 0 % and 100 % are states of charge; 101 and the 65535 of a register that
 * reads "not implemented" are not. The Deye answers in both cases -- the
 * plan is made from a value only, the status shows a value only, and the
 * BYD's part goes on beside a Deye whose SoC is unknown. */
static void test_deye_soc_must_be_a_percentage_for_the_plan(void)
{
    static const struct { float soc; bool known; } T[] = {
        { 0.0f, true }, { 100.0f, true }, { 101.0f, false }, { 65535.0f, false }, { -1.0f, false }, { NAN, false },
    };
    for (unsigned k = 0; k < sizeof(T) / sizeof(T[0]); k++) {
        fresh();
        reserve_charging_now();                        /* something of the BYD's to keep going */
        f_live.bat_soc = T[k].soc;
        round_at(T0 + 60);
        if (T[k].known) {
            CHECK_I(plan.n, 96);
            CHECK_I(f_plans, 1);
            CHECK_F(s_in.soc_pct, T[k].soc, 0);        /* as measured, not moved */
            CHECK_F(st.deye_soc, T[k].soc, 0);
            CHECK(st.err[0] == '\0');
            CHECK(!st.byd_plan_alone);
            continue;
        }
        CHECK_I(plan.n, 0);                            /* no plan from a number that is no SoC */
        CHECK_I(f_plans, 0);                           /* the planner was not even asked        */
        CHECK(strstr(st.err, "Ladestand des Deye") != NULL);
        CHECK(isnan(st.deye_soc));
        CHECK(!st.acting);
        CHECK(st.byd_plan_alone);                      /* the BYD's part runs on its own inputs */
        CHECK_I(st.rsv_state, EM_RSV_OK);
        CHECK_I(f_starts, 1);
        CHECK(s_plan_retry);
        /* the value is back: planned at the next tick, not in a quarter hour */
        f_live.bat_soc = 55.0f;
        round_at(T0 + 70);
        CHECK_I(plan.n, 96);
        CHECK_I(f_plans, 1);
        CHECK_F(s_in.soc_pct, 55.0, 0);
        CHECK_F(st.deye_soc, 55.0, 0);
        CHECK_I(f_force_releases, 0);                  /* the BYD's charge was never interrupted */
    }

    /* A charge of the plan that runs when the SoC turns into nonsense: at
     * the next replan there is no plan to carry out, so it is given back --
     * not continued on a guess -- and comes again with the value. */
    fresh();
    charge_block(6.0f, 90.0f);
    round_at(T0 + 60);
    CHECK_I(f_applies, 1);
    f_live.bat_soc = 65535.0f;
    em_mgr_request("plan");
    round_at(T0 + 70);
    CHECK_I(plan.n, 0);
    CHECK_I(f_releases, 1);
    CHECK(!st.acting);
    f_live.bat_soc = 50.0f;
    round_at(T0 + 80);
    CHECK_I(f_applies, 2);
    CHECK(st.acting);
}

/* "Charge below X ct" compares the SoC with its target: 65535 "%" is not
 * "target reached", it is no reading. Unknown starts nothing and ends
 * nothing. */
static void test_price_threshold_needs_a_real_soc(void)
{
    fresh();
    f_cfg.mode = EM_MODE_OFF;                          /* the threshold works in every mode */
    f_cfg.thr_on[EM_THR_DEYE] = 1; f_cfg.thr_ct[EM_THR_DEYE] = 40.0f;
    f_cfg.thr_w[EM_THR_DEYE] = 3000; f_cfg.thr_soc[EM_THR_DEYE] = 80;
    f_live.bat_soc = 65535.0f;
    round_at(T0 + 60);
    CHECK_I(f_applies, 0);                             /* nothing is started on it ...   */
    CHECK(!st.thr_full[EM_THR_DEYE]);                  /* ... and it is not "full"       */
    f_live.bat_soc = 101.0f;
    round_at(T0 + 70);
    CHECK_I(f_applies, 0);
    CHECK(!st.thr_full[EM_THR_DEYE]);
    /* a real 0 %: it charges */
    f_live.bat_soc = 0.0f;
    round_at(T0 + 80);
    CHECK_I(f_applies, 1);
    CHECK(st.thr_active[EM_THR_DEYE]);
    /* the register turns into nonsense while it charges: the charge goes on
     * (the inverter holds its own target), it is not ended as "reached" */
    f_live.bat_soc = 65535.0f;
    for (int i = 0; i < 6; i++) round_at(T0 + 90 + i * 10);
    CHECK_I(f_releases, 0);
    CHECK(st.thr_active[EM_THR_DEYE]);
    CHECK(!st.thr_full[EM_THR_DEYE]);
    /* a real 100 %: the target is reached */
    f_live.bat_soc = 100.0f;
    round_at(T0 + 160);
    CHECK_I(f_releases, 1);
    CHECK(!st.thr_active[EM_THR_DEYE]);
    CHECK(st.thr_full[EM_THR_DEYE]);
}

static void test_byd_soc_must_be_a_percentage(void)
{
    static const float bad[] = { 101.0f, 65535.0f, 655.35f, -3.0f };
    for (unsigned k = 0; k < sizeof(bad) / sizeof(bad[0]); k++) {
        fresh();
        f_cfg.mode = EM_MODE_SHADOW;
        f_cfg.byd_plan = 1; f_cfg.byd_grid = 1; f_cfg.byd_reserve_pct = 10;
        f_cfg.rsv_on = 1; f_cfg.rsv_soc = 80; f_cfg.rsv_until = (uint32_t)(T0 + 6 * 3600);
        for (int i = 40; i < 60; i++) f_ps.total.v[i] = 60.0f;   /* a dear evening worth keeping energy for */
        /* the storage module's copy holds the same nonsense, fresh, and says so */
        f_fs.ok = true; f_fs.soc_valid = false; f_fs.soc_pct = bad[k]; f_fs.read_at = T0 + 50;
        f_ts.byd_soc = bad[k];
        round_at(T0 + 60);
        CHECK(isnan(em_byd_soc_now()));
        CHECK_I(st.rsv_state, EM_RSV_NODATA);          /* not "held already at 100 %" */
        CHECK_I(st.rsv_slots, 0);
        CHECK(isnan(st.byd_chg_need));                 /* no grid charge computed from it */
        CHECK(!st.byd_chg_now);
        CHECK(s_byd_retry);                            /* waits for a value */
        int kept = 0;
        for (int i = 0; i < s_byd_n; i++) kept += s_byd_block[i];
        CHECK_I(kept, 0);                              /* no "energy above the reserve" from it */
        round_at(T0 + 70);
        CHECK(isnan(f_h.byd_soc));                     /* a gap in the history, not 65535 % */
        /* its flag alone does not make the number a percentage either */
        f_fs.soc_valid = true;
        CHECK(isnan(em_byd_soc_now()));
    }

    /* 100 % and 0 % are values */
    fresh();
    f_cfg.mode = EM_MODE_SHADOW;
    f_cfg.rsv_on = 1; f_cfg.rsv_soc = 80; f_cfg.rsv_until = (uint32_t)(T0 + 6 * 3600);
    f_ts.byd_soc = 100.0f;
    round_at(T0 + 60);
    CHECK_F(em_byd_soc_now(), 100.0, 0);
    CHECK_I(st.rsv_state, EM_RSV_OK);
    CHECK_I(st.rsv_slots, 0);                          /* held already -- because it IS full */
    f_ts.byd_soc = 0.0f;
    em_mgr_request("plan");
    round_at(T0 + 70);
    CHECK_F(em_byd_soc_now(), 0.0, 0);
    CHECK_I(st.rsv_state, EM_RSV_OK);
    CHECK(st.rsv_slots > 0);

    /* The poll has nothing; the storage module's copy counts only with its
     * own "this is a state of charge". */
    f_ts.byd_soc = NAN;
    f_fs.ok = true; f_fs.soc_pct = 37.0f; f_fs.read_at = f_now - 10; f_fs.soc_valid = false;
    CHECK(isnan(em_byd_soc_now()));
    f_fs.soc_valid = true;
    CHECK_F(em_byd_soc_now(), 37.0, 1e-6);
}

/* ------------------------------ F18 -------------------------------------- */

static int count_log(const char *what)
{
    int n = 0;
    for (const char *p = f_log; (p = strstr(p, what)) != NULL; p += strlen(what)) n++;
    return n;
}

/* The Prüffall: the store rejects the write when the reserve expires. It is
 * NOT reported as removed; "abgelaufen, Löschen ausstehend" is said once,
 * the deletion is tried again later, and only a save that went through is
 * confirmed. The reserve is void for the plan all the while. */
static void test_expired_reserve_is_removed_only_when_the_store_took_it(void)
{
    static const uint8_t modes[] = { EM_MODE_AUTO, EM_MODE_SHADOW, EM_MODE_OFF };
    for (int m = 0; m < 3; m++) {
        bool autom = modes[m] == EM_MODE_AUTO;
        fresh();
        reserve_charging_now();
        f_cfg.mode = modes[m];
        round_at(T0 + 60);
        CHECK(st.rsv_stored);
        CHECK(!st.rsv_del_pending);
        CHECK_I(f_starts, autom ? 1 : 0);              /* in AUTO the BYD charges for it */

        /* the deadline passes -- and the store refuses the write */
        f_rsv_clear_rc = ESP_FAIL;
        f_log[0] = '\0';
        int64_t t = T0 + 6 * 3600 + 1;
        round_at(t);
        CHECK_I(f_rsv_clear_tries, 1);
        CHECK_I(f_rsv_cleared, 0);
        CHECK(st.rsv_stored);                          /* it IS still stored ...            */
        CHECK(st.rsv_del_pending);                     /* ... and that is what is reported  */
        CHECK_I(st.rsv_state, EM_RSV_EXPIRED);
        CHECK_I(st.rsv_exec, EM_RSV_X_EXPIRED);
        CHECK_I(st.rsv_slots, 0);
        CHECK_I(st.rsv_win.n, 0);
        CHECK_I(count_log("abgelaufen, L\xc3\xb6schen ausstehend"), 1);
        CHECK_I(count_log("entfernt"), 0);             /* nothing was removed, nothing says so */
        CHECK(st.problem);
        CHECK(strstr(st.problems, "L\xc3\xb6schen ausstehend") != NULL);
        if (autom) {
            CHECK_I(f_force_releases, 1);              /* void for the plan: its charge ends */
            CHECK(!f_blocked);                         /* ... and its floor                 */
        }

        /* five minutes on: said ONCE, tried again once a minute, never "removed" */
        for (int i = 1; i <= 30; i++) round_at(t + i * 10);
        CHECK_I(count_log("L\xc3\xb6schen ausstehend"), 1);
        CHECK_I(count_log("entfernt"), 0);
        CHECK_I(count_log("Reserve"), 1);              /* no other line about it either */
        CHECK_I(f_rsv_clear_tries, 6);                 /* 1 + one a minute, not one a round */
        CHECK(st.rsv_del_pending && st.rsv_stored);
        CHECK_I(st.rsv_state, EM_RSV_EXPIRED);
        CHECK_I(f_starts, autom ? 1 : 0);              /* never charged for again */
        CHECK_I(s_rsv_hold, false);

        /* the store takes the write: removed, and only now confirmed */
        f_rsv_clear_rc = ESP_OK;
        for (int i = 31; i <= 36; i++) round_at(t + i * 10);
        CHECK_I(f_rsv_cleared, 1);
        CHECK_I(f_rsv_clear_tries, 7);
        CHECK(!st.rsv_stored);
        CHECK(!st.rsv_del_pending);
        CHECK_I(st.rsv_state, EM_RSV_OFF);
        CHECK_I(st.rsv_exec, EM_RSV_X_NONE);
        CHECK(st.rsv_until == 0);
        CHECK_I(count_log("entfernt"), 1);
        CHECK(strstr(st.problems, "L\xc3\xb6schen ausstehend") == NULL);
        for (int i = 37; i <= 50; i++) round_at(t + i * 10);
        CHECK_I(f_rsv_clear_tries, 7);                 /* done: nothing more is tried or said */
        CHECK_I(count_log("entfernt"), 1);
        CHECK_I(count_log("Reserve"), 2);              /* "ausstehend" once, "entfernt" once */
    }

    /* The write goes through at once: one line, "removed", as before. */
    fresh();
    reserve_charging_now();
    round_at(T0 + 60);
    f_log[0] = '\0';
    round_at(T0 + 6 * 3600 + 1);
    CHECK_I(count_log("Reserve mit Termin abgelaufen und entfernt"), 1);
    CHECK_I(count_log("ausstehend"), 0);
    CHECK(!st.rsv_del_pending && !st.rsv_stored);

    /* While the deletion is owed the operator deletes it at the page (their
     * save goes through): nothing is owed any more, said once. */
    fresh();
    reserve_charging_now();
    round_at(T0 + 60);
    f_rsv_clear_rc = ESP_FAIL;
    f_log[0] = '\0';
    round_at(T0 + 6 * 3600 + 1);
    CHECK(st.rsv_del_pending);
    f_cfg.rsv_on = 0; f_cfg.rsv_until = 0;
    round_at(T0 + 6 * 3600 + 11);
    CHECK(!st.rsv_del_pending);
    CHECK(!st.rsv_stored);
    CHECK_I(count_log("ausstehendes L\xc3\xb6schen erledigt"), 1);
    CHECK_I(f_rsv_clear_tries, 1);
    round_at(T0 + 6 * 3600 + 21);
    CHECK_I(count_log("ausstehendes L\xc3\xb6schen erledigt"), 1);

    /* ... or replaces it by a new one: that one is planned, the old debt is gone */
    fresh();
    reserve_charging_now();
    round_at(T0 + 60);
    f_rsv_clear_rc = ESP_FAIL;
    round_at(T0 + 6 * 3600 + 1);
    CHECK(st.rsv_del_pending);
    f_cfg.rsv_until = (uint32_t)(T0 + 12 * 3600);
    round_at(T0 + 6 * 3600 + 11);
    CHECK(!st.rsv_del_pending);
    CHECK(st.rsv_stored);
    CHECK_I(st.rsv_state, EM_RSV_OK);
    CHECK_I(f_rsv_clear_tries, 1);
}

static void test_retune_goes_by_the_order_number_and_is_retried(void)
{
    fresh();
    charge_block(6.0f, 90.0f);
    round_at(T0 + 60);
    CHECK_I(f_applies, 1);
    CHECK_I(f_apply_w, 6000); CHECK_I(f_apply_soc, 90);
    uint32_t ours = f_cs.seq;
    CHECK_I(st.deye_run_w, 6000); CHECK_I(st.deye_run_soc, 90);

    /* the same block, new set-points -- and deye_ctrl does not take them */
    charge_block(3.0f, 60.0f);
    em_mgr_request("plan");
    f_retune_rc = ESP_FAIL;
    round_at(T0 + 70);
    CHECK_I(f_retunes, 1);
    CHECK_I(f_retune_seq, ours);                   /* by OUR order's number */
    CHECK_I(f_applies, 1);                         /* not a new order, the window does not restart */
    CHECK_I(st.deye_run_w, 6000);                  /* not taken over: nothing was accepted */
    CHECK_I(st.deye_run_soc, 90);

    /* no further command from anyone: the next tick offers them again */
    f_retune_rc = ESP_OK;
    round_at(T0 + 80);
    CHECK_I(f_retunes, 2);
    CHECK_I(f_retune_w, 3000); CHECK_I(f_retune_soc, 60);
    CHECK_I(st.deye_run_w, 3000); CHECK_I(st.deye_run_soc, 60);
    round_at(T0 + 90);
    CHECK_I(f_retunes, 2);                         /* settled */
}

static void test_retune_never_reaches_someone_elses_order(void)
{
    fresh();
    charge_block(6.0f, 90.0f);
    round_at(T0 + 60);
    uint32_t ours = f_cs.seq;
    charge_block(3.0f, 60.0f);
    em_mgr_request("plan");
    /* between the takeover check and the retune another charge replaces ours */
    f_retune_swaps = true;
    f_retune_w = f_retune_soc = -1;
    round_at(T0 + 70);
    CHECK_I(f_retunes, 1);
    CHECK_I(f_retune_seq, ours);
    CHECK_I(f_retune_w, -1);                       /* the other order kept its set-points */
    CHECK_I(st.deye_run_w, 6000);
    f_retune_swaps = false;
    /* the next tick sees the takeover and steps back */
    round_at(T0 + 80);
    CHECK(st.paused);
    CHECK_I(f_retunes, 1);
    CHECK_I(f_releases, 0);                        /* never released what is not ours */
}

/* ------------------------------ 2.6 -------------------------------------- */

static void test_a_refusal_does_not_outlive_the_switch_to_manual(void)
{
    fresh();
    charge_block(6.0f, 90.0f);
    f_apply_rc = ESP_ERR_INVALID_STATE;            /* the plan's order is refused */
    round_at(T0 + 60);
    CHECK(st.refused);
    CHECK(!st.acting);
    round_at(T0 + 70);                             /* the record of that tick */
    CHECK_I(f_h_src, EH_SRC_PLAN);                 /* the pair: plan, failed */
    CHECK_I(f_h_conf, EH_CONF_FAILED);

    /* the operator takes over at the web page: confirmed by the inverter */
    f_cs.mode = DEYE_MODE_FORCE_DISCHARGE; f_cs.src = DEYE_SRC_WEB; f_cs.seq++;
    f_cs.state = DEYE_ST_CONFIRMED;
    round_at(T0 + 80);                             /* act() sees hand operation */
    CHECK(!st.refused);
    CHECK(st.paused);
    round_at(T0 + 90);
    CHECK_I(f_h_src, EH_SRC_WEB);
    CHECK_I(f_h_conf, EH_CONF_OK);                 /* not the plan's old refusal */

    /* the same for a pause and for "Nur planen" */
    fresh();
    charge_block(6.0f, 90.0f);
    f_apply_rc = ESP_ERR_INVALID_STATE;
    round_at(T0 + 60);
    CHECK(st.refused);
    CHECK(em_mgr_pause(30) == ESP_OK);
    round_at(T0 + 70);
    CHECK(!st.refused);
    em_mgr_pause(0);
    round_at(T0 + 80);
    CHECK(st.refused);                             /* tried again, refused again */
    f_cfg.mode = EM_MODE_SHADOW;
    round_at(T0 + 90);
    CHECK(!st.refused);
    round_at(T0 + 100);
    CHECK_I(f_h_conf, EH_CONF_UNKNOWN);            /* nobody's order: nothing failed */
}

/* ---------------------- the BYD against its order ------------------------ */

static void test_byd_direction_alert_is_passed_on(void)
{
    fresh();
    round_at(T0 + 60);
    CHECK(!st.alert_dir_byd);
    f_fx_byd = CTL_FX_WRONG;
    round_at(T0 + 70);
    CHECK(st.alert_dir_byd);
    CHECK(!st.alert_dir);
    CHECK(strstr(f_log, "Beginn: BYD-Akku arbeitet gegen den Auftrag") != NULL);
    f_fx_byd = CTL_FX_OK;
    round_at(T0 + 80);
    CHECK(!st.alert_dir_byd);
    CHECK(strstr(f_log, "Entwarnung: BYD-Akku arbeitet gegen den Auftrag") != NULL);
}

/* F11: history and battery cost get the price of NOW -- in a price gap that
 * is NAN, not the last quarter hour's price carried over. */
static void test_f11_price_of_now(void)
{
    fresh();
    round_at(T0 + 890);                                    /* 30 ct everywhere */
    CHECK_F(f_h.price_ct, 30.0, 1e-6); CHECK_F(f_bc_p, 30.0, 1e-6);
    f_ps.total.v[1] = NAN;                                 /* no price 00:15-00:30 */
    f_ps.total.v[2] = 10.0f;
    round_at(T0 + 905);                                    /* first round of the gap */
    CHECK(isnan(f_h.price_ct)); CHECK(isnan(f_bc_p));
    round_at(T0 + 915);
    CHECK(isnan(f_h.price_ct)); CHECK(isnan(f_bc_p));
    round_at(T0 + 1805);
    CHECK_F(f_h.price_ct, 10.0, 1e-6); CHECK_F(f_bc_p, 10.0, 1e-6);
}

/* F04: a SoC the RTU reader flags as not measured (bat_soc_ok false) is
 * unknown even when the number in bat_soc looks like a percentage -- it is
 * then an older value. */
static void test_deye_soc_needs_its_flag(void)
{
    fresh();
    f_live.bat_soc = 55.0f; f_live.bat_soc_ok = false;
    round_at(T0 + 60);
    CHECK_I(plan.n, 0);
    CHECK(isnan(st.deye_soc));
    round_at(T0 + 70);
    CHECK(isnan(f_h.deye_soc));                            /* a gap in the history too */
    f_live.bat_soc_ok = true;
    round_at(T0 + 80);
    CHECK_I(plan.n, 96);
    CHECK_F(s_in.soc_pct, 55.0, 0);
    CHECK_F(st.deye_soc, 55.0, 0);
}

/* ------------------- 2026-12-24: stale prices, stuck feeds ------------------ */

/* The price rule charges at a REAL price only: a forecast neither starts a
 * charge nor keeps one going. */
static void test_price_threshold_needs_a_real_price(void)
{
    fresh();
    f_cfg.mode = EM_MODE_OFF;
    f_cfg.thr_on[EM_THR_DEYE] = 1; f_cfg.thr_ct[EM_THR_DEYE] = 40.0f;
    f_cfg.thr_w[EM_THR_DEYE] = 3000; f_cfg.thr_soc[EM_THR_DEYE] = 80;
    f_ps.known = 0;                                    /* 30 ct, but only forecast */
    round_at(T0 + 60);
    CHECK_I(f_applies, 0);
    CHECK(!st.thr_active[EM_THR_DEYE]);
    f_ps.known = 96;                                   /* the auction's price: it charges */
    round_at(T0 + 70);
    CHECK_I(f_applies, 1);
    CHECK(st.thr_active[EM_THR_DEYE]);
    f_ps.known = 0;                                    /* forecast again: the charge ends */
    round_at(T0 + 80);
    CHECK_I(f_releases, 1);
    CHECK(!st.thr_active[EM_THR_DEYE]);
    CHECK(strstr(f_log, "Prognose") != NULL);
}

/* The plan ends where the real prices end once the forecast is older than
 * 12 h; a fresh forecast is planned with. */
static void test_stale_forecast_is_not_planned_with(void)
{
    fresh();
    f_ps.known = 8;                                    /* two hours real ... */
    f_ps.fc_fetched = T0 - 13 * 3600;                  /* ... the rest a 13 h old forecast */
    f_rev++;
    round_at(T0 + 60);
    CHECK(plan.n > 0);
    CHECK(plan.n <= 8);
    fresh();
    f_ps.known = 8;
    f_ps.fc_fetched = T0 - 3600;                       /* fresh: planned with */
    f_rev++;
    round_at(T0 + 60);
    CHECK(plan.n > 8);
}

/* The feeds stop (a hang, or every request postponed): reported after
 * 20 min, a restart after an hour -- not while something is forced. */
static void test_feed_watchdog(void)
{
    char tr[96];
    fresh();
    *fake_restart_count() = 0;
    round_at(T0 + 60);
    CHECK(!em_mgr_feeds_trouble(tr, sizeof(tr)));
    /* every request postponed; the task itself goes round */
    fake_https_postponed_ms = fake_now_us / 1000;
    for (int i = 0; i < 21; i++) {
        fake_time_advance_ms(60000);
        s_feed_beat_ms = fake_now_us / 1000;
        round_at(T0 + 120 + i * 60);
    }
    CHECK(em_mgr_feeds_trouble(tr, sizeof(tr)));
    CHECK(strstr(tr, "verschoben") != NULL);
    CHECK(strstr(st.problems, "verschoben") != NULL);
    CHECK_I(*fake_restart_count(), 0);
    /* an hour, but a BYD force runs: it waits */
    f_fs.forcing = true;
    for (int i = 0; i < 41; i++) {
        fake_time_advance_ms(60000);
        s_feed_beat_ms = fake_now_us / 1000;
        round_at(T0 + 1500 + i * 60);
    }
    CHECK_I(*fake_restart_count(), 0);
    f_fs.forcing = false;
    round_at(T0 + 4000);
    CHECK_I(*fake_restart_count(), 1);
    CHECK(strstr(s_wd_keep.why, "verschoben") != NULL);
    /* back: the warning goes, and the next start says why it restarted */
    fake_https_postponed_ms = 0;
    s_feed_beat_ms = fake_now_us / 1000;
    round_at(T0 + 4010);
    CHECK(!em_mgr_feeds_trouble(tr, sizeof(tr)));
    feed_watch_boot();
    CHECK(strstr(f_log, "Abruf-W") != NULL);
    CHECK(s_wd_keep.magic == 0);

    /* the task itself hangs: no pass for 20 min */
    fresh();
    *fake_restart_count() = 0;
    fake_https_postponed_ms = 0;
    round_at(T0 + 60);
    fake_time_advance_ms(21 * 60000);
    round_at(T0 + 1400);
    CHECK(em_mgr_feeds_trouble(tr, sizeof(tr)));
    CHECK(strstr(tr, "h\xc3\xa4ngen") != NULL);
    *fake_restart_count() = 0;
}

/* 2026-12-24: car 11 kW + both batteries from the grid tripped the 35 A SLS.
 * Once the Deye cannot give more (at its floor, or not charging), the BYD's
 * grid charge of ours ends and none starts for 15 min. */
static void test_sls_guard_takes_the_byd_charge(void)
{
    fresh();
    f_cfg.mode = EM_MODE_OFF;
    f_cfg.thr_on[EM_THR_BYD] = 1; f_cfg.thr_ct[EM_THR_BYD] = 40.0f;
    f_cfg.thr_w[EM_THR_BYD] = 3000; f_cfg.thr_soc[EM_THR_BYD] = 100;
    f_sls_a = 35;
    fake_grid_phases_fresh = true; fake_grid_fresh = true;
    fake_grid_phases[0] = fake_grid_phases[1] = fake_grid_phases[2] = 5000.0f;   /* 21.7 A */
    round_at(T0 + 60);
    CHECK_I(f_starts, 1);                              /* the price rule charges the BYD */
    CHECK(s_thr_byd_until != 0);
    fake_grid_phases[1] = 9200.0f;                     /* L2 at 40 A, the Deye not charging */
    round_at(T0 + 70);
    CHECK_I(f_force_releases, 0);                      /* one round is not yet enough */
    round_at(T0 + 80);
    CHECK_I(f_force_releases, 1);
    CHECK(s_thr_byd_until == 0);
    CHECK(strstr(f_log, "SLS-Schutz") != NULL);
    fake_grid_phases[1] = 5000.0f;                     /* back under: no restart for 15 min */
    for (int i = 0; i < 10; i++) round_at(T0 + 90 + i * 10);
    CHECK_I(f_starts, 1);
    round_at(T0 + 80 + SLS_BYD_HOLD_S + 10);
    CHECK_I(f_starts, 2);
    /* the Deye can still give: the first stage acts, the BYD stays */
    fresh();
    f_cfg.mode = EM_MODE_OFF;
    f_cfg.thr_on[EM_THR_BYD] = 1; f_cfg.thr_ct[EM_THR_BYD] = 40.0f;
    f_cfg.thr_w[EM_THR_BYD] = 3000; f_cfg.thr_soc[EM_THR_BYD] = 100;
    f_sls_a = 35; fake_grid_phases_fresh = true;
    fake_grid_phases[0] = fake_grid_phases[1] = fake_grid_phases[2] = 5000.0f;
    f_cs.mode = DEYE_MODE_FORCE_CHARGE;
    round_at(T0 + 50);                                 /* it starts while there is room */
    CHECK_I(f_starts, 1);
    fake_grid_phases[0] = fake_grid_phases[1] = fake_grid_phases[2] = 9200.0f;
    for (int i = 0; i < 4; i++) round_at(T0 + 60 + i * 10);
    CHECK_I(f_force_releases, 0);
    f_imp_floor = true;                                /* ... until it is at its floor */
    for (int i = 0; i < 2; i++) round_at(T0 + 100 + i * 10);
    CHECK_I(f_force_releases, 1);
}

static void test_byd_against_the_order_is_retried_once_then_given_up(void)
{
    fresh();
    f_cfg.mode = EM_MODE_OFF;
    f_cfg.thr_on[EM_THR_BYD] = 1; f_cfg.thr_ct[EM_THR_BYD] = 40.0f;
    f_cfg.thr_w[EM_THR_BYD] = 3000; f_cfg.thr_soc[EM_THR_BYD] = 100;
    round_at(T0 + 60);
    CHECK_I(f_starts, 1);
    f_fx_byd = CTL_FX_WRONG; f_fx_byd_since = 30;      /* not yet 2 min */
    round_at(T0 + 70);
    CHECK_I(f_force_releases, 0);
    f_fx_byd_since = 130;
    round_at(T0 + 80);
    CHECK_I(f_force_releases, 1);                      /* withdrawn ... */
    CHECK(strstr(f_log, "neu gesetzt") != NULL);
    f_fx_byd = CTL_FX_OK;
    round_at(T0 + 100);
    CHECK_I(f_starts, 1);                              /* ... the pause ... */
    round_at(T0 + 80 + BYD_WRONG_RETRY_S + 10);
    CHECK_I(f_starts, 2);                              /* ... and set again once */
    f_fx_byd = CTL_FX_WRONG;
    round_at(T0 + 400);
    CHECK_I(f_force_releases, 2);                      /* again: given up for an hour */
    CHECK(strstr(f_log, "60 min Pause") != NULL);
    f_fx_byd = CTL_FX_OK;
    for (int i = 0; i < 10; i++) round_at(T0 + 500 + i * 60);
    CHECK_I(f_starts, 2);
    round_at(T0 + 400 + BYD_WRONG_GIVEUP_S + 10);
    CHECK_I(f_starts, 3);
}

static void test_byd_charge_starts_only_with_room_at_the_connection(void)
{
    fresh();
    f_cfg.mode = EM_MODE_OFF;
    f_cfg.thr_on[EM_THR_BYD] = 1; f_cfg.thr_ct[EM_THR_BYD] = 40.0f;
    f_cfg.thr_w[EM_THR_BYD] = 3000; f_cfg.thr_soc[EM_THR_BYD] = 100;
    f_sls_a = 35;                                      /* limit 7245 W a phase */
    fake_grid_phases_fresh = false; fake_grid_fresh = false;
    round_at(T0 + 60);
    CHECK_I(f_starts, 0);                              /* no meter value: no start */
    fake_grid_phases_fresh = true; fake_grid_fresh = true;
    fake_grid_phases[0] = fake_grid_phases[1] = fake_grid_phases[2] = 6500.0f;   /* 1335 W free */
    round_at(T0 + 70);
    CHECK_I(f_starts, 0);                              /* 3 kW do not fit */
    CHECK_I(f_reserves, 0);                            /* nobody who could give */
    f_cs.mode = DEYE_MODE_FORCE_CHARGE;                /* the Deye charges: it is asked to make room */
    round_at(T0 + 80);
    CHECK_I(f_starts, 0);
    CHECK_I(f_reserve_w, 3000);
    fake_grid_phases[0] = fake_grid_phases[1] = fake_grid_phases[2] = 5500.0f;   /* it did */
    round_at(T0 + 90);
    CHECK_I(f_starts, 1);
    /* the meter falls silent while it charges: two rounds, then it ends */
    fake_grid_phases_fresh = false; fake_grid_fresh = false;
    round_at(T0 + 100);
    CHECK_I(f_force_releases, 0);
    round_at(T0 + 110);
    CHECK_I(f_force_releases, 1);
    CHECK(strstr(f_log, "Kein frischer") != NULL);
    round_at(T0 + 120);
    CHECK_I(f_starts, 1);                              /* and no new one without it */
}

static void test_sls_guard_ends_a_byd_charge_by_hand(void)
{
    fresh();
    f_cfg.mode = EM_MODE_OFF;
    f_sls_a = 35; fake_grid_phases_fresh = true; fake_grid_fresh = true;
    fake_grid_phases[0] = fake_grid_phases[1] = fake_grid_phases[2] = 9200.0f;
    f_fs.force = FRONIUS_FORCE_CHARGE; f_fs.force_seq = 77;      /* not ours */
    round_at(T0 + 60);
    CHECK_I(f_force_stops, 0);
    round_at(T0 + 70);
    CHECK_I(f_force_stops, 1);
}

int main(void)
{
    RUN(test_without_the_feed_task_nothing_is_fetched_here);
    RUN(test_byd_reserve_survives_a_silent_deye);
    RUN(test_byd_discharge_block_survives_a_silent_deye);
    RUN(test_reserve_says_not_computable_when_its_inputs_are_missing);
    RUN(test_reserve_stored_computed_executed_are_three_states);
    RUN(test_reserve_expires_in_every_mode);
    RUN(test_two_cheap_windows_are_two_windows);
    RUN(test_a_new_price_version_replans_at_once);
    RUN(test_soc_5_then_0_then_outage);
    RUN(test_retune_goes_by_the_order_number_and_is_retried);
    RUN(test_retune_never_reaches_someone_elses_order);
    RUN(test_a_refusal_does_not_outlive_the_switch_to_manual);
    RUN(test_byd_direction_alert_is_passed_on);
    RUN(test_deye_soc_must_be_a_percentage_for_the_plan);
    RUN(test_price_threshold_needs_a_real_soc);
    RUN(test_byd_soc_must_be_a_percentage);
    RUN(test_expired_reserve_is_removed_only_when_the_store_took_it);
    RUN(test_f11_price_of_now);
    RUN(test_deye_soc_needs_its_flag);
    RUN(test_price_threshold_needs_a_real_price);
    RUN(test_stale_forecast_is_not_planned_with);
    RUN(test_feed_watchdog);
    RUN(test_sls_guard_takes_the_byd_charge);
    RUN(test_byd_against_the_order_is_retried_once_then_given_up);
    RUN(test_byd_charge_starts_only_with_room_at_the_connection);
    RUN(test_sls_guard_ends_a_byd_charge_by_hand);
    return t_report("energy_mgr");
}
