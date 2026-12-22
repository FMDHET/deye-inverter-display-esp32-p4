#include "harness.h"
#include "fakes.h"

#include <stdint.h>
#include <stdlib.h>
#include <time.h>

/* The savings table is what the operator reads as "what did the batteries
 * bring". Two quiet errors from the review (3.5): the day's first quarter
 * hour of charging was missing from the stored energy (the record keeps the
 * SoC at the END of a slot), and a day counted as complete with up to four
 * quarter hours missing, whatever the clock change made of its length. The
 * quarter-hour record and the battery price are faked here. */
#define MALLOC_CAP_SPIRAM (1u << 10)
static void *heap_caps_malloc(size_t n, uint32_t caps) { (void)caps; return malloc(n); }

#include "em_hist.h"
#include "bat_cost.h"
#include "fake_side_flash.h"      /* the stored day results (em_side.c) */

/* ---- the record: every slot from f_first on, unless the test says no ---- */
static int64_t f_first, f_asked_t0;
static int     f_asked_n;
static bool  (*f_has)(int64_t t);                 /* NULL: all recorded   */
static float (*f_soc)(int64_t t);                 /* Deye SoC at the end of slot t */
static float   f_byd_soc = NAN, f_grid_w = 0.0f, f_pv_w = 0.0f, f_house_w = 0.0f, f_price = 30.0f;
static int   (*f_cov)(int64_t t);                 /* NULL or < 0: older record, coverage unknown */
static float (*f_grid)(int64_t t);                /* NULL: f_grid_w        */
static void  (*f_side)(int64_t t, eh_slot_t *o);  /* NULL: no second record; else fills it */
static float (*f_price_at)(int64_t t);            /* NULL: f_price         */

int em_hist_range(int64_t t0, int n, eh_slot_t *out)
{
    int found = 0;
    f_asked_t0 = t0; f_asked_n = n;
    for (int i = 0; i < n; i++) {
        int64_t t = t0 + (int64_t)i * 900;
        memset(&out[i], 0, sizeof(out[i]));
        out[i].act = EH_ACT_NONE;
        out[i].deye_soc = out[i].byd_soc = out[i].deye_bat_w = out[i].grid_w = NAN;
        out[i].pv_w = out[i].house_w = out[i].price_ct = NAN;
        out[i].imp_wh = out[i].exp_wh = out[i].jimp_wh = out[i].jexp_wh = out[i].def_wh = out[i].sur_wh = NAN;
        if (t < f_first || (f_has && !f_has(t))) continue;
        out[i].valid    = true;
        out[i].deye_soc = f_soc ? f_soc(t) : 50.0f;
        out[i].byd_soc  = f_byd_soc;
        out[i].grid_w   = f_grid ? f_grid(t) : f_grid_w;
        int cov = f_cov ? f_cov(t) : -1;
        out[i].cov_known = cov >= 0;
        out[i].cov_s     = cov >= 0 ? (uint16_t)cov : 0;
        out[i].pv_w     = f_pv_w;
        out[i].house_w  = f_house_w;
        out[i].price_ct = f_price_at ? f_price_at(t) : f_price;
        if (f_side) f_side(t, &out[i]);
        found++;
    }
    return found;
}

static bat_cost_status_t f_bc;
void bat_cost_get(bat_cost_status_t *out) { *out = f_bc; }

#include "em_savings.c"

/* Local midnights, Europe/Berlin (set in main). */
#define D_DEC10  1796857200LL    /* 2026-12-10 00:00 CET  */
#define D_MAR29  1774738800LL    /* 2026-03-29 00:00 CET, 23 h long */
#define D_OCT25  1792879200LL    /* 2026-10-25 00:00 CEST, 25 h long */

static em_cfg_t cfg(void)
{
    em_cfg_t c;
    memset(&c, 0, sizeof(c));
    c.deye_kwh = 10.0f;
    c.feedin_ct = 8.0f;
    return c;
}

static void reset(void)
{
    f_first = 0; f_has = NULL; f_soc = NULL; f_cov = NULL; f_grid = NULL; f_side = NULL; f_price_at = NULL;
    side_fresh(2, 2);
    em_side_init();
    f_byd_soc = NAN; f_grid_w = 0.0f; f_pv_w = 0.0f; f_house_w = 0.0f; f_price = 30.0f;
    memset(&f_bc, 0, sizeof(f_bc));
    f_bc.deye.valid = true; f_bc.deye.out_ct = 20.0f; f_bc.deye.eta_d = 1.0f;   /* 20 ct per DC kWh */
    s_done_slot = -1;
}

