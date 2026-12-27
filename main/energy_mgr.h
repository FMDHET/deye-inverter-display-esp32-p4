#pragma once

/* The energy manager: one task that drives the feeds (prices, PV forecast,
 * load profile, Fronius storage), plans the Deye battery every quarter hour
 * (em_planner) and -- in EM_MODE_AUTO only -- carries the plan out:
 *
 *   CHARGE  deye_ctrl_apply_auto(): forced charge at the planned power, the
 *           target SoC written into the inverter, the window as long as the
 *           planned block (the inverter stops on its own at the target, and
 *           deye_ctrl ends the mode at the window's end even if we stall).
 *   HOLD    modbus_rtu_set_hold(): the meter emulation keeps the Deye from
 *           discharging; renewed every tick, expires on its own.
 *   NORMAL  whatever we set is released.
 *   BYD     while CHARGE or HOLD, and only if the user allowed it (byd_ctrl),
 *           the Fronius battery's discharge is blocked (self-reverting).
 *
 * The user always wins: a mode or power set from the display, MQTT or the
 * workbench pauses the automation until the end of the current block. A
 * running efficiency sweep pauses it too. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "em_types.h"
#include "em_planner.h"

#define EM_RUN_NONE 0     /* nothing of ours (or the operator's forced mode) */
#define EM_RUN_PLAN 1     /* the plan's charge (Deye) / grid charge (BYD) */
#define EM_RUN_THR  2     /* the operator's price threshold               */

/* The one-off reserve has three states of its own, each told apart:
 *   stored     rsv_stored / rsv_soc / rsv_until -- what the settings hold, in
 *              every mode (the delete button follows this one);
 *   computed   rsv_state (EM_RSV_*, em_planner.h) -- reachable or not, or
 *              EM_RSV_NODATA / EM_RSV_NOCALC when that cannot be said now;
 *   executed   rsv_exec, below -- what the automation does about it. */
#define EM_RSV_X_NONE     0   /* no reserve stored                           */
#define EM_RSV_X_OFF      1   /* manager off: neither computed nor executed  */
#define EM_RSV_X_PLAN     2   /* "plan only": computed, NOT executed         */
#define EM_RSV_X_NOCTRL   3   /* the BYD may not be controlled: not executed */
#define EM_RSV_X_PAUSED   4   /* automatic charging is paused                */
#define EM_RSV_X_WAIT     5   /* automatic: waits for its charge window      */
#define EM_RSV_X_CHARGE   6   /* automatic: the BYD charges for it now       */
#define EM_RSV_X_HOLD     7   /* automatic: discharge held at its floor now  */
#define EM_RSV_X_EXPIRED  8   /* past its deadline: not executed any more, in
                               * any mode; it is still stored only until its
                               * deletion has succeeded (rsv_del_pending)    */

/* The reserve's charge windows (em_rsv_windows): n counts all of them, the
 * first EM_RSV_WIN_MAX are listed. */
#define EM_RSV_WIN_MAX 4
typedef struct {
    uint8_t n;
    int64_t from[EM_RSV_WIN_MAX], to[EM_RSV_WIN_MAX];
} em_rsv_win_t;

