/* Energy manager planner -- see em_planner.h for the contract.
 *
 * Structure:
 *   slot_step()   one quarter hour of the battery: limits, losses, grid, cost
 *   run()         the whole horizon for the current decisions (the "base")
 *   delta()       the same horizon with ONE slot changed, as a cost difference
 *                 against the base -- the inner loop of the greedy
 *   greedy()      pick the most expensive importing slot, try every cheaper
 *                 earlier slot as HOLD or as one more charge quantum, accept
 *                 the best move that pays, repeat
 *   release()     take back holds and charge quanta that no longer pay
 *   em_plan_compute() alternates the two a few rounds
 *
 * All arithmetic is float on purpose (single-precision FPU on the P4). */

#include "em_planner.h"

#include <math.h>
#include <stdbool.h>
#include <string.h>


#define DT_H        ((float)EM_SLOT_S / 3600.0f)   /* 0.25 h                   */
#define CHG_Q_KW    (EM_PLAN_CHG_QUANTUM_KWH / DT_H)
/* A slot "imports" above this. Below it is meter-noise territory, and chasing
 * a 10 W import with a battery move is not worth a pass. */
#define IMPORT_EPS_KW 0.01f
/* Two trajectories whose battery energy differs by less than this are the
 * same trajectory: from there on the rest of the horizon is identical, so
 * delta() can stop. 0.01 Wh is far below anything that changes a cost. */
#define SAME_E_KWH  1e-5f
/* Smallest saving a move must bring on top of the spread, in ct. Guards
 * against accepting float noise as a "saving" when min_spread is 0. */
#define MIN_GAIN_CT 0.01f
/* What a charge slot that takes (next to) nothing must still be worth to
 * stay (release()). With the idle draw in the model (em_planner.h), a HOLD
 * at soc_max loses ~13 Wh a slot, and topping that up from the grid every
 * other slot looked a tenth of a cent cheaper -- not worth switching the
 * inverter back and forth for. */
#define MIN_KEEP_CT 0.5f
/* Smallest energy a move must actually move to count as one. */
#define MIN_MOVE_KWH 1e-4f
/* Smallest energy a HOLD must keep, or a grid charge add, in its slot: 50 Wh,
 * 200 W over the quarter hour. Below that the "decision" lives in the noise
 * of the PV and load forecast -- a hold in the quarter hour where the sun
 * just about covers the house saves a fraction of a cent on paper and costs
 * the full price when a cloud comes (operator, 2026-12-04: "with enough in
 * the battery it must not be blocked"). Bridge holds are not affected: they
 * sit where the battery is empty anyway. */
#define MIN_ACT_KWH 0.05f

#define TERM_N 129            /* points of the end-value table              */

typedef struct {
    float e0;                 /* DC kWh in the battery now                 */
    float e_min;              /* discharge floor                           */
    float e_gmax;             /* grid-charge ceiling                       */
    float e_full;             /* PV may fill up to here                    */
    float dis_max, chg_max;   /* AC kW                                     */
    float ld[3], lc[3];       /* loss coefficients, discharge / charge     */
    /* Below EM_LOSS_KNEE_KW (see em_planner.h): the loss runs linearly from
     * the idle draw at 0 kW to the fit at the knee. */
    float idle;               /* kW the running inverter draws converting nothing */
    float ld_knee, lc_knee;   /* the fits at the knee                      */
    float sd, sc;             /* slopes below the knee, discharge / charge */
    float spread, cycle, feedin;
    bool  feedin_neg0;        /* exports earn nothing at a negative price  */
    uint16_t fc_from;         /* first forecast slot, 0 = none             */
    float fc_margin;          /* extra spread for a forecast slot          */
    float max_chg;            /* no grid charge above this price, 0 = none */
    float pv_scale;
    float term_per_kwh;       /* value of one DC kWh left at the end       */
    /* With slots after the horizon (in->n_ext): the value of the energy left
     * at the end, tabulated over e_min..e_full (see ctx_init). */
    bool  term_tab_ok;
    float term_step;
    float term_tab[TERM_N];
    float rt_max;             /* best round-trip efficiency of the model   */
    em_plan_work_t *w;        /* budget and yield (steps counted in delta/run) */
    /* Below this energy no limit acts on a charge: under the taper, under
     * soc_max (grid) and under full (PV). See lin_margins(). */
    float lin_top;
    bool  battery;            /* false: nothing to plan                    */
} ctx_t;

typedef struct {
    float grid;               /* kW, + import                              */
    float cost;               /* ct                                        */
    float p_dis;              /* AC kW delivered by the battery            */
    float g_used;             /* AC kW actually taken from the grid to charge */
} step_t;

/* What the battery accepts (DC kW) at energy e: full power up to
 * EM_TAPER_FROM_PCT, then linearly less down to EM_TAPER_END of it at 100 %
 * -- the constant-voltage end of a charge, where the BMS slows down
 * (operator, 2026-10-25: a plan that counts on full speed to the last
 * percent comes up short and buys the rest later, dearer). Full power =
 * the configured charge power; without one, no limit. */
static inline float accept_kw(const ctx_t *c, float e)
{
    if (c->chg_max <= 0.0f || c->e_full <= 0.0f) return INFINITY;
    float soc = 100.0f * e / c->e_full;
    if (soc <= EM_TAPER_FROM_PCT) return INFINITY;
    float x = (soc - EM_TAPER_FROM_PCT) / (100.0f - EM_TAPER_FROM_PCT);
    if (x > 1.0f) x = 1.0f;
    return c->chg_max * (1.0f - (1.0f - EM_TAPER_END) * x);
}

/* DC energy that goes in during one slot from energy e when `rate` DC kW is
 * offered: the full rate until the acceptance falls below it, then the
 * acceptance itself. Linear in e, so that part is an exponential approach
 * -- integrated exactly, not taken at the slot's start (a quarter hour at
 * 18 kW crosses the whole taper of a small battery). Room limits are the
 * caller's. */
static float dc_accepted(const ctx_t *c, float e, float rate)
{
    if (c->chg_max <= 0.0f || c->e_full <= 0.0f) return rate * DT_H;
    float e_t = c->e_full * EM_TAPER_FROM_PCT / 100.0f;
    float k   = c->chg_max * (1.0f - EM_TAPER_END) / (c->e_full - e_t);  /* 1/h */
    /* Where the acceptance meets the offered rate. */
    float e_r = rate >= c->chg_max ? e_t : e_t + (c->chg_max - rate) / k;
    float t = DT_H, got = 0.0f;
    if (e < e_r) {
        float t1 = (e_r - e) / rate;
        if (t1 >= t) return rate * t;
        got = e_r - e; t -= t1; e = e_r;
    }
    float u0 = accept_kw(c, e);
    if (!isfinite(u0)) u0 = c->chg_max;
    if (u0 > rate) u0 = rate;
    if (u0 <= 0.0f) return got;
    return got + u0 / k * (1.0f - expf(-k * t));
}