static const em_sav_day_t *day_at(const em_sav_day_t *d, int n, int64_t t0)
{
    for (int i = 0; i < n; i++) if (d[i].t0 == t0) return &d[i];
    return NULL;
}

/* The review's example: 20 % at midnight, 30 % at 00:15, constant after. */
static float soc_step_dec10(int64_t t) { return t < D_DEC10 ? 20.0f : 30.0f; }

static void test_the_first_quarter_hour_counts(void)
{
    reset();
    f_soc = soc_step_dec10;
    em_cfg_t c = cfg();
    em_savings_tick(D_DEC10 + 3 * 86400 + 600, &c);
    static em_sav_day_t d[EM_SAV_DAYS];
    int n = em_savings_get(d, EM_SAV_DAYS);
    CHECK_I(n, EM_SAV_DAYS);
    const em_sav_day_t *x = day_at(d, n, D_DEC10);
    CHECK(x != NULL);
    if (!x) return;
    CHECK_F(x->stored_ct, 20.0, 0.01);                /* 1 kWh at 20 ct */
    CHECK_I(x->flags & EM_SAV_F_SOC_GAP, 0);
    CHECK_I(x->slots, 96);
    CHECK_I(x->exp_slots, 96);
    CHECK_I(x->due_slots, 96);
    /* The day before ended at 20 %, the day after stayed at 30 %. */
    const em_sav_day_t *y = day_at(d, n, D_DEC10 - 86400), *z = day_at(d, n, D_DEC10 + 86400);
    CHECK(y && z);
    if (y) CHECK_F(y->stored_ct, 0.0, 0.01);
    if (z) CHECK_F(z->stored_ct, 0.0, 0.01);
    /* The read starts one slot before the oldest day. */
    CHECK_I(f_asked_t0, d[0].t0 - 900);
}

static bool no_last_slot_dec9(int64_t t) { return t != D_DEC10 - 900; }
static bool no_evening_dec10(int64_t t)  { return !(t >= D_DEC10 + 20 * 3600 && t < D_DEC10 + 86400); }
static float soc_ramp(int64_t t)         { return 10.0f + (float)((t - D_DEC10) / 900) * 0.5f; }

static void test_a_gap_at_the_day_boundary_is_flagged(void)
{
    static em_sav_day_t d[EM_SAV_DAYS];
    em_cfg_t c = cfg();
    /* Nothing recorded for 23:45 of the day before: the start value is the
     * first one of the day, as it used to be, and the day says "incomplete". */
    reset();
    f_soc = soc_step_dec10;
    f_has = no_last_slot_dec9;
    em_savings_tick(D_DEC10 + 2 * 86400 + 600, &c);
    int n = em_savings_get(d, EM_SAV_DAYS);
    const em_sav_day_t *x = day_at(d, n, D_DEC10), *y = day_at(d, n, D_DEC10 - 86400);
    CHECK(x && y);
    if (!x || !y) return;
    CHECK(x->flags & EM_SAV_F_SOC_GAP);
    CHECK_F(x->stored_ct, 0.0, 0.01);
    CHECK_I(x->slots, 96);                            /* the day itself has all its slots */
    CHECK(y->flags & EM_SAV_F_SOC_GAP);               /* its end value is missing */
    CHECK_I(y->slots, 95);
    /* The display was off from 20:00: the end value is the last one seen. */
    reset();
    f_soc = soc_ramp;
    f_has = no_evening_dec10;
    em_savings_tick(D_DEC10 + 2 * 86400 + 600, &c);
    n = em_savings_get(d, EM_SAV_DAYS);
    x = day_at(d, n, D_DEC10);
    const em_sav_day_t *z = day_at(d, n, D_DEC10 + 86400);
    CHECK(x && z);
    if (!x || !z) return;
    CHECK(x->flags & EM_SAV_F_SOC_GAP);
    CHECK_I(x->slots, 80);
    CHECK_I(x->exp_slots, 96);
    /* from the end of 23:45 the day before (9.5 %) to the end of 19:45 (49.5 %) */
    CHECK_F(x->stored_ct, 0.40 * 10.0 * 20.0, 0.05);
    CHECK(z->flags & EM_SAV_F_SOC_GAP);               /* no adjacent start value */
    /* A battery that is not set up never flags a day. */
    reset();
    f_has = no_last_slot_dec9;
    c.deye_kwh = 0.0f;
    em_savings_tick(D_DEC10 + 2 * 86400 + 600, &c);
    n = em_savings_get(d, EM_SAV_DAYS);
    x = day_at(d, n, D_DEC10);
    CHECK(x != NULL);
    if (x) CHECK_I(x->flags & EM_SAV_F_SOC_GAP, 0);
}

