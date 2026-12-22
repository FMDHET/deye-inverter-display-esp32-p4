#pragma once

/* Energy manager -- the plan, without the I/O.
 *
 * Given quarter-hour prices (Tibber end prices), a PV forecast, a load
 * forecast and the battery as it is now, decide for every slot what the Deye
 * should do so the household buys as little expensive energy as possible:
 *
 *   NORMAL  self-consumption: PV surplus charges, a deficit discharges
 *   HOLD    the battery does not discharge (PV may still charge it)
 *   CHARGE  the battery charges from the grid, up to soc_max
 *
 * Why a greedy and not an optimiser: the result has to be explainable on a
 * display ("charging now at 21 ct for 18:30 at 38 ct"), it has to stay
 * bounded on a 400 MHz MCU, and every decision is checked against a full
 * simulation of the horizon -- so whatever the greedy proposes, it never
 * accepts a move the simulation says costs money. Each accepted move records
 * the expensive slot it was made for (for_slot), which is the explanation.
 *
 * Pure function: no ESP-IDF, no FreeRTOS, no allocation, no globals, no
 * logging. Float only (the P4 has a single-precision FPU; double is soft).
 * Everything slot-sized lives in the three structs the caller owns
 * (em_plan_in_t ~7 KB, em_plan_t ~14 KB, em_plan_work_t ~6 KB at 576 slots --
 * PSRAM, never a task stack); the stack itself needs well under 1 KB.
 *
 * Forecast prices. Past the day-ahead auction the prices are a forecast
 * (EPEX Predictor). A move whose reason lies in that part -- energy bought or
 * kept for a slot with a forecast price -- must save fc_margin_ct per kWh
 * more than min_spread_ct: a forecast that is 3 ct off must not turn a plan
 * into a loss. The plan is recomputed every quarter hour, so a forecast that
 * firms up is acted on then.
 */

#include <stdbool.h>
#include <stdint.h>

#include "em_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define EM_ACT_NORMAL 0
#define EM_ACT_HOLD   1
#define EM_ACT_CHARGE 2

/* for_slot of a move made for the energy left after the horizon (the plan
 * keeps or buys energy because its end value is worth more than using it in
 * a cheap slot now). Negative, so `for_slot >= 0` still means "a slot". */
#define EM_FOR_END    (-2)

/* Upper bound on greedy passes (one pass = one expensive slot examined).
 * Bounds the run time on the device whatever the input looks like. */
#define EM_PLAN_MAX_ITER 800

/* Work budget. Measured: the P4 manages ~0.4 M simulated quarter hours per
 * second of wall time inside the energy manager task (60 ms for a 115-slot
 * plan, build 402); real six-day plans need 0.1-1.7 M (host bench on the
 * week of 2026-12-01, also with three times its price swings). 4 M is ~10 s
 * at worst, every quarter hour; only noise-like prices reach it.
 *
 * Tried and dropped (2026-12-01): looking for charge slots only within 48 h
 * before an expensive one, or only among the cheapest few. Both cut the
 * work, but on real prices with wide daily swings the full search charges
 * 58 kWh in the week's cheapest night and saves 8.3 EUR where the 48-h one
 * saved 1.3 -- filling up at the week's cheapest hour is the point. */
#define EM_PLAN_DEF_STEPS   4000000u
#define EM_PLAN_YIELD_STEPS 200000u


/* Grid charging is planned in steps of this much AC energy per slot
 * (1 kW for a quarter hour). Several steps on the same slot add up, so a
 * slot can reach charge_kw; the loss model makes concentrating the charge in
 * the cheapest slots at higher power the cheaper choice by itself. */
#define EM_PLAN_CHG_QUANTUM_KWH 0.25f

/* Charge saturation: above this SoC the battery accepts linearly less, down
 * to EM_TAPER_END x charge_kw at 100 %. Applies to PV and grid alike. */
#define EM_TAPER_FROM_PCT 90.0f
#define EM_TAPER_END      0.2f