static inline float loss_kw(const float *l, float p)
{
    return l[0] + (l[1] + l[2] * p) * p;
}

/* The losses the simulation uses: the fit from the knee on, below it the
 * line from the idle draw up to the fit. Continuous at 0 kW with the idle
 * draw a HOLD (or a balanced slot) costs -- so serving a 10 W gap from the
 * battery is never 130 W dearer than not serving it. */
static inline float loss_dis(const ctx_t *c, float p)
{
    return p < EM_LOSS_KNEE_KW ? c->idle + c->sd * p : loss_kw(c->ld, p);
}

static inline float loss_chg(const ctx_t *c, float p)
{
    return p < EM_LOSS_KNEE_KW ? c->idle + c->sc * p : loss_kw(c->lc, p);
}

/* The AC power P the battery can still deliver when only `r` DC kW are
 * left: P + loss_dis(P) = r. 0 when r does not even cover the idle draw. */
static float dis_solve(const ctx_t *c, float r)
{
    if (r <= c->idle) return 0.0f;
    if (r <= EM_LOSS_KNEE_KW + c->ld_knee) return (r - c->idle) / (1.0f + c->sd);
    float rr = r - c->ld[0];
    float b1 = 1.0f + c->ld[1];
    float p  = c->ld[2] > 0.0f ? (sqrtf(b1 * b1 + 4.0f * c->ld[2] * rr) - b1) / (2.0f * c->ld[2])
                               : rr / b1;
    return p > EM_LOSS_KNEE_KW ? p : EM_LOSS_KNEE_KW;
}

/* Finite and non-negative, else the fallback. Inputs come from forecasts and
 * NVS; a NAN that slipped through must not poison every sum downstream. */
static inline float sane(float v, float fallback)
{
    return (isfinite(v) && v >= 0.0f) ? v : fallback;
}

/* One quarter hour. Returns the battery energy at the end of the slot.
 *
 * The three actions share one model and differ only in two switches: may the
 * battery discharge (NORMAL only), and is there a grid charge on top of the
 * PV surplus (CHARGE only). Keeping it one function is what keeps the base
 * run and every candidate evaluation consistent with each other. */
static float slot_step(const ctx_t *c, const em_plan_in_t *in, uint16_t i,
                       float e, uint8_t act, float g_req, step_t *o)
{
    float pv   = in->pv_kw[i] > 0.0f ? in->pv_kw[i] * c->pv_scale : 0.0f;
    float load = in->load_kw[i] > 0.0f ? in->load_kw[i] : 0.0f;
    float net  = pv - load;
    float sur  = net > 0.0f ? net : 0.0f;
    float def  = net < 0.0f ? -net : 0.0f;
    float g    = (act == EM_ACT_CHARGE && g_req > 0.0f) ? g_req : 0.0f;
    float pv_used = 0.0f, g_used = 0.0f, p_dis = 0.0f, dc_dis = 0.0f;
    /* The inverter's own draw that an empty battery cannot give: from the
     * grid. It runs either way, so every action pays it somewhere. */
    float idle_grid = 0.0f;

    /* Charging: PV surplus and grid charge go through the inverter together,
     * so the loss is taken at their SUM -- 1 kW of grid charge on top of
     * 3 kW of PV costs far less than 1 kW alone. The DC result is split back
     * in proportion so each source can meet its own ceiling: PV may fill to
     * 100 %, the grid only to soc_max. */
    float p_in = sur + g;
    if (p_in > 0.0f) {
        float rate = p_in - loss_chg(c, p_in);
        if (rate > 0.0f) {
            float dc_pv_u = rate * DT_H * (sur / p_in);
            float dc_g_u  = rate * DT_H * (g / p_in);
            /* Saturation: near full the battery takes less (dc_accepted).
             * The cap scales both sources alike, before the room limits. */
            float f = dc_accepted(c, e, rate) / (rate * DT_H);
            if (f > 1.0f) f = 1.0f;
            float room    = c->e_full - e;
            float dc_pv   = dc_pv_u * f < room ? dc_pv_u * f : (room > 0.0f ? room : 0.0f);
            float groom   = c->e_gmax - e - dc_pv;
            float dc_g    = dc_g_u * f < groom ? dc_g_u * f : (groom > 0.0f ? groom : 0.0f);
            /* A capped slot takes proportionally less AC: the battery stops
             * part-way through the quarter hour at the same efficiency. */
            if (dc_pv_u > 0.0f) pv_used = sur * (dc_pv / dc_pv_u);
            if (dc_g_u  > 0.0f) g_used  = g   * (dc_g  / dc_g_u);
            e += dc_pv + dc_g;
            /* Capped -- full, or at soc_max for the grid: the inverter still
             * runs and draws at least its idle, from the surplus that is
             * left, else from the grid. A charge the battery cannot take is
             * no free HOLD. */
            float ac_in = pv_used + g_used;
            if (ac_in < c->idle) {
                float need = c->idle - ac_in, left = sur - pv_used;
                float pv_x = need < left ? need : left;
                pv_used  += pv_x;
                idle_grid = need - pv_x;
            }
        }
        else {
            /* The trickle does not even cover the inverter's own draw: it
             * takes all of it, the battery (or, empty, the grid) the rest. */
            float d = -rate * DT_H, avail = e > c->e_min ? e - c->e_min : 0.0f;
            if (d > avail) { idle_grid = (d - avail) / DT_H; d = avail; }
            pv_used = sur;
            g_used  = g;
            e      -= d;
            dc_dis  = d;
        }
    }

    /* Discharging: only NORMAL, only for a deficit, at most dis_max, and only
     * what is above the floor. When the floor cuts in, solve
     * P + loss(P) = available/dt for the AC power that is still possible. */
    if (act == EM_ACT_NORMAL && def > 0.0f && c->dis_max > 0.0f) {
        float p    = def < c->dis_max ? def : c->dis_max;
        float need = (p + loss_dis(c, p)) * DT_H;
        float avail = e - c->e_min;
        if (avail <= 0.0f) {
            p = 0.0f; need = 0.0f;
            idle_grid = c->idle;
        } else if (need > avail) {
            float r = avail / DT_H;
            p    = dis_solve(c, r);              /* 0: the rest only runs it */
            need = avail;
            if (p <= 0.0f) idle_grid = c->idle - r;
        }
        p_dis  = p;
        dc_dis = need;
        e -= need;
    } else if (p_in <= 0.0f) {
        /* Neither delivering nor taking -- a HOLD, a balanced slot, an
         * empty battery: the inverter still runs, on the battery while it
         * has energy. This is what a HOLD really costs besides the import. */
        float d = c->idle * DT_H, avail = e > c->e_min ? e - c->e_min : 0.0f;
        if (d > avail) { idle_grid = (d - avail) / DT_H; d = avail; }
        dc_dis = d;
        e -= d;
    }

    float grid = load - pv + pv_used + g_used - p_dis + idle_grid;
    o->grid   = grid;
    float fi  = (c->feedin_neg0 && in->price_ct[i] < 0.0f) ? 0.0f : c->feedin;
    o->cost   = (grid > 0.0f ? grid * in->price_ct[i] : grid * fi) * DT_H
              + c->cycle * dc_dis;
    o->p_dis  = p_dis;
    o->g_used = g_used;
    return e;
}