static void test_the_days_length_follows_the_clock_change(void)
{
    static em_sav_day_t d[EM_SAV_DAYS];
    em_cfg_t c = cfg();
    reset();
    f_grid_w = 1000.0f; f_house_w = 1000.0f;
    em_savings_tick(D_MAR29 + 3 * 86400, &c);
    int n = em_savings_get(d, EM_SAV_DAYS);
    const em_sav_day_t *x = day_at(d, n, D_MAR29);
    CHECK(x != NULL);
    if (x) {
        CHECK_I(x->exp_slots, 92);
        CHECK_I(x->slots, 92);
        CHECK_F(x->imp_kwh, 23.0, 0.01);
        CHECK_F(x->cost_ct, 23.0 * 30.0, 0.5);
    }
    x = day_at(d, n, D_MAR29 - 86400);
    CHECK(x != NULL);
    if (x) CHECK_I(x->exp_slots, 96);

    reset();
    f_grid_w = 1000.0f; f_house_w = 1000.0f;
    em_savings_tick(D_OCT25 + 3 * 86400, &c);
    n = em_savings_get(d, EM_SAV_DAYS);
    x = day_at(d, n, D_OCT25);
    CHECK(x != NULL);
    if (x) {
        CHECK_I(x->exp_slots, 100);
        CHECK_I(x->slots, 100);
        CHECK_I(x->due_slots, 100);
        CHECK_F(x->imp_kwh, 25.0, 0.01);
    }
}

static void test_today_counts_what_is_over(void)
{
    static em_sav_day_t d[EM_SAV_DAYS];
    em_cfg_t c = cfg();
    reset();
    f_soc = soc_ramp;
    /* 10:07: 40 quarter hours are over, the 41st is running (not recorded). */
    em_savings_tick(D_DEC10 + 10 * 3600 + 7 * 60, &c);
    int n = em_savings_get(d, EM_SAV_DAYS);
    CHECK_I(n, EM_SAV_DAYS);
    const em_sav_day_t *x = &d[n - 1];
    CHECK_I(x->t0, D_DEC10);
    CHECK_I(x->exp_slots, 96);
    CHECK_I(x->due_slots, 40);
    CHECK_I(x->slots, 40);
    CHECK_I(x->flags & EM_SAV_F_SOC_GAP, 0);
    CHECK_F(x->stored_ct, 0.20 * 10.0 * 20.0, 0.05);  /* 9.5 % -> 29.5 % */
    /* 00:05: nothing of today is over yet. */
    reset();
    em_savings_tick(D_DEC10 + 300, &c);
    n = em_savings_get(d, EM_SAV_DAYS);
    x = &d[n - 1];
    CHECK_I(x->t0, D_DEC10);
    CHECK_I(x->due_slots, 0);
    CHECK_I(x->slots, 0);
    CHECK_I(x->flags, 0);
}

static void test_the_basis_is_reported(void)
{
    em_cfg_t c = cfg();
    reset();
    f_bc.deye.out_ct = 25.0f; f_bc.deye.eta_d = 0.96f;
    c.feedin_neg0 = 1;
    em_savings_tick(D_DEC10 + 5 * 86400, &c);
    em_sav_basis_t b;
    em_savings_basis(&b);
    CHECK_F(b.deye_ct, 24.0, 0.001);
    CHECK(isnan(b.byd_ct));                           /* not priced */
    CHECK_F(b.feedin_ct, 8.0, 0.001);
    CHECK(b.feedin_neg0);
}

/* Review 2.7. Dec 10: a quiet day at 400 W import, except
 *   00:00  one lone 8 kW reading (10 s -> recorded as 15 s): left out
 *   00:15  2 kW, measured for 300 s: counts for five minutes
 *   00:30  2 kW, measured for 840 s: a full quarter hour
 * everything else covered completely. */
static int cov_dec10(int64_t t)
{
    if (t == D_DEC10)        return 15;
    if (t == D_DEC10 + 900)  return 300;
    if (t == D_DEC10 + 1800) return 840;
    return 900;
}
static float grid_dec10(int64_t t)
{
    if (t == D_DEC10) return 8000.0f;
    if (t == D_DEC10 + 900 || t == D_DEC10 + 1800) return 2000.0f;
    return 400.0f;
}

