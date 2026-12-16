#pragma once

/* "Charge below X ct": the operator's own rule per battery, next to the plan
 * (2026-12-02). While the end price of the current quarter hour is below the
 * threshold, the battery charges from the grid at its own power up to its
 * own target SoC -- in every mode of the energy manager, whatever the plan
 * says (summer: "plan says not needed, but below 0 ct I want it").
 *
 * Hysteresis on the SoC only: at the target the charge stops, and it starts
 * again only when the SoC has dropped EM_THR_HYST_PCT below it -- otherwise
 * a full battery that loses half a percent would switch every few seconds.
 * The price needs none: it is fixed for a quarter hour.
 *
 * Pure, host-tested (test/test_em_byd_plan.c). */

#include <math.h>
#include <stdbool.h>

#define EM_THR_HYST_PCT 3.0f

/* Charge now? *full carries the hysteresis from call to call. Unknown price
 * or SoC: no (and *full is kept). */
static inline bool em_thr_want(bool on, float thr_ct, float price_ct, float soc, float target, bool *full)
{
    if (!on || !isfinite(thr_ct) || !isfinite(price_ct) || !isfinite(soc)) return false;
    if (soc >= target - 0.5f)                *full = true;
    else if (soc < target - EM_THR_HYST_PCT) *full = false;
    return price_ct < thr_ct && !*full;
}