/* Units of work (a slot walked, simulated or not); yields now and then. */
static inline void count_work(const ctx_t *c, uint32_t k)
{
    em_plan_work_t *w = c->w;
    if (!w) return;
    w->work += k;
    if (w->yield && w->work >= w->next_yield) {
        w->next_yield = w->work + EM_PLAN_YIELD_STEPS;
        w->yield();
    }
}

/* One simulated quarter hour: a step of the budget and a unit of work. */
static inline void count_step(const ctx_t *c)
{
    if (!c->w) return;
    c->w->steps++;
    count_work(c, 1);
}

static inline bool over_budget(const ctx_t *c)
{
    if (!c->w) return false;
    uint32_t max = c->w->max_steps ? c->w->max_steps : EM_PLAN_DEF_STEPS;
    if (c->w->steps < max) return false;
    c->w->budget_hit = true;
    return true;
}

/* Is slot i, started at energy e, free of every limit -- no floor, no
 * ceiling, no taper? Then its grid power and cost do not depend on e, and the
 * energy it ends at is e plus a fixed change. delta() uses that: where both
 * the base and the candidate are free, the candidate's slot is the base's
 * shifted, costs the same, and needs no simulation. Over six days most of a
 * comparison is such slots (the battery somewhere in the middle), and this is
 * what keeps a pass affordable on the P4. Exact, not an estimate: the bounds
 * are what slot_step could change at most (AC in or out, before losses). */
static inline void lin_margins(const ctx_t *c, const em_plan_in_t *in, uint16_t i,
                               uint8_t act, float g_req, float e, float *lo, float *hi)
{
    float pv   = in->pv_kw[i] > 0.0f ? in->pv_kw[i] * c->pv_scale : 0.0f;
    float load = in->load_kw[i] > 0.0f ? in->load_kw[i] : 0.0f;
    float net  = pv - load;
    float up   = (net > 0.0f ? net : 0.0f) + (act == EM_ACT_CHARGE && g_req > 0.0f ? g_req : 0.0f);
    /* Not discharging: at most the idle draw, or what a trickle below the
     * inverter's own draw leaves to the battery (a bound, not the value). */
    float down = c->idle > c->lc_knee ? c->idle : c->lc_knee;
    if (act == EM_ACT_NORMAL && net < 0.0f && c->dis_max > 0.0f) {
        float p = -net < c->dis_max ? -net : c->dis_max;
        down = p + loss_dis(c, p);
    }
    *lo = e - down * DT_H - c->e_min - MIN_MOVE_KWH;        /* > 0: clear of the floor   */
    *hi = c->lin_top - MIN_MOVE_KWH - e - up * DT_H;        /* > 0: clear of the ceiling */
}

/* The same for the base and a trajectory shifted by dx, from the margins
 * run() stored with the plan: the comparisons walk most slots of six days
 * this way, so it has to be two compares, not two evaluations of the loss
 * model (profile of 2026-12-04: 7 M of 10 M slot visits). */
static inline bool linear_both(const em_plan_work_t *w, uint16_t i, float dx)
{
    float lo = w->lo[i], hi = w->hi[i];
    return lo > 0.0f && hi > 0.0f && lo + dx > 0.0f && hi - dx > 0.0f;
}

static inline float term_value(const ctx_t *c, float e)
{
    float x = e - c->e_min;
    if (x <= 0.0f) return 0.0f;
    if (!c->term_tab_ok) return x * c->term_per_kwh;
    float f = x / c->term_step;
    if (f >= (float)(TERM_N - 1)) return c->term_tab[TERM_N - 1];
    int   i = (int)f;
    return c->term_tab[i] + (f - (float)i) * (c->term_tab[i + 1] - c->term_tab[i]);
}

/* What one more DC kWh at the end is worth when the battery ends at e: the
 * slope of the end value. The greedy ranks the end among the dear slots by
 * it -- with the table it falls to ~0 where the next day's sun fills the
 * battery anyway. */
static inline float term_slope(const ctx_t *c, float e)
{
    if (!c->term_tab_ok) return c->term_per_kwh;
    float h = c->term_step;
    return (term_value(c, e + h) - term_value(c, e)) / h;
}

/* The whole horizon for the decisions in s[]. Writes grid_kw and cost_ct of
 * every slot and the energy trajectory e[0..n]; returns the total cost
 * including the terminal value. */
static float run(const ctx_t *c, const em_plan_in_t *in, em_slot_plan_t *s,
                 uint16_t n, float *e)
{
    float sum = 0.0f;
    if (c->w) c->w->steps += n;
    count_work(c, n);
    e[0] = c->e0;
    for (uint16_t i = 0; i < n; i++) {
        step_t st;
        e[i + 1] = slot_step(c, in, i, e[i], s[i].act, s[i].charge_kw, &st);
        if (c->w) lin_margins(c, in, i, s[i].act, s[i].charge_kw, e[i], &c->w->lo[i], &c->w->hi[i]);
        s[i].grid_kw = st.grid;
        s[i].cost_ct = st.cost;
        sum += st.cost;
    }
    return sum - term_value(c, e[n]);
}

/* One candidate change: slots j..j2 become (act, g); with `br` set, every
 * slot i in (j2, k) with br[i] becomes HOLD as well (the bridge, see
 * greedy()). j2 > j only for a block charge. */
typedef struct {
    uint16_t    j, k;
    uint8_t     act;
    float       g;
    const bool *br;           /* NULL: no bridge                           */
    uint16_t    j2;           /* last slot of the block, >= j              */
} move_t;

/* Saving (base cost - candidate cost) of a move.
 *
 * Only slots from j on can differ, and -- past the bridge -- only until the
 * candidate's battery energy meets the base trajectory again, typically when
 * both run empty or both fill up. From there every slot is identical, so the
 * loop stops. The saving is accumulated slot by slot rather than as a
 * difference of two totals, so float rounding of a 2000 ct horizon cannot
 * fake a 0.01 ct gain. *sj receives the candidate's slot j, *held the AC
 * energy the bridge keeps in the battery that the base discharged. */