static void test_a_single_reading_is_not_a_quarter_hour(void)
{
    static em_sav_day_t d[EM_SAV_DAYS];
    em_cfg_t c = cfg();
    reset();
    f_cov = cov_dec10; f_grid = grid_dec10;
    f_house_w = 400.0f;
    em_savings_tick(D_DEC10 + 3 * 86400 + 600, &c);
    int n = em_savings_get(d, EM_SAV_DAYS);
    const em_sav_day_t *x = day_at(d, n, D_DEC10);
    CHECK(x != NULL);
    if (!x) return;
    /* 93 full slots at 0.4 kW, 2 kW for 300 s and for a quarter hour; the
     * 8 kW reading adds nothing (it would have been 2 kWh). */
    double want = 93 * 0.4 * 0.25 + 2.0 * 300.0 / 3600.0 + 2.0 * 0.25;
    CHECK_F(x->imp_kwh, want, 0.001);
    CHECK_F(x->cost_ct, want * 30.0, 0.05);
    CHECK_I(x->slots, 95);
    CHECK_I(x->skip_slots, 1);
    CHECK_I(x->part_slots, 1);
    CHECK_I(x->nocov_slots, 0);
    CHECK_I(x->cov_s, 94 * 900 + 300);
    CHECK_I(x->due_slots, 96);
    /* The stored energy does not depend on the coverage. */
    CHECK_I(x->flags & EM_SAV_F_SOC_GAP, 0);

    /* The day after is covered completely. */
    const em_sav_day_t *y = day_at(d, n, D_DEC10 + 86400);
    CHECK(y != NULL);
    if (y) { CHECK_I(y->skip_slots, 0); CHECK_I(y->cov_s, 96 * 900); }
}

static bool only_midnight_dec10(int64_t t) { return t < D_DEC10 || t >= D_DEC10 + 86400 || t == D_DEC10; }
static int  cov_one_reading(int64_t t)     { return t == D_DEC10 ? 15 : 900; }

static void test_one_8kw_reading_in_an_empty_day(void)
{
    static em_sav_day_t d[EM_SAV_DAYS];
    em_cfg_t c = cfg();
    reset();
    f_has = only_midnight_dec10; f_cov = cov_one_reading;
    f_grid_w = 8000.0f; f_house_w = 8000.0f;
    em_savings_tick(D_DEC10 + 3 * 86400 + 600, &c);
    int n = em_savings_get(d, EM_SAV_DAYS);
    const em_sav_day_t *x = day_at(d, n, D_DEC10);
    CHECK(x != NULL);
    if (!x) return;
    CHECK_F(x->imp_kwh, 0.0, 0.0001);                 /* was 2.0 */
    CHECK_F(x->house_kwh, 0.0, 0.0001);
    CHECK_F(x->cost_ct, 0.0, 0.001);
    CHECK_F(x->base_ct, 0.0, 0.001);
    CHECK_I(x->slots, 0);
    CHECK_I(x->skip_slots, 1);
    CHECK_I(x->cov_s, 0);
}

/* Records from before the coverage was kept count as they always did. */
static void test_older_records_count_in_full(void)
{
    static em_sav_day_t d[EM_SAV_DAYS];
    em_cfg_t c = cfg();
    reset();
    f_grid_w = 8000.0f; f_house_w = 8000.0f;
    em_savings_tick(D_DEC10 + 3 * 86400 + 600, &c);
    int n = em_savings_get(d, EM_SAV_DAYS);
    const em_sav_day_t *x = day_at(d, n, D_DEC10);
    CHECK(x != NULL);
    if (!x) return;
    CHECK_F(x->imp_kwh, 96 * 2.0, 0.01);
    CHECK_I(x->slots, 96);
    CHECK_I(x->nocov_slots, 96);
    CHECK_I(x->part_slots, 0);
    CHECK_I(x->skip_slots, 0);
    CHECK_I(x->cov_s, 96 * 900);
}

/* ------------------ second record: energy by direction ------------------ */

/* A fully measured slot with a second record that says what the means say. */
static void side_plain(eh_slot_t *o)
{
    o->side = true;
    o->cov_known = true; o->cov_s = 900;
    for (int q = 0; q < EH_Q_N; q++) o->cov_q[q] = 900;
    float g = o->grid_w * 0.25f, nb = (o->house_w - o->pv_w) * 0.25f;
    o->imp_wh = o->jimp_wh = g > 0 ? g : 0.0f;
    o->exp_wh = o->jexp_wh = g < 0 ? -g : 0.0f;
    o->def_wh = nb > 0 ? nb : 0.0f;
    o->sur_wh = nb < 0 ? -nb : 0.0f;
}