typedef struct {
    uint8_t  mode;            /* EM_MODE_*                                    */
    int64_t  updated;         /* unix time of the last plan, 0 = none         */
    char     err[96];         /* why there is no plan, German, "" = fine      */
    uint8_t  act_now;         /* EM_ACT_* planned for the current slot        */
    bool     acting;          /* AUTO and actually applying it                */
    bool     paused;          /* the user took over                           */
    bool     refused;         /* the plan's charge order was refused          */
    char     why[128];        /* the current decision in words, German        */
    float    price_now_ct;    /* NAN when unknown                             */
    float    ren_now_pct, solar_now_pct, wind_now_pct;
    float    pv_today_kwh, pv_tomorrow_kwh;
    float    saving_ct;       /* cost_base - cost_plan over the horizon       */
    int64_t  next_charge_from, next_charge_to;   /* next CHARGE block, 0 = none */
    float    deye_soc;

    /* Signals for Home Assistant (flexible loads: wallbox, heat pump, ...) */
    bool     cheap_now;       /* price in the cheapest quarter of the next 24 h */
    int64_t  win_from, win_to;/* cheapest window of em_cfg win_hours, 0 = none  */
    float    win_ct;          /* its mean price, NAN = none                   */
    bool     surplus_on;      /* PV surplus held for a while (hysteresis)      */
    float    surplus_kw;      /* PV minus house, kW, NAN unknown               */

    /* BYD plan (em_byd_plan.h) */
    bool     byd_plan_on;     /* switched on and computed                      */
    bool     byd_hold_now;    /* the plan keeps it from discharging now        */
    float    byd_thr_ct;      /* cheapest price that still gets BYD energy, NAN */

    /* The BYD's grid charge (em_byd_grid.h) */
    bool     byd_grid_on;     /* switched on and allowed (byd_grid && byd_ctrl) */
    bool     byd_chg_now;     /* planned for the current quarter hour          */
    bool     byd_chg_ours;    /* our forced charge runs in the Fronius         */
    int64_t  byd_chg_from, byd_chg_to;   /* next planned block, 0 = none       */
    float    byd_chg_need;    /* kWh AC to its target, NAN unknown             */

    /* Who charges each battery now (EM_RUN_*); for the Deye also what was
     * asked for -- the BYD's is in fronius_storage_get(). */
    uint8_t  deye_run_by, byd_run_by;
    int      deye_run_w, deye_run_soc;
    int64_t  deye_run_until;

    /* "Charge below X ct" (em_thr.h), [EM_THR_DEYE], [EM_THR_BYD] */
    bool     thr_active[2];   /* the threshold charges this battery now        */
    bool     thr_full[2];     /* at its target (until EM_THR_HYST_PCT below)   */

    /* The plan's horizon and work */
    int64_t  fc_from;         /* first slot with a forecast price, 0 = none    */
    int64_t  plan_end;        /* end of the planned horizon, 0 = none          */
    uint32_t plan_ms;         /* computing time of the last plan               */
    uint32_t plan_steps;      /* simulated quarter hours (em_planner.h)        */
    bool     plan_cut;        /* the work budget ended the search              */

    bool     loss_measured;   /* the planner uses the Deye's measured losses    */
    float    load_factor;     /* weather factor on today's load forecast        */

    /* Problems worth a push message (Home Assistant), "" = none */
    bool     problem;
    char     problems[160];

    /* Three states an automation should hear about ONCE when they begin and
     * once when they end (binary sensors, not a message per poll cycle). */
    bool     alert_undo;      /* Normal / a Fronius restore is owed            */
    bool     alert_meter;     /* the regulating grid meter is stale            */
    bool     alert_lock;      /* a discharge lock shows no measurable effect   */
    /* 4.4 one-off reserve with a deadline (em_planner.h: EM_RSV_*) */
    uint8_t  rsv_state, rsv_soc;
    uint16_t rsv_slots;
    float    rsv_soc_at, rsv_grid_kwh, rsv_cost_ct;
    int64_t  rsv_from, rsv_to, rsv_until;
    bool     alert_dir;       /* the Deye battery runs against its confirmed order */
    bool     alert_dir_byd;   /* the BYD runs against its confirmed order (forced
                               * mode or discharge block), ctl_who_effect_byd() */
    /* The reserve's stored and executed state (see EM_RSV_X_* above);
     * rsv_soc / rsv_until above are the stored values in every mode. */
    bool     rsv_stored;
    uint8_t  rsv_exec;        /* EM_RSV_X_*                                    */
    em_rsv_win_t rsv_win;     /* its charge windows, each on its own           */
    /* The task for the internet fetches could not be created: prices,
     * forecast and weather are NOT fetched (they never run on the local
     * control task); local supervision goes on. Retried every minute. */
    bool     feeds_off;
    /* The BYD's part of the plan is computed although the Deye's is not
     * (Deye not answering, its capacity missing). */
    bool     byd_plan_alone;
    /* F18: "abgelaufen, Löschen ausstehend" -- the reserve's deadline has
     * passed, but the settings store refused its deletion. It is void for
     * the plan (rsv_state EM_RSV_EXPIRED, rsv_exec EM_RSV_X_EXPIRED) and
     * still stored (rsv_stored); the deletion is tried again every minute
     * and this ends when a save has gone through. */
    bool     rsv_del_pending;
} em_status_t;

