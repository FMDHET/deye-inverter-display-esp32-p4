/* The real em_planner.c for the cycle suite. The reserve planner
 * (em_rsv_plan) is always the real one. The Deye's optimiser is the real one
 * too unless the world says "table": a scenario then states "charge in slots
 * 0..3 at 2 kW, then 5 kW" instead of arranging prices until the optimiser
 * happens to agree (the same device as in test_energy_mgr.c). */
#include "cyc_pre.h"
#define em_plan_compute real_em_plan_compute
#include "em_planner.c"
#undef em_plan_compute

void em_plan_compute(const em_plan_in_t *in, em_plan_t *out, em_plan_work_t *w)
{
    if (!W->plan_table) { real_em_plan_compute(in, out, w); return; }
    memset(out, 0, sizeof(*out));
    out->t0 = in->t0;
    out->n  = in->n;
    /* the table is on the grid of the price series, the plan starts now */
    int off = (int)((in->t0 - W->prices.total.t0) / EM_SLOT_S);
    for (int i = 0; i < in->n; i++) {
        int k = i + off;
        bool have = k >= 0 && k < EM_MAX_SLOTS;
        out->s[i].act       = have ? W->plan_act[k] : EM_ACT_NORMAL;
        out->s[i].charge_kw = have ? W->plan_kw[k] : 0.0f;
        out->s[i].soc_end   = have ? W->plan_soc_end[k] : 0.0f;
        out->s[i].for_slot  = -1;
    }
    w->steps = 1; w->budget_hit = false;
}