/* Review 2.7: Dec 10, 12:00 -- 2 kW from the grid for half the quarter hour,
 * 2 kW into it for the other half (PV 0 then 3 kW, house 1 kW). The mean is
 * 0 W: the day used to show neither the 7.5 ct paid nor the 2 ct earned. */
static void side_sign_change(int64_t t, eh_slot_t *o)
{
    side_plain(o);
    if (t != D_DEC10 + 12 * 3600) return;
    o->grid_w = 0.0f; o->pv_w = 1500.0f; o->house_w = 1000.0f;       /* the means */
    o->imp_wh = o->jimp_wh = 250.0f;
    o->exp_wh = o->jexp_wh = 250.0f;
    o->def_wh = 125.0f; o->sur_wh = 250.0f;
}

static void test_import_and_export_in_one_quarter_hour(void)
{
    static em_sav_day_t d[EM_SAV_DAYS];
    em_cfg_t c = cfg();
    reset();
    f_side = side_sign_change;
    em_savings_tick(D_DEC10 + 86400 - 600, &c);       /* the day is still running */
    int n = em_savings_get(d, EM_SAV_DAYS);
    const em_sav_day_t *x = day_at(d, n, D_DEC10);
    CHECK(x != NULL);
    if (!x) return;
    CHECK_F(x->imp_kwh, 0.25, 0.0001);
    CHECK_F(x->exp_kwh, 0.25, 0.0001);
    CHECK_F(x->imp_ct, 7.5, 0.001);                   /* 0.25 kWh at 30 ct */
    CHECK_F(x->rev_ct, 2.0, 0.001);                   /* 0.25 kWh at 8 ct  */
    CHECK_F(x->cost_ct, 5.5, 0.001);                  /* was 0             */
    CHECK_F(x->base_ct, 0.125 * 30.0 - 0.25 * 8.0, 0.001);
    CHECK_I(x->split_slots, x->slots);
    CHECK_I(x->part_slots, 0);
    CHECK_I(x->skip_slots, 0);

    /* The same quarter hour WITHOUT a second record (an older slot): the
     * mean of 0 W is all there is, as before. */
    reset();
    f_grid_w = 0.0f; f_pv_w = 1500.0f; f_house_w = 1000.0f;
    em_savings_tick(D_DEC10 + 86400 - 600, &c);
    n = em_savings_get(d, EM_SAV_DAYS);
    x = day_at(d, n, D_DEC10);
    CHECK(x != NULL);
    if (!x) return;
    CHECK_F(x->imp_kwh, 0.0, 0.0001);
    CHECK_F(x->imp_ct, 0.0, 0.001);
    CHECK_I(x->split_slots, 0);
}

/* Review 2.7, its example at Dec 10, 12:00: 450 s all measured with 2 kW of
 * import, then PV missing and 4 kW for 450 s. Import is 0.75 kWh over the
 * grid's own time; the comparison with "no batteries" uses the joint 450 s
 * only (0.25 kWh). The old sum was 3 kW x 450 s = 0.375 kWh. */
static void side_pv_gap(int64_t t, eh_slot_t *o)
{
    side_plain(o);
    if (t != D_DEC10 + 12 * 3600) return;
    o->grid_w = 3000.0f; o->pv_w = 0.0f; o->house_w = 3000.0f;
    o->cov_s = 450;
    o->cov_q[EH_Q_PV] = 450;
    o->imp_wh = 750.0f; o->exp_wh = 0.0f;
    o->jimp_wh = 250.0f; o->jexp_wh = 0.0f;
    o->def_wh = 250.0f; o->sur_wh = 0.0f;
}

static void test_a_missing_pv_does_not_devalue_the_grid(void)
{
    static em_sav_day_t d[EM_SAV_DAYS];
    em_cfg_t c = cfg();
    reset();
    f_side = side_pv_gap;
    em_savings_tick(D_DEC10 + 86400 - 600, &c);
    int n = em_savings_get(d, EM_SAV_DAYS);
    const em_sav_day_t *x = day_at(d, n, D_DEC10);
    CHECK(x != NULL);
    if (!x) return;
    CHECK_F(x->imp_kwh, 0.75, 0.0001);                /* was 0.375 */
    CHECK_F(x->imp_ct, 22.5, 0.001);
    CHECK_F(x->cost_ct, 7.5, 0.001);                  /* 0.25 kWh: same seconds as the baseline */
    CHECK_F(x->base_ct, 7.5, 0.001);
    CHECK_I(x->part_slots, 1);
    int due = x->due_slots;
    CHECK_I(x->cov_grid_s, due * 900);
    CHECK_I(x->cov_pv_s, due * 900 - 450);
    CHECK_I(x->cov_house_s, due * 900);
    CHECK_I(x->cov_s, due * 900 - 450);
}