static float delta(const ctx_t *c, const em_plan_in_t *in, const em_slot_plan_t *s,
                   uint16_t n, const float *e, const move_t *m, step_t *sj, float *held,
                   float *gblk)
{
    float d = 0.0f;
    float x = slot_step(c, in, m->j, e[m->j], m->act, m->g, sj);
    uint16_t j2 = m->j2 > m->j ? m->j2 : m->j;
    uint16_t bend = m->br ? m->k : (uint16_t)(j2 + 1);
    d += s[m->j].cost_ct - sj->cost;
    *held = 0.0f;
    *gblk = 0.0f;
    for (uint16_t i = m->j + 1; i < n; i++) {
        uint8_t act = s[i].act;
        float   g   = s[i].charge_kw;
        if (i <= j2) {
            /* The rest of a block charge: what the base discharged there
             * is kept as well. */
            act = m->act; g = m->g;
            float def = in->load_kw[i] - in->pv_kw[i] * c->pv_scale;
            if (def > s[i].grid_kw) *held += (def - s[i].grid_kw) * DT_H;
            step_t st;
            x = slot_step(c, in, i, x, act, g, &st);
            d += s[i].cost_ct - st.cost;
            *gblk += st.g_used * DT_H;
            count_step(c);
            continue;
        }
        if (i < bend && m->br[i]) {
            act = EM_ACT_HOLD;
            /* NORMAL with a deficit: what the base took from the battery
             * is the deficit minus what it imported. */
            float def = in->load_kw[i] - in->pv_kw[i] * c->pv_scale;
            if (def > s[i].grid_kw) *held += (def - s[i].grid_kw) * DT_H;
        } else if (fabsf(x - e[i]) < SAME_E_KWH) {
            /* The base's trajectory again: past the bridge the rest of the
             * horizon is the base's; inside it, this slot is. */
            if (i >= bend) return d;
            x = e[i + 1];
            count_work(c, 1);
            continue;
        } else if (linear_both(c->w, i, x - e[i])) {
            x += e[i + 1] - e[i];       /* same slot, shifted: no cost change */
            count_work(c, 1);
            continue;
        }
        step_t st;
        x = slot_step(c, in, i, x, act, g, &st);
        d += s[i].cost_ct - st.cost;
        count_step(c);
    }
    if (fabsf(x - e[n]) < SAME_E_KWH) return d;
    return d + term_value(c, x) - term_value(c, e[n]);
}

/* The greedy. Returns the number of passes.
 *
 * A pass takes the most expensive slot k that still imports and asks: which
 * single change at an earlier, cheaper slot j saves the most per kWh moved?
 *   HOLD at j   -- j discharges now; keep that energy for later. No
 *                  conversion beyond what the base already pays, so where it
 *                  achieves the same as a grid charge it wins on cost.
 *   CHARGE at j -- one more 0.25 kWh quantum of grid charge.
 * Every candidate is judged by re-simulating the horizon, not by the price
 * pair (j, k): PV that a grid charge displaces is exported at feedin, which
 * makes "charging what the sun would fill anyway" a loss that is simply never
 * accepted.
 *
 * The bridge. Energy added at j is spent at the FIRST slot after j where the
 * battery would otherwise run dry -- with a cheap night between an 18 ct
 * charge and a 45 ct evening, that is the next 20 ct night slot, and the move
 * looks worthless although the plan "charge at 18, keep it, spend it at 45"
 * is the best there is. So each candidate is also tried with HOLD on every
 * slot in (j, k) where the base battery is empty and that is cheaper than k
 * by the spread. Those holds cost (almost) nothing in the base -- there was
 * nothing left to discharge; they only keep the new energy on its way to k.
 * Should one of them turn into an obstacle later (the battery is no longer
 * empty there), release() takes it back.
 *
 * Score: net saving (saving - min_spread * kWh moved) per kWh moved, where
 * "moved" counts everything the move shifts -- the grid charge, the discharge
 * a HOLD or a CHARGE prevents at j, and what the bridge keeps. Counting only
 * the grid charge would let a CHARGE on a discharging slot pass off the
 * implicit HOLD's saving as its own and beat the plain HOLD it contains.
 *
 * The end of the horizon is a slot too (k == n, for_slot EM_FOR_END): the
 * energy left there is worth end_value per kWh, so keeping a kWh out of a
 * cheap slot, or buying one at a very cheap hour, can pay even when nothing
 * inside the horizon imports. This is what "prepare beyond the horizon"
 * means; without it the terminal value could only veto moves, never cause
 * one. It competes like any slot: it is visited in order of its value, so
 * the real expensive slots inside the horizon are served first.
 *
 * A slot k for which nothing pays is set aside; when a round over all
 * importing slots ends with moves accepted, the set-aside slots get another
 * chance, because a later move can open a path to them. */
/* The spread a move for slot k must beat: more when k's price -- or, for the
 * end of the horizon, the horizon's tail -- is only a forecast. */
static inline float spread_for(const ctx_t *c, int k)
{
    return c->spread + (c->fc_from > 0 && k >= c->fc_from ? c->fc_margin : 0.0f);
}