/* A state of charge is a VALUE only inside 0..100 %. Everything else -- NAN,
 * 101, the 65535 of a register that reads "not implemented" -- is UNKNOWN
 * and is never pulled into the range: clamped to 100 %, a broken reading was
 * planned (and priced) as a full battery. 0 % and 100 % are values. */
static inline bool em_soc_known(float soc_pct)
{
    return isfinite(soc_pct) && soc_pct >= 0.0f && soc_pct <= 100.0f;
}

typedef struct {
    int64_t  t0;                       /* unix time of slot 0 (quarter hour) */
    uint16_t n;                        /* slots given; the horizon ends at the first slot whose price, pv or load is NAN */
    /* Slots after the priced horizon (from index n on) for which PV and load
     * are still known -- the rest of the weather forecast. No decisions are
     * made there; they tell what energy left at the end is worth: only what
     * it saves before PV would fill the battery anyway. 0 = value the end
     * flat at the median price. pv_kw/load_kw[n .. n+n_ext-1] must be set. */
    uint16_t n_ext;
    float    price_ct[EM_MAX_SLOTS];   /* end price ct/kWh                     */
    float    pv_kw[EM_MAX_SLOTS];      /* expected PV (AC) kW, whole house     */
    float    load_kw[EM_MAX_SLOTS];    /* expected house load kW               */
    float    soc_pct;                  /* battery now; not em_soc_known() → plan nothing */
    float    cap_kwh;                  /* usable capacity (0 → plan nothing)   */
    float    soc_min_pct, soc_max_pct; /* discharge floor / grid-charge ceiling */
    float    charge_kw;                /* max grid-charge AC power             */
    float    dis_kw_max;               /* max discharge AC power               */
    float    min_spread_ct;            /* a decision must save at least this per kWh moved */
    float    cycle_cost_ct;            /* wear per kWh discharged (DC)         */
    float    feedin_ct;                /* paid per exported kWh (may be 0)     */
    float    pv_confidence;            /* 0..1, scales PV down for planning grid charges (e.g. 0.8) */
    float    loss_dis[3], loss_chg[3]; /* a,b,c; all zero → defaults above     */
    float    idle_kw;                  /* inverter's own draw while it converts nothing, kW; 0/NAN → EM_LOSS_IDLE */
    /* § 51 EEG: newer plants are not paid for what they feed in while the
     * exchange price is negative. 1 = exports in a slot with price < 0 earn
     * nothing (the price is the end price, which is negative only when the
     * exchange part is, by more than the fees). */
    uint8_t  feedin_neg0;
    /* First slot whose price is a forecast (see above); 0 = every price is
     * real. A horizon made of forecasts only is not planned on. */
    uint16_t fc_from;
    float    fc_margin_ct;             /* extra spread for moves served by forecast prices */
    /* No grid charge in a slot whose price is above this, ct/kWh; 0 or NAN =
     * no limit. The operator's cap: "never buy above X for the battery". */
    float    max_chg_ct;
} em_plan_in_t;

typedef struct {
    uint8_t  act;          /* EM_ACT_*                                       */
    float    charge_kw;    /* grid-charge AC power when act == CHARGE        */
    float    soc_end;      /* expected SoC at the end of the slot, %         */
    float    grid_kw;      /* expected grid power, + import / − export       */
    float    cost_ct;      /* expected cost of the slot                      */
    int16_t  for_slot;     /* CHARGE/HOLD: the expensive slot this serves, −1;
                              EM_FOR_END: the energy left after the horizon */
} em_slot_plan_t;