/* A slot in which grid, PV and house were never measured together: the
 * grid's energy still counts, the comparison leaves the slot out. */
static void side_never_joint(int64_t t, eh_slot_t *o)
{
    side_plain(o);
    if (t != D_DEC10 + 12 * 3600) return;
    o->grid_w = 2000.0f; o->pv_w = NAN; o->house_w = NAN;
    o->cov_s = 0; o->cov_q[EH_Q_PV] = o->cov_q[EH_Q_HOUSE] = 0;
    o->imp_wh = 500.0f; o->exp_wh = 0.0f;
    o->jimp_wh = o->jexp_wh = o->def_wh = o->sur_wh = NAN;
}

static void test_the_grid_alone_still_counts(void)
{
    static em_sav_day_t d[EM_SAV_DAYS];
    em_cfg_t c = cfg();
    reset();
    f_side = side_never_joint;
    em_savings_tick(D_DEC10 + 86400 - 600, &c);
    int n = em_savings_get(d, EM_SAV_DAYS);
    const em_sav_day_t *x = day_at(d, n, D_DEC10);
    CHECK(x != NULL);
    if (!x) return;
    CHECK_F(x->imp_kwh, 0.5, 0.0001);
    CHECK_F(x->imp_ct, 15.0, 0.001);
    CHECK_F(x->cost_ct, 0.0, 0.001);
    CHECK_I(x->skip_slots, 1);
    CHECK_I(x->slots, x->due_slots - 1);
}

/* --------------------- closed days keep their result -------------------- */

/* Second records from Dec 10 on: the firmware that keeps them was installed
 * that night. 1 kW of export all day, the battery 20 % fuller in the end. */
static void side_from_dec10(int64_t t, eh_slot_t *o) { if (t >= D_DEC10) side_plain(o); }
static float soc_dec10_up(int64_t t) { return t < D_DEC10 + 43200 ? 20.0f : 40.0f; }

static void test_a_closed_day_keeps_its_result(void)
{
    static em_sav_day_t d[EM_SAV_DAYS];
    em_cfg_t c = cfg();
    reset();
    f_side = side_from_dec10; f_soc = soc_dec10_up;
    f_grid_w = -1000.0f; f_pv_w = 1000.0f;
    /* During the day nothing is stored. */
    em_savings_tick(D_DEC10 + 86400 - 600, &c);
    CHECK_I(em_side_count(ES_RING_DAY, NULL), 0);
    /* Just after midnight: Dec 10 closes with 8 ct feed-in and 20 ct/kWh. */
    em_savings_tick(D_DEC10 + 86400 + 5, &c);
    CHECK_I(em_side_count(ES_RING_DAY, NULL), 1);
    int n = em_savings_get(d, EM_SAV_DAYS);
    const em_sav_day_t *x = day_at(d, n, D_DEC10), *b = day_at(d, n, D_DEC10 - 86400);
    CHECK(x && b);
    if (!x || !b) return;
    CHECK(x->flags & EM_SAV_F_STORED);
    CHECK_I(x->closed_at, D_DEC10 + 86400 + 5);
    CHECK_F(x->cost_ct, -24.0 * 8.0, 0.01);           /* 24 kWh fed in at 8 ct */
    CHECK_F(x->rev_ct, 24.0 * 8.0, 0.01);
    CHECK_F(x->stored_ct, 2.0 * 20.0, 0.01);          /* 2 kWh at 20 ct        */
    /* The day before was recorded by the older firmware: recomputed, never stored. */
    CHECK(!(b->flags & EM_SAV_F_STORED));
    CHECK_I(b->closed_at, 0);

    /* The next day the operator halves the feed-in tariff, the battery gets
     * dearer, and the display restarts. */
    c.feedin_ct = 4.0f;
    f_bc.deye.out_ct = 30.0f;
    s_done_slot = -1;
    em_side_init();
    em_savings_tick(D_DEC10 + 86400 + 6 * 3600, &c);
    CHECK_I(em_side_count(ES_RING_DAY, NULL), 1);     /* not stored a second time */
    n = em_savings_get(d, EM_SAV_DAYS);
    x = day_at(d, n, D_DEC10); b = day_at(d, n, D_DEC10 - 86400);
    const em_sav_day_t *t = day_at(d, n, D_DEC10 + 86400);
    CHECK(x && b && t);
    if (!x || !b || !t) return;
    CHECK(x->flags & EM_SAV_F_STORED);
    CHECK_F(x->cost_ct, -24.0 * 8.0, 0.01);           /* as it was            */
    CHECK_F(x->stored_ct, 40.0, 0.01);
    CHECK_F(x->feedin_ct, 8.0, 0.001);                /* and what it was valued with */
    CHECK_F(x->v_deye_ct, 20.0, 0.001);
    CHECK(isnan(x->v_byd_ct));
    CHECK_F(x->deye_kwh, 10.0, 0.001);
    CHECK_I(x->slots, 96);
    CHECK_I(x->split_slots, 96);
    CHECK_I(x->cov_grid_s, 96 * 900);
    CHECK_I(x->exp_slots, 96);
    CHECK_I(x->due_slots, 96);
    /* The comparison with the settings of now is there, next to it. */
    CHECK_F(x->now_cost_ct, -24.0 * 4.0, 0.01);
    CHECK_F(x->now_stored_ct, 2.0 * 30.0, 0.01);
    /* The older day and today follow the settings of now. */
    CHECK(!(b->flags & EM_SAV_F_STORED));
    CHECK_F(b->cost_ct, -24.0 * 4.0, 0.01);
    CHECK_F(b->feedin_ct, 4.0, 0.001);
    CHECK_F(b->now_cost_ct, b->cost_ct, 0.001);
    CHECK(!(t->flags & EM_SAV_F_STORED));
    CHECK_F(t->feedin_ct, 4.0, 0.001);
    em_sav_basis_t bs;
    em_savings_basis(&bs);
    CHECK_F(bs.feedin_ct, 4.0, 0.001);
}