static void greedy(const ctx_t *c, const em_plan_in_t *in, em_slot_plan_t *s,
                   uint16_t n, float *e, uint16_t *it, em_plan_work_t *w)
{
    bool     *done = w->done;           /* [n] is the end of the horizon    */
    bool     *br   = w->br;
    uint16_t *nbr  = w->nbr;            /* nbr[i] = bridge slots in [0, i)  */
    bool     progress = false;
    memset(done, 0, sizeof(w->done));

    while (*it < EM_PLAN_MAX_ITER && !over_budget(c)) {
        int   k  = -1;
        float pk = 0.0f;
        /* Only NORMAL slots: a HOLD or CHARGE slot imports because the
         * plan made it, and no move at an earlier slot can change that. */
        for (uint16_t i = 0; i < n; i++) {
            if (done[i] || s[i].act != EM_ACT_NORMAL || s[i].grid_kw <= IMPORT_EPS_KW) continue;
            if (k < 0 || in->price_ct[i] > pk) { k = i; pk = in->price_ct[i]; }
        }
        /* The end "imports" while the battery ends below full. Its value is
         * per DC kWh with losses and wear already taken off -- a fair, if
         * slightly low, stand-in for an AC price. */
        float tv = term_slope(c, e[n]);
        if (!done[n] && tv > 0.0f && e[n] < c->e_full - MIN_MOVE_KWH &&
            (k < 0 || tv > pk)) {
            k = n; pk = tv;
        }
        if (k < 0) {
            if (!progress) break;
            memset(done, 0, sizeof(w->done));
            progress = false;
            continue;
        }
        (*it)++;

        float spread = spread_for(c, k);
        float lim = pk - spread;        /* j and the bridge must be below   */
        nbr[0] = 0;
        for (uint16_t i = 0; i < (uint16_t)k; i++) {
            /* Empty in the base: NORMAL, importing, and not because the
             * discharge power is at its limit. Testing "e at the floor"
             * instead misses the battery that sits a few Wh above it, too
             * little to run the inverter on. */
            float def = in->load_kw[i] - in->pv_kw[i] * c->pv_scale;
            br[i] = s[i].act == EM_ACT_NORMAL && in->price_ct[i] < lim &&
                    s[i].grid_kw > IMPORT_EPS_KW &&
                    def - s[i].grid_kw < c->dis_max - 1e-3f;
            nbr[i + 1] = (uint16_t)(nbr[i] + br[i]);
        }

        float  best = 0.0f;             /* best net saving per kWh moved    */
        move_t bm   = { 0, 0, EM_ACT_NORMAL, 0.0f, NULL, 0 };
        bool   found = false;

        for (uint16_t j = 0; j < (uint16_t)k; j++) {
            float pj = in->price_ct[j];
            if (!(pj < lim)) continue;

            step_t b;
            (void)slot_step(c, in, j, e[j], s[j].act, s[j].charge_kw, &b);
            float kept = s[j].act == EM_ACT_NORMAL ? b.p_dis * DT_H : 0.0f;
            bool  can_bridge = nbr[k] - nbr[j + 1] > 0;

            move_t cand[8];
            int    nc = 0;
            if (kept >= MIN_ACT_KWH) {
                cand[nc++] = (move_t){ j, (uint16_t)k, EM_ACT_HOLD, 0.0f, NULL, j };
                if (can_bridge)
                    cand[nc++] = (move_t){ j, (uint16_t)k, EM_ACT_HOLD, 0.0f, br, j };
            }
            /* Even at the model's best round trip, a kWh bought at pj comes
             * back worth pk * rt_max minus wear (the end's value has both
             * taken off already). If that is not more than the spread above
             * pj, no simulation is needed to say no. */
            float worth = k == n ? pk : pk * c->rt_max - c->cycle;
            if (c->chg_max > 0.0f && e[j] < c->e_gmax - MIN_MOVE_KWH &&
                (c->max_chg <= 0.0f || pj <= c->max_chg) && pj + spread < worth) {
                float g0 = s[j].act == EM_ACT_CHARGE ? s[j].charge_kw : 0.0f;
                if (g0 < c->chg_max - 1e-4f) {
                    float g = g0 + CHG_Q_KW;
                    if (g > c->chg_max) g = c->chg_max;
                    cand[nc++] = (move_t){ j, (uint16_t)k, EM_ACT_CHARGE, g, NULL, j };
                    if (can_bridge)
                        cand[nc++] = (move_t){ j, (uint16_t)k, EM_ACT_CHARGE, g, br, j };
                    /* The whole slot at once. The inverter's own draw while
                     * charging (~0.1 kW) eats half of a first 0.25 kW step,
                     * so on a slot not yet charging that step never pays --
                     * and the plan bought later at a dearer price what a
                     * full cheap slot would have covered (operator,
                     * 2026-10-25). release() trims what is too much. */
                    if (g < c->chg_max - 1e-4f) {
                        cand[nc++] = (move_t){ j, (uint16_t)k, EM_ACT_CHARGE, c->chg_max, NULL, j };
                        if (can_bridge)
                            cand[nc++] = (move_t){ j, (uint16_t)k, EM_ACT_CHARGE, c->chg_max, br, j };
                    }
                }
                /* A whole cheap run at once. Keeping energy across a bridge
                 * costs the inverter's idle draw for every bridged slot
                 * (em_planner.h), a fixed price that one slot's charge may
                 * not carry alone while the run does -- without this the
                 * plan bought dearer right before the evening instead of in
                 * the cheap night. Only from the start of a run of untouched
                 * slots below the limit, at 1 h and 4 h; release() trims. */
                bool run_start = j == 0 || s[j - 1].act != EM_ACT_NORMAL || !(in->price_ct[j - 1] < lim);
                if (can_bridge && run_start && s[j].act == EM_ACT_NORMAL) {
                    static const uint16_t BLK[2] = { 4, 16 };
                    for (int q = 0; q < 2; q++) {
                        uint16_t j2 = (uint16_t)(j + BLK[q] - 1);
                        if (j2 >= (uint16_t)k) break;
                        bool ok = true;
                        for (uint16_t i = j + 1; i <= j2 && ok; i++)
                            ok = s[i].act == EM_ACT_NORMAL && in->price_ct[i] < lim &&
                                 (c->max_chg <= 0.0f || in->price_ct[i] <= c->max_chg);
                        if (!ok) break;
                        cand[nc++] = (move_t){ j, (uint16_t)k, EM_ACT_CHARGE, c->chg_max, br, j2 };
                    }
                }
            }

            for (int q = 0; q < nc; q++) {
                step_t cs;
                float  held, gblk;
                float  d = delta(c, in, s, n, e, &cand[q], &cs, &held, &gblk);
                float  moved = kept + held;
                if (cand[q].act == EM_ACT_CHARGE) {
                    float gm = (cs.g_used - b.g_used) * DT_H + gblk;
                    /* At least most of a quantum: a battery kept at soc_max
                     * by a HOLD loses its idle draw, and topping that up
                     * every few slots switched the inverter back and forth
                     * for a few Wh each time. */
                    if (gm < 0.8f * EM_PLAN_CHG_QUANTUM_KWH) continue;
                    moved += gm;
                }
                float net = d - spread * moved;
                if (net > MIN_GAIN_CT && net / moved > best) {
                    best = net / moved; bm = cand[q]; found = true;
                }
            }
            /* Out of budget mid-pass: the best move so far was judged
             * exactly like any other, so it may still be taken. */
            if (over_budget(c)) break;
        }

        if (!found) { done[k] = true; continue; }

        /* The first (= most expensive) slot a move was made for is the
         * explanation; later quanta on the same slot keep it. */
        int16_t why = k == n ? EM_FOR_END : (int16_t)k;
        uint16_t j2 = bm.j2 > bm.j ? bm.j2 : bm.j;
        for (uint16_t i = bm.j; i <= j2; i++) {
            s[i].act       = bm.act;
            s[i].charge_kw = bm.act == EM_ACT_CHARGE ? bm.g : 0.0f;
            if (s[i].for_slot == -1) s[i].for_slot = why;
        }
        if (bm.br) {
            for (uint16_t i = j2 + 1; i < bm.k; i++) {
                if (!bm.br[i]) continue;
                s[i].act = EM_ACT_HOLD;
                if (s[i].for_slot == -1) s[i].for_slot = why;
            }
        }
        (void)run(c, in, s, n, e);
        progress = true;
    }
}

