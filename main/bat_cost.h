#pragma once

/* Price of the energy sitting in the Deye and the BYD battery: what one kWh
 * coming out of each costs, from where it was charged (grid at the Tibber
 * price, PV at the feed-in tariff, the other battery at its own price),
 * losses included. The arithmetic and its rules are in bat_cost_calc.h.
 *
 * Runs on the energy manager's 10 s tick, in every mode -- it only watches.
 * Off while no feed-in tariff is set (em_cfg_t.feedin_ct = 0). The state
 * lives in NVS (namespace "em", key "bcost"), written every 15 min and on
 * every orderly restart; a power cut loses at most that quarter hour of
 * mixing, never the price itself. */

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include "bat_cost_calc.h"
#include "em_cfg.h"
#include "em_planner.h"      /* em_soc_known(): the one rule for a usable SoC */

#ifdef __cplusplus
extern "C" {
#endif

#define BAT_COST_SAVE_MS  (15 * 60 * 1000)

typedef struct {
    bool       valid;        /* priced: capacity set and seen at least once  */
    float      out_ct;       /* ct per kWh it delivers (AC side)             */
    float      grid_pct;     /* share of the content from the grid, %        */
    float      content_kwh;  /* cell energy now (SoC x capacity), NAN unknown */
    float      value_eur;    /* what the content is worth when taken out     */
    float      eta_c, eta_d; /* efficiencies used                            */
    bool       eta_measured; /* the Deye's long-term measurement, not a default */
    bc_stats_t st;           /* charged since `since`, by source             */
} bat_cost_bat_t;

typedef struct {
    bool           active;     /* feed-in tariff set                         */
    float          feedin_ct;
    float          grid_ct;    /* grid price used in the last step           */
    bool           grid_live;  /* ... and it came from the price feed        */
    int64_t        since;      /* unix time accounting (re)started, 0 = not yet */
    bat_cost_bat_t deye, byd;
} bat_cost_status_t;

/* A state of charge as its consumers must read it: a fresh 0 % is a VALUE
 * (an empty battery), NAN is "unknown". `have` = its source is connected.
 * The history, the battery price and the BYD plan all asked for "> 0 %" and
 * so lost the empty battery; one of them then fell back on an older positive
 * reading.
 * F04: and only 0..100 % is a state of charge at all (em_soc_known). A
 * register that reads 65535 ("not implemented"), or 101, comes out as NAN
 * here -- it was multiplied with the capacity (a 10 kWh battery "holding"
 * 6553 kWh) and clamped to a full battery by the planner. */
static inline float bat_soc_or_nan(bool have, float soc)
{
    return have && em_soc_known(soc) ? soc : NAN;
}

/* Load the state and register the save-on-restart handler. */
void bat_cost_init(void);

/* One step, from the energy manager task. price_now_ct = the end price of
 * this quarter hour, NAN when unknown: then nothing is valued in this step
 * (F11 -- no stand-in price; the last known one is only kept for display,
 * grid_live false). */
void bat_cost_tick(int64_t now, const em_cfg_t *c, float price_now_ct);

void bat_cost_get(bat_cost_status_t *out);

/* Write the state to NVS now if it changed (orderly restart). */
void bat_cost_save_now(void);

/* Forget the history: both batteries start again at the feed-in tariff
 * (applied on the next tick). */
void bat_cost_reset(void);

/* The operator corrects one battery by hand (2026-12-24: a night charged
 * from the grid was booked at a stale forecast of 33 ct instead of Tibber's
 * 19 ct). bat 0 = Deye, 1 = BYD. out_ct: the price per kWh it delivers (AC
 * side, as shown), NAN = keep; cost_eur: added to its cost counter (negative
 * lowers it), 0 = keep. Applied on the next tick and saved at once. Refused
 * (false) while the battery has no price yet, a value is outside the band or
 * an earlier correction still waits for its tick. */
bool bat_cost_fix(int bat, float out_ct, float cost_eur);

#ifdef __cplusplus
}
#endif