/* The planner's scratch: owned by the caller so it can sit in PSRAM. */
typedef struct {
    /* Work budget, in simulated quarter hours (the planner's unit of work,
     * the same on the host and the device): when it is spent the search
     * stops and the plan found so far is returned -- valid and never dearer
     * than doing nothing, only less refined. 0 = EM_PLAN_DEF_STEPS. */
    uint32_t max_steps;
    uint32_t steps;                    /* out: used                           */
    bool     budget_hit;               /* out: stopped by the budget          */
    /* Called every EM_PLAN_YIELD_STEPS units of work, NULL = never: on the
     * device a plan takes seconds, and the task must let others run (task
     * watchdog). Work counts every slot the comparisons walk, the ones the
     * linear shortcut skips included -- counting only simulated slots let a
     * plan run past the 5 s watchdog between two yields (core dump of build
     * 414, 2026-12-03: TWDT, energy_mgr in delta/linear_at). */
    void   (*yield)(void);
    uint32_t work;                     /* out: units of work done             */
    uint32_t next_yield;               /* internal                            */
    float    e[EM_MAX_SLOTS + 1];      /* battery energy trajectory, DC kWh   */
    float    sorted[EM_MAX_SLOTS];     /* prices, sorted (median, quartile)   */
    uint16_t nbr[EM_MAX_SLOTS + 1];    /* bridge slots in [0, i)              */
    bool     done[EM_MAX_SLOTS + 1];
    bool     br[EM_MAX_SLOTS];
    /* Per slot of the current plan: how far its start energy is from the
     * limits (floor / ceiling) -- room for a shifted trajectory to pass the
     * slot unchanged. Filled by every full simulation. */
    float    lo[EM_MAX_SLOTS], hi[EM_MAX_SLOTS];
} em_plan_work_t;

typedef struct {
    int64_t        t0;
    uint16_t       n;              /* planned slots (the horizon)            */
    em_slot_plan_t s[EM_MAX_SLOTS];
    float          cost_plan_ct;   /* incl. terminal value                   */
    float          cost_base_ct;   /* all NORMAL, same accounting            */
    float          end_value_ct;   /* value of the energy left at the end    */
    uint16_t       iterations;
} em_plan_t;

/* Loss model of the inverter, fitted to a real power sweep: a constant part
 * while it runs (~0.1 kW) and a quadratic rise at high power.
 *     loss_kW(P) = a + b*P + c*P^2       (P = AC power in kW)
 * Discharge: DC drawn  = P + loss.   Charge: DC stored = P - loss.
 *
 * Below EM_LOSS_KNEE_KW the fit does not hold: an inverter that converts
 * (almost) nothing only draws its own consumption, the idle loss, and the
 * loss rises from there to the fit at the knee. The idle loss is drawn from
 * the battery whenever the battery is above its floor and neither delivers
 * nor takes power -- also during a HOLD, which only drives the Deye's AC
 * output to 0 W while it keeps running (measured on the house, 2026-12-04:
 * 72 h at AC < 50 W drew 63 W DC; at 114 W AC the loss was 113 W, from
 * 300 W to 3 kW a flat ~130 W). Without the idle loss in a HOLD, keeping
 * the battery from serving a 10 W gap looked like saving 130 W -- the plan
 * then held the battery at 98 ct with the sun just short of the load. */
#define EM_LOSS_DIS_A 0.09f
#define EM_LOSS_DIS_B 0.0f
#define EM_LOSS_DIS_C 0.004f
#define EM_LOSS_CHG_A 0.11f
#define EM_LOSS_CHG_B 0.0f
#define EM_LOSS_CHG_C 0.006f
#define EM_LOSS_IDLE    0.05f     /* kW, when em_plan_in_t.idle_kw is not given */
#define EM_LOSS_KNEE_KW 0.15f     /* AC kW from which the fit applies           */