/* Take back what no longer pays. Returns true when anything changed.
 *
 * The greedy only ever adds. A move that was right when it was made can be
 * dead weight a few moves later: a bridge that held a 33 ct evening slot
 * while the battery was empty there blocks that slot once a night charge has
 * filled the battery; a hold made before a charge may keep energy nobody
 * needs any more. So every HOLD is tried as NORMAL and every CHARGE one
 * quantum lower (the last quantum makes it a HOLD, which the next round may
 * release in turn). A release is taken when the plan gets no dearer: a hold
 * that changes nothing goes too, because a plan full of no-op holds explains
 * nothing. Best first, one at a time, each judged on the current plan. */
static bool release(const ctx_t *c, const em_plan_in_t *in, em_slot_plan_t *s,
                    uint16_t n, float *e, uint16_t *it)
{
    bool any = false;
    while (*it < EM_PLAN_MAX_ITER && !over_budget(c)) {
        float   best = 0.0f;                  /* d + tolerance, >= 0 goes   */
        int     bj   = -1;
        uint8_t bact = EM_ACT_NORMAL;
        float   bg   = 0.0f;
        for (uint16_t j = 0; j < n; j++) {
            if (s[j].act == EM_ACT_NORMAL) continue;
            move_t m = { j, j, EM_ACT_NORMAL, 0.0f, NULL, j };
            /* "No dearer", float-tolerant -- or, for a charge slot that
             * takes under most of a quantum, worth less than MIN_KEEP_CT:
             * then the whole slot becomes a HOLD at once (still keeping
             * what it kept; the next round may release that in turn). */
            float tol = 1e-3f;
            bool small = false;
            if (s[j].act == EM_ACT_CHARGE) {
                step_t cur;
                (void)slot_step(c, in, j, e[j], s[j].act, s[j].charge_kw, &cur);
                small = cur.g_used * DT_H < 0.8f * EM_PLAN_CHG_QUANTUM_KWH;
            }
            if (small) {
                tol   = MIN_KEEP_CT;
                m.act = EM_ACT_HOLD;
            } else if (s[j].act == EM_ACT_CHARGE) {
                m.g   = s[j].charge_kw - CHG_Q_KW;
                m.act = m.g > 1e-4f ? EM_ACT_CHARGE : EM_ACT_HOLD;
                if (m.act == EM_ACT_HOLD) m.g = 0.0f;
            }
            step_t cs;
            float  held, gblk;
            float  d = delta(c, in, s, n, e, &m, &cs, &held, &gblk);
            if (d + tol >= best) { best = d + tol; bj = j; bact = m.act; bg = m.g; }
        }
        if (bj < 0) break;
        (*it)++;
        s[bj].act       = bact;
        s[bj].charge_kw = bg;
        if (bact == EM_ACT_NORMAL) s[bj].for_slot = -1;
        (void)run(c, in, s, n, e);
        any = true;
    }
    return any;
}

/* Median and lower quartile of the known prices. */
static void price_stats(const em_plan_in_t *in, uint16_t n, float *med, float *p25, float *a)
{
    for (uint16_t i = 0; i < n; i++) {        /* insertion sort: n <= 576, once per plan */
        float v = in->price_ct[i];
        int   j = (int)i - 1;
        while (j >= 0 && a[j] > v) { a[j + 1] = a[j]; j--; }
        a[j + 1] = v;
    }
    *med = (n & 1u) ? a[n / 2] : 0.5f * (a[n / 2 - 1] + a[n / 2]);
    float q = 0.25f * (float)(n - 1);         /* linear interpolation */
    uint16_t k = (uint16_t)q;
    *p25 = k + 1 < n ? a[k] + (q - (float)k) * (a[k + 1] - a[k]) : a[k];
}