void em_mgr_start(void);                     /* after em_cfg_init, modbus_rtu, deye_ctrl */
/* True when em_mgr_start() created mutex and task and the task has run its
 * loop at least min_ticks times (0 = created is enough). Local facts only. */
bool em_mgr_started(uint32_t min_ticks);
/* Seconds since the manager's LOCAL loop last began a round (UINT32_MAX =
 * never). The internet feeds run on their own task, so a slow service or a
 * missing clock does not make this grow -- only a local standstill does. */
uint32_t em_mgr_round_age_s(void);
void em_mgr_get_status(em_status_t *out);
/* "No automatic charging until ...": the plan and both price thresholds keep
 * still for `minutes` (1..EM_PAUSE_MAX_MIN) and end what they run; 0 lifts
 * it. Locks and limits set by hand stay. Not kept over a restart.
 * ESP_ERR_INVALID_STATE without a set clock. */
#define EM_PAUSE_MAX_MIN (24 * 60)
esp_err_t em_mgr_pause(uint32_t minutes);
int64_t   em_mgr_pause_until(void);          /* unix, 0 = not paused */
/* The next hh:00 (0..23) in the plant's time zone, as unix time; 0 without a
 * set clock. Computed on the ESP: the browser's zone may differ. */
int64_t   em_mgr_next_hour(int hour);
/* Preview of a one-off reserve (target soc %, deadline unix) on the plan's
 * current inputs, without storing anything; `win` (may be NULL) gets its
 * charge windows. False when it cannot be computed right now: no current
 * plan inputs (no prices, manager off) -- "derzeit nicht berechenbar". The
 * Deye is not needed for it. httpd task only. */
bool      em_mgr_rsv_preview(uint8_t soc, uint32_t until, em_rsv_out_t *out, int64_t *t0, em_rsv_win_t *win);
/* The internet fetches are suspended (see em_status_t.feeds_off). */
bool      em_mgr_feeds_suspended(void);
/* The fetches run but get nowhere (hang, or every request postponed for
 * lack of internal RAM) for 20 min or more: true and a German line in out. */
bool      em_mgr_feeds_trouble(char *out, size_t len);
/* Pause until an absolute unix time (at most ~25 h ahead). */
esp_err_t em_mgr_pause_to(int64_t until_unix);
void em_mgr_get_plan(em_plan_t *out);       /* ~5 kB: pass a static buffer   */
esp_err_t em_mgr_set_mode(uint8_t mode, char *err, size_t errlen);
/* "prices", "forecast", "plan" or "all": refetch / replan at the next tick. */
void em_mgr_request(const char *what);
/* The Fronius card is being looked at: keep reading the storage model for
 * the next two minutes even when nothing is controlled. */
void em_mgr_want_fronius(void);
/* The BYD's SoC to show (%, NAN unknown). The regular poll reads it every few
 * seconds; the storage module's copy only while it talks to the Fronius, so
 * it is taken only when fresh -- otherwise a value from hours ago stood on
 * the page (99 % from noon in the evening, 2026-11-22).
 * Always inside 0..100 or NAN (F04): a number that is no percentage -- 101,
 * the 655.35 of a register that reads "not implemented" -- is unknown, from
 * either source; the storage module's copy also needs its soc_valid. */
float em_byd_soc_now(void);
/* The BYD's planned grid-charge slots on the plan's grid (1 = charge);
 * returns their number of slots, *t0 slot 0. out holds EM_MAX_SLOTS. */
uint16_t em_mgr_get_byd_chg(uint8_t *out, int64_t *t0);
