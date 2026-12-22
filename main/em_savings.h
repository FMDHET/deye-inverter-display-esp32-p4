#pragma once

/* What the batteries (and the energy manager) actually saved, per day, from
 * the quarter-hour record (em_hist.h):
 *
 *   cost   what the grid really cost: import x price - export x feed-in
 *   base   the same day without batteries: the house's deficit (load - PV)
 *          bought at the price, its surplus exported at the feed-in tariff
 *   stored the change of the energy in both batteries over the day, valued
 *          at what it cost (bat_cost.h) -- charging for tomorrow is not a
 *          loss of today, emptying yesterday's charge not a gain of today.
 *          From the SoC at the end of the day before (the record keeps the
 *          SoC at the END of a slot, so the day's first record already has
 *          the first quarter hour in it) to the SoC at the end of the day's
 *          last slot. Where one of the two is not in the record the nearest
 *          value inside the day stands in and the day is flagged
 *          EM_SAV_F_SOC_GAP.
 *   saved  = base - (cost - stored)
 *
 * An estimate, not a bill. Two things that used to make it move or lie are
 * closed for days recorded from now on (older ones stay as they were):
 *
 * A closed day keeps its result. When a day is over, its figures are stored
 * together with what they were valued with -- battery price, feed-in tariff,
 * capacities, coverage (em_side.h, one record a day, ~1000 days). From then
 * on the table shows THAT result (EM_SAV_F_STORED); changing the feed-in
 * tariff tomorrow no longer rewrites last week. The recomputation with the
 * settings of now is kept next to it (now_*), for whoever asks for the
 * comparison. Stored is only the day that just ended, and only when this
 * firmware recorded it: days from before, and days the display slept
 * through, stay recomputed with the settings of NOW (em_savings_basis()).
 *
 * Import and export are kept apart. A slot of the main record is one mean
 * power, so 2 kW in and 2 kW out within a quarter hour used to be nothing at
 * all -- no cost, no revenue. The second record (eh_slot_t.side) carries the
 * energy by direction, integrated tick by tick, and each quantity's own
 * measured time; such slots (split_slots) are counted with those:
 *   imp/exp kWh, imp_ct, rev_ct   the grid over ITS OWN measured time -- a
 *       quarter hour in which only PV was missing still counts in full here
 *   cost, base (and so saved)     over the time grid, PV and house were all
 *       measured, because only the same seconds may be compared
 *   pv, house kWh                 mean x own measured time
 * No extrapolation and no threshold for these: what was measured counts,
 * for as long as it was measured. part_slots are those with less than
 * EM_SAV_COV_FULL_S of joint time, skip_slots those with none.
 *
 * Feed-in: em_cfg feedin_ct; with feedin_neg0, nothing for slots with a
 * negative price. A slot that misses grid, PV, load or price is left out of
 * all three sums (one without a price is counted in noprice_slots: unpriced,
 * not valued with a neighbour's price): slots tells how many were counted, exp_slots how many the
 * local day has (92, 96 or 100 with the clock change), due_slots how many of
 * those are over.
 *
 * Coverage: a slot's mean power is only worth a quarter hour of energy when
 * the meters were read through most of it. The record keeps the seconds in
 * which grid, PV and house were all measured (eh_slot_t.cov_s). With at
 * least EM_SAV_COV_FULL_S of them the slot counts as a full quarter hour;
 * with less, only the covered time is counted (part_slots); below
 * EM_SAV_COV_MIN_S it is left out (skip_slots) -- one stray 8 kW reading is
 * not 2 kWh. Records from before the coverage was kept count in full, as
 * they always did (nocov_slots tells how many). cov_s is the time that went
 * into the sums, to be shown against due_slots x 900 s.
 *
 * Cache of the last EM_SAV_DAYS local days including today, recomputed by
 * the energy manager task (today every quarter hour, all days at midnight). */

#include <stdbool.h>
#include <stdint.h>
#include "em_cfg.h"

#ifdef __cplusplus
extern "C" {
#endif

#define EM_SAV_DAYS 32

#define EM_SAV_F_SOC_GAP 0x01   /* a battery's SoC at the start or the end of
                                 * the day is missing: "stored" is incomplete */
#define EM_SAV_F_STORED  0x02   /* the result stored when the day closed, with
                                 * the valuation of then (v_*, feedin_*)      */

#define EM_SAV_COV_FULL_S 810    /* 90 % of the slot: counts as a quarter hour */
#define EM_SAV_COV_MIN_S   90    /* 10 %: below that the slot is left out      */

typedef struct {
    int64_t  t0;           /* local midnight, unix time; 0 = empty entry    */
    uint16_t slots;        /* quarter hours counted                         */
    uint16_t exp_slots;    /* quarter hours of this local day: 92, 96, 100  */
    uint16_t due_slots;    /* ... of which are over (= exp_slots but today) */
    uint8_t  flags;        /* EM_SAV_F_*                                    */
    float    cost_ct, base_ct, stored_ct;
    float    imp_kwh, exp_kwh, pv_kwh, house_kwh;
    uint16_t part_slots;   /* of `slots`: counted for their covered time only */
    uint16_t skip_slots;   /* left out: measured for too short a time        */
    uint16_t nocov_slots;  /* of `slots`: older records, coverage unknown    */
    uint16_t noprice_slots;/* left out: recorded, but no price known for it  */
    uint32_t cov_s;        /* seconds that went into the sums                */
    /* --- since the second record --- */
    uint16_t split_slots;  /* of `slots`: import and export counted apart    */
    float    imp_ct, rev_ct;   /* import cost / feed-in revenue over the grid's
                                * own measured time (cost_ct is joint time)  */
    uint32_t cov_grid_s, cov_pv_s, cov_house_s, cov_bat_s;   /* measured, per quantity */
    /* What this day is valued with: the settings of when it closed for a
     * stored day, those of now otherwise. v_*: ct per DC kWh, NAN = not priced. */
    float    v_deye_ct, v_byd_ct, feedin_ct;
    bool     feedin_neg0;
    float    deye_kwh, byd_kwh;    /* capacities used for `stored`           */
    int64_t  closed_at;            /* unix, when the result was stored; 0    */
    /* The same day recomputed with the settings of now (equal to cost_ct,
     * base_ct, stored_ct unless EM_SAV_F_STORED). */
    float    now_cost_ct, now_base_ct, now_stored_ct;
} em_sav_day_t;

void em_savings_tick(int64_t now, const em_cfg_t *c);
/* Oldest first; returns the number of days copied. */
int  em_savings_get(em_sav_day_t *out, int max);

/* What the days WITHOUT EM_SAV_F_STORED were valued with at the last
 * recomputation (a stored day carries its own). */
typedef struct {
    float deye_ct, byd_ct;   /* value of a DC kWh in each battery, NAN = not priced */
    float feedin_ct;
    bool  feedin_neg0;
} em_sav_basis_t;
void em_savings_basis(em_sav_basis_t *out);

#ifdef __cplusplus
}
#endif