static void ctx_init(ctx_t *c, const em_plan_in_t *in, uint16_t n, em_plan_work_t *w)
{
    memset(c, 0, sizeof(*c));

    const float *ld = in->loss_dis, *lc = in->loss_chg;
    if (ld[0] == 0.0f && ld[1] == 0.0f && ld[2] == 0.0f) {
        c->ld[0] = EM_LOSS_DIS_A; c->ld[1] = EM_LOSS_DIS_B; c->ld[2] = EM_LOSS_DIS_C;
    } else {
        for (int i = 0; i < 3; i++) c->ld[i] = sane(ld[i], 0.0f);
    }
    if (lc[0] == 0.0f && lc[1] == 0.0f && lc[2] == 0.0f) {
        c->lc[0] = EM_LOSS_CHG_A; c->lc[1] = EM_LOSS_CHG_B; c->lc[2] = EM_LOSS_CHG_C;
    } else {
        for (int i = 0; i < 3; i++) c->lc[i] = sane(lc[i], 0.0f);
    }
    /* The idle draw never above the loss at the knee: converting a little
     * cannot cost less than converting nothing. */
    c->ld_knee = loss_kw(c->ld, EM_LOSS_KNEE_KW);
    c->lc_knee = loss_kw(c->lc, EM_LOSS_KNEE_KW);
    float idle = isfinite(in->idle_kw) && in->idle_kw > 0.0f ? in->idle_kw : EM_LOSS_IDLE;
    if (idle > c->ld_knee) idle = c->ld_knee;
    if (idle > c->lc_knee) idle = c->lc_knee;
    c->idle = idle > 0.0f ? idle : 0.0f;
    c->sd   = (c->ld_knee - c->idle) / EM_LOSS_KNEE_KW;
    c->sc   = (c->lc_knee - c->idle) / EM_LOSS_KNEE_KW;

    float conf = in->pv_confidence;
    c->pv_scale = (isfinite(conf) && conf > 0.0f) ? (conf > 1.0f ? 1.0f : conf) : 1.0f;
    c->spread   = sane(in->min_spread_ct, 0.0f);
    c->cycle    = sane(in->cycle_cost_ct, 0.0f);
    c->feedin   = isfinite(in->feedin_ct) ? in->feedin_ct : 0.0f;
    c->feedin_neg0 = in->feedin_neg0 != 0;
    c->fc_from   = in->fc_from < n ? in->fc_from : 0;
    c->fc_margin = sane(in->fc_margin_ct, 0.0f);
    c->max_chg   = isfinite(in->max_chg_ct) && in->max_chg_ct > 0.0f ? in->max_chg_ct : 0.0f;
    c->dis_max  = sane(in->dis_kw_max, 0.0f);
    c->chg_max  = sane(in->charge_kw, 0.0f);

    float cap = sane(in->cap_kwh, 0.0f);
    /* F04: a state of charge outside 0..100 % is no state of charge. It used
     * to be clamped (101 or a raw 65535 became 100 %) and the plan then
     * counted on a full battery that nobody had measured. */
    c->battery = cap > 0.0f && em_soc_known(in->soc_pct);
    if (!c->battery) {
        /* No battery to speak of: zero-sized, so the same simulator yields
         * plain PV + load and every move finds nothing to move. */
        c->dis_max = c->chg_max = 0.0f;
        c->idle = 0.0f;
        return;
    }

    float smin = sane(in->soc_min_pct, 0.0f);
    if (smin > 100.0f) smin = 100.0f;
    float smax = isfinite(in->soc_max_pct) ? in->soc_max_pct : 100.0f;
    if (smax > 100.0f) smax = 100.0f;
    if (smax < smin)   smax = smin;
    float soc = in->soc_pct;               /* inside 0..100, see c->battery */

    c->e_full = cap;
    c->e_min  = cap * smin / 100.0f;
    c->e_gmax = cap * smax / 100.0f;
    c->e0     = cap * soc / 100.0f;
    c->lin_top = c->e_gmax;
    if (c->chg_max > 0.0f && cap * EM_TAPER_FROM_PCT / 100.0f < c->lin_top)
        c->lin_top = cap * EM_TAPER_FROM_PCT / 100.0f;

    /* Value of a stored DC kWh after the horizon: delivered at 1 kW (a
     * typical evening load) at the horizon's median price, minus the wear it
     * will cost to get it out. Not a forecast of tomorrow, just "energy in
     * the battery is worth something" -- enough to stop the plan from
     * dumping it in the last slots or from never preparing for the next day.
     * Wear is subtracted so that keeping a kWh and spending it are judged
     * alike; without it, ending full would look cheaper than discharging. */
    float eta_d1 = 1.0f / (1.0f + loss_kw(c->ld, 1.0f));
    float pmed, p25;
    price_stats(in, n, &pmed, &p25, w->sorted);
    float v = eta_d1 * pmed - c->cycle;
    c->term_per_kwh = v > 0.0f ? v : 0.0f;

    /* With the forecast reaching past the prices: the end value is what the
     * energy SAVES afterwards. Run the battery on from each end level through
     * the known PV and load (NORMAL, no grid charge), buy what is missing at
     * the median price, and keep the flat value only for what is still in
     * the battery when the forecast ends. A sunny next day refills the
     * battery by noon: energy carried over is then worth the night's
     * deficit, not its size -- so the plan neither hoards in the evening nor
     * buys for a day the sun will cover (operator, 2026-10-22: "60 kWh today
     * should last two days"). Unknown prices after the horizon are taken at
     * the median of the known ones. What is still stored when even the
     * forecast ends is valued at the LOWER QUARTILE: that far out it most
     * likely replaces a cheap kWh, not an average one -- at the median, a
     * flat price day made holding a full battery through the night look
     * worth it (operator, 2026-10-25: "why hold tonight, there is enough"). */
    uint16_t ext = in->n_ext;
    if (ext > EM_MAX_SLOTS - n) ext = (uint16_t)(EM_MAX_SLOTS - n);
    for (uint16_t i = 0; i < ext; i++)
        if (!isfinite(in->pv_kw[n + i]) || !isfinite(in->load_kw[n + i])) { ext = i; break; }
    if (ext >= 4 && c->e_full > c->e_min + 1e-3f) {
        float v_res = eta_d1 * p25 - c->cycle;
        if (v_res < 0.0f) v_res = 0.0f;
        c->term_step = (c->e_full - c->e_min) / (float)(TERM_N - 1);
        for (int t = 0; t < TERM_N; t++) {
            float e0 = c->e_min + (float)t * c->term_step, e = e0, cost = 0.0f;
            for (uint16_t i = 0; i < ext; i++) {
                step_t st;
                float ne = slot_step(c, in, (uint16_t)(n + i), e, EM_ACT_NORMAL, 0.0f, &st);
                float g  = st.grid;
                cost += (g > 0.0f ? g * pmed : g * c->feedin) * DT_H;
                if (ne < e) cost += c->cycle * (e - ne);
                e = ne;
            }
            float left = e - c->e_min;
            c->term_tab[t] = -cost + (left > 0.0f ? left * v_res : 0.0f);
        }
        /* Relative to an empty battery, and never falling: more energy can
         * always be left unused (float noise aside). */
        float base = c->term_tab[0];
        for (int t = 0; t < TERM_N; t++) {
            c->term_tab[t] -= base;
            if (t && c->term_tab[t] < c->term_tab[t - 1]) c->term_tab[t] = c->term_tab[t - 1];
        }
        c->term_tab_ok = true;
    }

    /* Best round trip the loss model allows, for pruning charge candidates.
     * Scanned rather than derived, so any coefficients work. */
    float bc = 0.0f, bd = 0.0f;
    for (float p = 0.25f; p <= 20.0f; p += 0.25f) {
        float ec = (p - loss_kw(c->lc, p)) / p;
        float ed = p / (p + loss_kw(c->ld, p));
        if (ec > bc) bc = ec;
        if (ed > bd) bd = ed;
    }
    c->rt_max = bc * bd;
}

void em_plan_compute(const em_plan_in_t *in, em_plan_t *out, em_plan_work_t *w)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    for (int i = 0; i < EM_MAX_SLOTS; i++) out->s[i].for_slot = -1;
    if (!in || !w) return;
    out->t0 = in->t0;

    /* The horizon: up to the first slot anything is unknown. A plan across a
     * hole would have to invent the missing numbers. */
    uint16_t n = in->n < EM_MAX_SLOTS ? in->n : EM_MAX_SLOTS;
    for (uint16_t i = 0; i < n; i++) {
        if (!isfinite(in->price_ct[i]) || !isfinite(in->pv_kw[i]) ||
            !isfinite(in->load_kw[i])) {
            n = i;
            break;
        }
    }
    out->n = n;
    if (n == 0) return;

    ctx_t c;
    ctx_init(&c, in, n, w);
    c.w = w;
    w->steps = 0;
    w->budget_hit = false;
    w->work = 0;
    w->next_yield = EM_PLAN_YIELD_STEPS;

    float *e = w->e;
    out->cost_base_ct = run(&c, in, out->s, n, e);   /* all NORMAL */

    if (c.battery) {
        /* Add, then take back what no longer pays, then look again: freeing
         * a slot can open a better move. Each round strictly improves (the
         * greedy) or keeps (release) the cost; the shared pass budget bounds
         * the whole thing. */
        uint16_t it = 0;
        for (int round = 0; round < 4; round++) {
            greedy(&c, in, out->s, n, e, &it, w);
            if (!release(&c, in, out->s, n, e, &it)) break;
        }
        out->iterations = it;
    }

    out->cost_plan_ct = run(&c, in, out->s, n, e);
    out->end_value_ct = term_value(&c, e[n]);
    for (uint16_t i = 0; i < n; i++)
        out->s[i].soc_end = c.battery ? e[i + 1] * 100.0f / c.e_full : 0.0f;
}