/* Plan the horizon. `out` is overwritten completely; slots beyond out->n are
 * zero with for_slot = -1.
 *
 * Accounting, the same for cost_plan_ct and cost_base_ct:
 *     sum(import * price) - sum(export * feedin) + cycle_cost * DC discharged
 *     - end_value
 * end_value is what the energy left above soc_min is worth after the horizon:
 * DC kWh * (eta_dis(1 kW) * median price - cycle_cost), never negative.
 * Without it the plan would drain the battery at the last slot and never
 * prepare for anything it cannot see.
 *
 * pv_confidence scales the PV forecast for the WHOLE plan -- the moves are
 * judged and the numbers are reported in that one scenario. Judging grid
 * charges against 80 % PV but holds and costs against 100 % would compare
 * moves on two different scales, and cost_plan could no longer be compared
 * with cost_base. With 1.0 the plan is the plain forecast; <= 0 or NAN is
 * read as 1.0 (an unset field must not make the planner ignore the sun).
 *
 * cost_plan_ct <= cost_base_ct always holds: the plan starts as the base and
 * only accepts moves that make it cheaper.
 *
 * Unknown battery (cap_kwh <= 0, soc NAN): no moves, the slots still carry
 * the grid power and cost of PV + load alone. */
void em_plan_compute(const em_plan_in_t *in, em_plan_t *out, em_plan_work_t *w);

/* ------------------ a one-time reserve with a deadline -------------------
 *
 * "Tomorrow at 07:00 I need at least 60 % in the BYD." Not a question of
 * cost like the plan above but an order: the battery is to hold the target at
 * the deadline, bought in the cheapest quarter hours that are ALLOWED before
 * it. For the BYD (the Fronius' battery, charged by a forced charge); the
 * Deye's plan above is a cost simulation and takes no such constraint.
 *
 * What stays hard -- the reserve never overrides it, it is reported as not
 * reachable instead:
 *   max_chg_ct   the operator's "never buy above X for the battery"
 *   charge_kw    what the battery takes from the grid
 *   soc_max_pct  the upper charge limit (a target above it is cut to it)
 *   the deadline only slots that END by it count
 * What does not apply: min_spread / wear (the reserve is wanted, not earned)
 * and the 24-h window of the regular BYD grid charge.
 *
 * The horizon. The deadline must lie within the slots given (prices known or
 * forecast up to it); until then the state is EM_RSV_PENDING and nothing is
 * charged -- "the cheapest slots before the deadline" cannot be named while
 * part of them has no price. The plan is recomputed every quarter hour, so
 * the reserve takes effect by itself once the prices reach the deadline.
 *
 * Model: need = (target - SoC) x capacity / eta_chg, AC; less pv_share of
 * the PV surplus forecast before the deadline (0 = count on no sun, the safe
 * choice for a reserve). Each slot gives charge_kw x 15 min, slot 0 only what
 * is left of it at `now`. Cheapest first, of equal prices the earlier. No
 * taper and no discharge in between: the caller keeps the battery from
 * discharging below the target while the reserve is in force
 * (em_rsv_floor_pct), so what is in stays in and a target once shown as
 * reachable does not slip away through the evening's load.
 *
 * Pure: no clock, no allocation, no globals. */

#define EM_RSV_OFF      0   /* none wanted                                     */
#define EM_RSV_EXPIRED  1   /* the deadline is past: ignored, to be deleted    */
#define EM_RSV_NODATA   2   /* SoC unknown (not em_soc_known()) or capacity
                               unknown, or no charge power                    */
#define EM_RSV_PENDING  3   /* deadline beyond the horizon: not yet in force   */
#define EM_RSV_OK       4   /* reachable (or reached already: slots == 0)      */
#define EM_RSV_SHORT    5   /* NOT reachable: every allowed slot is used and
                               soc_at_pct says how far it gets               */
/* Never returned by em_rsv_plan: the caller's state for a reserve that is
 * stored but cannot be computed right now -- no prices to plan on, or the
 * manager does not plan at all (mode off). Like NODATA it says "unknown",
 * never the last "reachable". */
#define EM_RSV_NOCALC   6