/* Only the day that just ended is stored, and only with second records: a
 * day the display slept through, or one from before, is not valued with
 * settings that were never its own. And no area: nothing is stored, the
 * table works as before. */
static void test_what_is_not_stored(void)
{
    static em_sav_day_t d[EM_SAV_DAYS];
    em_cfg_t c = cfg();
    reset();                                          /* no second records at all */
    em_savings_tick(D_DEC10 + 86400 + 5, &c);
    CHECK_I(em_side_count(ES_RING_DAY, NULL), 0);

    reset();                                          /* first look three days later */
    f_side = side_from_dec10;
    em_savings_tick(D_DEC10 + 3 * 86400 + 5, &c);
    CHECK_I(em_side_count(ES_RING_DAY, NULL), 1);     /* Dec 12 only */
    int n = em_savings_get(d, EM_SAV_DAYS);
    const em_sav_day_t *x = day_at(d, n, D_DEC10), *y = day_at(d, n, D_DEC10 + 2 * 86400);
    CHECK(x && y);
    if (x) CHECK(!(x->flags & EM_SAV_F_STORED));
    if (y) CHECK(y->flags & EM_SAV_F_STORED);

    reset();
    side_gone();
    f_side = side_from_dec10;
    em_savings_tick(D_DEC10 + 86400 + 5, &c);
    n = em_savings_get(d, EM_SAV_DAYS);
    x = day_at(d, n, D_DEC10);
    CHECK(x != NULL);
    if (x) { CHECK(!(x->flags & EM_SAV_F_STORED)); CHECK_I(x->slots, 96); }
}

/* The day's last quarter hour is not in the record at the first look after
 * midnight: the result waits one quarter hour rather than be stored short. */
static bool f_tail_there;
static bool tail_dec10(int64_t t) { return t != D_DEC10 + 86400 - 900 || f_tail_there; }

static void test_the_result_waits_for_the_last_slot(void)
{
    static em_sav_day_t d[EM_SAV_DAYS];
    em_cfg_t c = cfg();
    reset();
    f_side = side_from_dec10; f_has = tail_dec10; f_tail_there = false;
    f_grid_w = 1000.0f; f_house_w = 1000.0f;
    em_savings_tick(D_DEC10 + 86400 + 5, &c);
    CHECK_I(em_side_count(ES_RING_DAY, NULL), 0);
    f_tail_there = true;
    em_savings_tick(D_DEC10 + 86400 + 900 + 5, &c);
    CHECK_I(em_side_count(ES_RING_DAY, NULL), 1);
    int n = em_savings_get(d, EM_SAV_DAYS);
    const em_sav_day_t *x = day_at(d, n, D_DEC10);
    CHECK(x != NULL);
    if (x) { CHECK_I(x->slots, 96); CHECK_F(x->imp_kwh, 24.0, 0.001); }
    /* ... and a slot that never comes does not hold the day back for ever */
    reset();
    f_side = side_from_dec10; f_has = tail_dec10; f_tail_there = false;
    em_savings_tick(D_DEC10 + 86400 + 5, &c);
    em_savings_tick(D_DEC10 + 86400 + 900 + 5, &c);
    CHECK_I(em_side_count(ES_RING_DAY, NULL), 1);
}