/* ------------------ a one-time reserve with a deadline ------------------ */

/* AC energy slot i can take, kWh: the full quarter hour, of slot 0 what is
 * left of it. */
static inline float rsv_slot_kwh(const em_rsv_in_t *in, uint16_t i, float frac0)
{
    return in->charge_kw * DT_H * (i == 0 ? frac0 : 1.0f);
}

uint16_t em_rsv_plan(const em_rsv_in_t *in, uint8_t *chg, em_rsv_out_t *out)
{
    em_rsv_out_t o;
    memset(&o, 0, sizeof(o));
    o.first = o.last = -1;
    o.soc_at_pct = NAN;
    if (in && chg) memset(chg, 0, in->n);
    if (!in || !in->on) goto done;                       /* EM_RSV_OFF */

    o.target_pct = in->target_pct;
    int64_t now = in->now > in->t0 ? in->now : in->t0;
    if (em_rsv_expired(in->until, now)) { o.state = EM_RSV_EXPIRED; goto done; }
    /* F04: an SoC outside 0..100 % is "no data" like NAN -- clamped to 100 %
     * it read "held already" and the reserve was never charged for. */
    if (!(in->cap_kwh > 0.0f) || !em_soc_known(in->soc_pct) || !isfinite(in->target_pct) ||
        !(in->charge_kw > 0.0f) || !in->price_ct) {
        o.state = EM_RSV_NODATA;
        goto done;
    }
    uint16_t n = in->n < EM_MAX_SLOTS ? in->n : EM_MAX_SLOTS;
    if (in->until > in->t0 + (int64_t)n * EM_SLOT_S) { o.state = EM_RSV_PENDING; goto done; }

    /* Slots that end by the deadline. */
    uint16_t nb = (uint16_t)((in->until - in->t0) / EM_SLOT_S);
    if (nb > n) nb = n;
    float frac0 = (float)(in->t0 + EM_SLOT_S - now) / (float)EM_SLOT_S;
    if (frac0 < 0.0f) frac0 = 0.0f;
    if (frac0 > 1.0f) frac0 = 1.0f;

    float eta  = in->eta_chg > 0.0f && in->eta_chg <= 1.0f ? in->eta_chg : 1.0f;
    float smax = isfinite(in->soc_max_pct) && in->soc_max_pct > 0.0f && in->soc_max_pct < 100.0f
                 ? in->soc_max_pct : 100.0f;
    float soc  = in->soc_pct;                            /* inside 0..100, see above */
    /* The upper limit is hard: the charge goes that far and no further. */
    float goal = in->target_pct < smax ? in->target_pct : smax;
    float cap  = isfinite(in->max_chg_ct) && in->max_chg_ct > 0.0f ? in->max_chg_ct : 0.0f;

    /* PV surplus before the deadline, as far as it is counted on. */
    float share = isfinite(in->pv_share) && in->pv_share > 0.0f ? (in->pv_share < 1.0f ? in->pv_share : 1.0f) : 0.0f;
    if (share > 0.0f && in->pv_kw) {
        float sur = 0.0f;
        for (uint16_t i = 0; i < nb; i++) {
            float pv = isfinite(in->pv_kw[i]) ? in->pv_kw[i] : 0.0f;
            float ld = in->load_kw && isfinite(in->load_kw[i]) ? in->load_kw[i] : 0.0f;
            if (pv > ld) sur += (pv - ld) * DT_H * (i == 0 ? frac0 : 1.0f);
        }
        o.pv_kwh = sur * share;
    }

    float per_pct = in->cap_kwh / 100.0f / eta;          /* AC kWh per % SoC */
    float gap  = goal - soc;                             /* % still missing  */
    /* Within half a percent the target counts as held (the same tolerance
     * the regular BYD charge ends on): no charge for the last few Wh. */
    float need = gap > 0.5f ? gap * per_pct - o.pv_kwh : 0.0f;
    if (need < 0.01f) need = 0.0f;
    o.need_kwh = need;

    for (uint16_t i = 0; i < nb; i++) {
        if (!isfinite(in->price_ct[i]) || (cap > 0.0f && in->price_ct[i] > cap)) continue;
        if (rsv_slot_kwh(in, i, frac0) <= 0.0f) continue;
        o.avail++;
    }

    /* Cheapest first until the need is covered. Without a mask of its own
     * (chg == NULL) the choice is remembered as "the last one taken": the
     * next is the cheapest slot after it in (price, index) order. */
    float left = need;
    float lp = -INFINITY;
    int   li = -1;
    while (left > 0.0f) {
        int best = -1;
        for (uint16_t i = 0; i < nb; i++) {
            float p = in->price_ct[i];
            if (!isfinite(p) || (cap > 0.0f && p > cap)) continue;
            if (rsv_slot_kwh(in, i, frac0) <= 0.0f) continue;
            if (p < lp || (p == lp && (int)i <= li)) continue;        /* taken */
            if (best < 0 || p < in->price_ct[best]) best = i;
        }
        if (best < 0) break;                             /* nothing allowed is left */
        lp = in->price_ct[best];
        li = best;
        float k = rsv_slot_kwh(in, (uint16_t)best, frac0);
        if (k > left) k = left;                          /* the last slot ends at the SoC */
        left       -= k;
        o.grid_kwh += k;
        o.cost_ct  += k * in->price_ct[best];
        o.slots++;
        if (chg) chg[best] = 1;
        if (o.first < 0 || best < o.first) o.first = (int16_t)best;
        if (best > o.last) o.last = (int16_t)best;
    }

    /* Where it gets: what is in now plus what is bought and what the sun is
     * counted on for; never above the goal (the charge ends there). */
    float got = soc;                                     /* held already */
    if (gap > 0.5f)
        got = left <= 0.0f ? goal : soc + (o.grid_kwh + o.pv_kwh) / per_pct;
    if (got > goal && gap > 0.5f) got = goal;
    o.soc_at_pct = got;
    /* Not reachable: the allowed slots do not cover the need, or the target
     * lies above the upper limit and the battery is not there already. */
    bool shortfall = left > 0.0f || (goal < in->target_pct && soc < in->target_pct - 0.5f);
    o.state       = shortfall ? EM_RSV_SHORT : EM_RSV_OK;
    o.unreachable = shortfall;
    o.in_force    = true;

done:
    if (out) *out = o;
    return o.slots;
}
