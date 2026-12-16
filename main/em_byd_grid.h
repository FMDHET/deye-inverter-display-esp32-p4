#pragma once

/* The BYD's grid charge: when it is charged from the grid, and how much.
 *
 * The BYD behind the Fronius is the household's reserve ("eiserner
 * Notnagel"). The operator wants it full first and the Deye after it
 * (2026-12-01): so before anything else, the cheapest quarter hours of the
 * next 24 h that are needed to bring it to its target are given to it. The
 * Deye's plan is made independently -- it is another inverter, and both may
 * charge in the same cheap hour.
 *
 *   need    AC energy to the target: (target - SoC) x capacity / eta_charge,
 *           less the PV surplus expected in the same 24 h (the sun charges
 *           it for free; in winter there is little, in summer it covers it)
 *   slots   need / (p_kw x 15 min), rounded up
 *   which   the cheapest of the next BYD_GRID_WINDOW slots, never one above
 *           the operator's cap; of equal prices the earlier
 *
 * Hysteresis is the caller's: a charge starts only below target - 5 %, then
 * runs to the target (the Fronius ends a forced charge at the SoC itself).
 *
 * Pure, host-tested (test/test_em_byd_plan.c). */

#include <math.h>
#include <stdint.h>

#define BYD_GRID_WINDOW    96      /* slots: the next 24 h            */
#define BYD_GRID_HYST_PCT  5.0f    /* start only this far below the target */

/* chg[i] = 1: charge the BYD from the grid in slot i (i < n). Returns the
 * number of slots. need_kwh_ac <= 0 or p_kw <= 0: none. cap_ct <= 0: no cap. */
static inline int em_byd_grid_plan(const float *price, const float *pv, const float *load, int n,
                                   float need_kwh_ac, float p_kw, float cap_ct, uint8_t *chg)
{
    for (int i = 0; i < n; i++) chg[i] = 0;
    if (!(need_kwh_ac > 0.0f) || !(p_kw > 0.0f)) return 0;
    int win = n < BYD_GRID_WINDOW ? n : BYD_GRID_WINDOW;

    float sur = 0.0f;
    for (int i = 0; i < win; i++) {
        float s = (isfinite(pv[i]) ? pv[i] : 0.0f) - (isfinite(load[i]) ? load[i] : 0.0f);
        if (s > 0.0f) sur += s * 0.25f;
    }
    float need = need_kwh_ac - sur;
    if (need <= 0.01f) return 0;
    int want = (int)ceilf(need / (p_kw * 0.25f) - 1e-4f);

    int got = 0;
    while (got < want) {
        int best = -1;
        for (int i = 0; i < win; i++) {
            if (chg[i] || !isfinite(price[i])) continue;
            if (cap_ct > 0.0f && price[i] > cap_ct) continue;
            if (best < 0 || price[i] < price[best]) best = i;
        }
        if (best < 0) break;                 /* nothing cheap enough left */
        chg[best] = 1;
        got++;
    }
    return got;
}