typedef struct {
    int64_t      t0;           /* unix time of slot 0 (quarter hour)            */
    int64_t      now;          /* unix time; < t0 or 0 = t0                     */
    uint16_t     n;            /* slots given; a NAN price is a slot not usable */
    const float *price_ct;     /* [n] end price ct/kWh                          */
    const float *pv_kw;        /* [n] or NULL                                   */
    const float *load_kw;      /* [n] or NULL                                   */
    float        pv_share;     /* 0..1 of the PV surplus before the deadline
                                  that is counted on; 0/NAN = none             */
    float        soc_pct;      /* battery now; not em_soc_known() = no data     */
    float        cap_kwh;      /* usable capacity                               */
    float        charge_kw;    /* grid-charge AC power                          */
    float        eta_chg;      /* charge efficiency 0..1; else 1                */
    float        soc_max_pct;  /* upper charge limit; 0/NAN = 100               */
    float        max_chg_ct;   /* no grid charge above this price; 0/NAN = none */
    bool         on;           /* the reserve is wanted                         */
    float        target_pct;   /* at least this SoC ...                         */
    int64_t      until;        /* ... at this unix time                         */
} em_rsv_in_t;

typedef struct {
    uint8_t  state;            /* EM_RSV_*                                      */
    bool     unreachable;      /* state == EM_RSV_SHORT                         */
    bool     in_force;         /* OK or SHORT: charge slots and the floor apply */
    uint16_t slots;            /* charge slots chosen                           */
    uint16_t avail;            /* allowed slots before the deadline             */
    int16_t  first, last;      /* first / last chosen slot, -1 = none           */
    float    target_pct;       /* the target as wanted                          */
    float    need_kwh;         /* AC energy to the target, after the PV counted */
    float    pv_kwh;           /* PV surplus counted on, AC kWh                 */
    float    grid_kwh;         /* expected grid energy for the reserve, AC kWh  */
    float    cost_ct;          /* ... and what it costs                         */
    float    soc_at_pct;       /* expected SoC at the deadline (>= the target
                                  when reachable; NAN without data)            */
} em_rsv_out_t;

/* chg[i] = 1: charge in slot i for the reserve (i < in->n; chg is cleared
 * first and may be NULL for a preview that only wants the numbers). `out`
 * may be NULL. Returns the number of slots chosen. Off, expired, pending or
 * without data: no slot, so OR-ing chg into another charge plan changes
 * nothing. */
uint16_t em_rsv_plan(const em_rsv_in_t *in, uint8_t *chg, em_rsv_out_t *out);

/* The charge slots as windows: every run of 1s in chg[0..n) is one window
 * [from, to) on the grid starting at t0. Two cheap quarter hours apart are
 * two windows, not one span from the first to the last. Up to `max` are
 * written; returns how many runs there are in all. Pure. */
static inline uint8_t em_rsv_windows(const uint8_t *chg, uint16_t n, int64_t t0,
                                     int64_t *from, int64_t *to, uint8_t max)
{
    unsigned runs = 0;
    if (!chg) return 0;
    for (uint16_t i = 0; i < n; i++) {
        if (!chg[i]) continue;
        uint16_t e = i;
        while (e + 1 < n && chg[e + 1]) e++;
        if (runs < max) {
            if (from) from[runs] = t0 + (int64_t)i * 900;
            if (to)   to[runs]   = t0 + (int64_t)(e + 1) * 900;
        }
        if (runs < 255) runs++;
        i = e;
    }
    return (uint8_t)runs;
}

/* From the deadline on the reserve is void. */
static inline bool em_rsv_expired(int64_t until, int64_t now) { return now >= until; }

/* The discharge floor while a reserve is in force: the battery is not
 * discharged below the target (cut to the upper limit the plan used), nor
 * below the standing reserve. Otherwise just the standing reserve. */
static inline float em_rsv_floor_pct(const em_rsv_out_t *r, float reserve_pct)
{
    if (!r || !r->in_force) return reserve_pct;
    float t = r->state == EM_RSV_OK ? r->target_pct
                                    : (r->soc_at_pct < r->target_pct ? r->soc_at_pct : r->target_pct);
    return t > reserve_pct ? t : reserve_pct;
}

#ifdef __cplusplus
}
#endif