/* F11, the review's case: 30 ct until 12:00, no price for 12:00-12:15, 10 ct
 * from 12:15 on. The history stores that quarter hour without a price (see
 * test_em_hist); here it must stay unknown in the money: left out of every
 * sum, counted as unpriced -- not valued at 30 ct (the old carried-over
 * price) nor at 10 ct. The energy of the day stays complete. */
static float price_gap_noon(int64_t t)
{
    int64_t noon = D_DEC10 + 12 * 3600;
    return t < noon ? 30.0f : t < noon + 900 ? NAN : 10.0f;
}

static void test_a_quarter_hour_without_a_price_is_unpriced(void)
{
    static em_sav_day_t d[EM_SAV_DAYS];
    em_cfg_t c = cfg();
    reset();
    f_grid_w = 2000.0f; f_pv_w = 0.0f; f_house_w = 2000.0f;   /* 0.5 kWh per quarter hour */
    f_side = side_from_dec10;                         /* recorded by this firmware */
    f_price_at = price_gap_noon;
    em_savings_tick(D_DEC10 + 86400 + 600, &c);
    int n = em_savings_get(d, EM_SAV_DAYS);
    const em_sav_day_t *x = day_at(d, n, D_DEC10);
    CHECK(x != NULL);
    if (!x) return;
    CHECK_I(x->due_slots, 96);
    CHECK_I(x->slots, 95);                            /* the middle one is not counted */
    CHECK_I(x->noprice_slots, 1);
    CHECK_I(x->skip_slots, 0);
    CHECK_I(x->split_slots, 95);
    /* 48 quarter hours at 30 ct, 47 at 10 ct, 0.5 kWh each */
    CHECK_F(x->imp_ct, 48 * 0.5 * 30.0 + 47 * 0.5 * 10.0, 0.01);
    CHECK_F(x->cost_ct, 48 * 0.5 * 30.0 + 47 * 0.5 * 10.0, 0.01);
    CHECK_F(x->imp_kwh, 95 * 0.5, 0.001);
    CHECK_I(x->cov_s, 95 * 900);

    /* The day closes with that and keeps it over a restart (the count lives
     * in the stored result, in bytes build 439 wrote as 0). */
    em_savings_tick(D_DEC10 + 86400 + 900 + 600, &c);
    memset(s_days, 0, sizeof(s_days));
    s_done_slot = -1;
    em_side_init();
    f_price_at = NULL;                                /* "now" every slot has 30 ct ... */
    em_savings_tick(D_DEC10 + 86400 + 2 * 900 + 600, &c);
    n = em_savings_get(d, EM_SAV_DAYS);
    x = day_at(d, n, D_DEC10);
    CHECK(x != NULL);
    if (!x) return;
    CHECK(x->flags & EM_SAV_F_STORED);                /* ... but the stored day is what counts */
    CHECK_I(x->noprice_slots, 1);
    CHECK_I(x->slots, 95);
    CHECK_F(x->cost_ct, 48 * 0.5 * 30.0 + 47 * 0.5 * 10.0, 0.01);
}

int main(void)
{
    setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1);
    tzset();
    RUN(test_the_first_quarter_hour_counts);
    RUN(test_a_gap_at_the_day_boundary_is_flagged);
    RUN(test_the_days_length_follows_the_clock_change);
    RUN(test_today_counts_what_is_over);
    RUN(test_the_basis_is_reported);
    RUN(test_a_single_reading_is_not_a_quarter_hour);
    RUN(test_one_8kw_reading_in_an_empty_day);
    RUN(test_older_records_count_in_full);
    RUN(test_import_and_export_in_one_quarter_hour);
    RUN(test_a_missing_pv_does_not_devalue_the_grid);
    RUN(test_the_grid_alone_still_counts);
    RUN(test_a_closed_day_keeps_its_result);
    RUN(test_what_is_not_stored);
    RUN(test_the_result_waits_for_the_last_slot);
    RUN(test_a_quarter_hour_without_a_price_is_unpriced);
    return t_report("em_savings");
}
