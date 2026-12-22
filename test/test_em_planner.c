#include "harness.h"

/* The energy manager's planner. It decides when the house battery charges
 * from the grid and when it must not discharge -- decisions that cost or save
 * real money every night and that nobody can watch happen: the interesting
 * cases ("the sun would have filled it anyway", "the battery has the energy
 * but would waste it on the cheap afternoon") need a day of prices and
 * weather each. As a pure function they cost microseconds here. */
#include "em_planner.c"
#include "em_byd_grid.h"          /* the regular BYD charge the reserve is OR-ed into */

#include <stdlib.h>
#include <time.h>

static em_plan_in_t in;
static em_plan_t    out;
static em_plan_work_t work;

/* A neutral house: flat 30 ct, no PV, 0.5 kW load, 10 kWh battery at 50 %. */
static void base_in(uint16_t n)
{
    memset(&in, 0, sizeof(in));
    in.t0 = 1792000800;                  /* any quarter hour */
    in.n  = n;
    for (int i = 0; i < EM_MAX_SLOTS; i++) {
        in.price_ct[i] = i < n ? 30.0f : NAN;
        in.pv_kw[i]    = i < n ? 0.0f  : NAN;
        in.load_kw[i]  = i < n ? 0.5f  : NAN;
    }
    in.soc_pct       = 50.0f;
    in.cap_kwh       = 10.0f;
    in.soc_min_pct   = 10.0f;
    in.soc_max_pct   = 90.0f;
    in.charge_kw     = 5.0f;
    in.dis_kw_max    = 5.0f;
    in.min_spread_ct = 2.0f;
    in.cycle_cost_ct = 2.0f;
    in.feedin_ct     = 8.0f;
    in.pv_confidence = 1.0f;
}

static void set(int from, int to, float price, float pv, float load)
{
    for (int i = from; i < to; i++) {
        in.price_ct[i] = price; in.pv_kw[i] = pv; in.load_kw[i] = load;
    }
}

static int count_act(uint8_t act, int from, int to)
{
    int c = 0;
    for (int i = from; i < to; i++) c += out.s[i].act == act;
    return c;
}

static float import_kwh(int from, int to)
{
    float s = 0.0f;
    for (int i = from; i < to; i++)
        if (out.s[i].grid_kw > 0.0f) s += out.s[i].grid_kw * 0.25f;
    return s;
}

/* Invariants every plan must keep, whatever the scenario. */
static void check_invariants(void)
{
    float smin = in.soc_min_pct;
    CHECK(out.cost_plan_ct <= out.cost_base_ct + 1e-3f);
    for (int i = 0; i < out.n; i++) {
        const em_slot_plan_t *p = &out.s[i];
        CHECK(p->act <= EM_ACT_CHARGE);
        CHECK(p->soc_end <= 100.0f + 1e-3f);
        /* Never below the floor -- unless it started there and only PV-less
         * holds kept it, in which case it can only have stayed. */
        float start = in.soc_pct < smin ? in.soc_pct : smin;
        CHECK(p->soc_end >= start - 1e-3f);
        if (p->act == EM_ACT_NORMAL) {
            CHECK_I(p->for_slot, -1);
        } else {
            /* Every move names the later, dearer slot it was made for --
             * or the energy left after the horizon. */
            CHECK(p->for_slot == EM_FOR_END || (p->for_slot > i && p->for_slot < out.n));
            if (p->for_slot > i && p->for_slot < out.n)
                CHECK(in.price_ct[p->for_slot] > in.price_ct[i]);
        }
        if (p->act == EM_ACT_CHARGE)
            CHECK(p->charge_kw > 0.0f && p->charge_kw <= in.charge_kw + 1e-4f);
    }
}

/* ----------------------------- basics --------------------------------- */

static void test_flat_price_plans_nothing(void)
{
    base_in(96);
    em_plan_compute(&in, &out, &work);
    CHECK_I(out.n, 96);
    CHECK_I(count_act(EM_ACT_NORMAL, 0, 96), 96);
    CHECK_F(out.cost_plan_ct, out.cost_base_ct, 1e-3);
    CHECK(out.end_value_ct >= 0.0f);
    check_invariants();
}

static void test_horizon_ends_at_first_nan(void)
{
    base_in(96);
    in.pv_kw[40] = NAN;                     /* the forecast stops here */
    in.price_ct[60] = NAN;
    em_plan_compute(&in, &out, &work);
    CHECK_I(out.n, 40);
    CHECK_I(out.s[40].act, EM_ACT_NORMAL);
    CHECK_I(out.s[40].for_slot, -1);
    CHECK_F(out.s[40].soc_end, 0.0f, 0);

    base_in(96);
    in.price_ct[0] = NAN;                   /* nothing known: nothing planned */
    em_plan_compute(&in, &out, &work);
    CHECK_I(out.n, 0);
    CHECK_I(out.iterations, 0);
}

static void test_no_capacity_plans_nothing(void)
{
    base_in(48);
    set(0, 16, 10.0f, 0.0f, 0.5f);
    set(32, 48, 60.0f, 0.0f, 2.0f);
    in.cap_kwh = 0.0f;
    em_plan_compute(&in, &out, &work);
    CHECK_I(count_act(EM_ACT_NORMAL, 0, 48), 48);
    CHECK_I(out.iterations, 0);
    CHECK_F(out.cost_plan_ct, out.cost_base_ct, 1e-4);
    CHECK_F(out.s[40].grid_kw, 2.0f, 1e-5);   /* the house straight from the grid */
    CHECK_F(out.end_value_ct, 0.0f, 0);

    in.cap_kwh = 10.0f;                       /* unknown SoC: same */
    in.soc_pct = NAN;
    em_plan_compute(&in, &out, &work);
    CHECK_I(count_act(EM_ACT_NORMAL, 0, 48), 48);
}

/* ------------------------- the night charge ---------------------------- */

/* 12 h: night 4 h (18-20 ct, 0.3 kW), day 4 h (22 ct, 0.5 kW), evening 4 h
 * (45 ct, 2 kW). 20 kWh battery standing at its floor. */
static void night_day_evening(float evening_ct)
{
    base_in(48);
    in.cap_kwh = 20.0f;
    in.soc_pct = 10.0f;
    in.charge_kw = 10.0f;
    set(0, 16, 20.0f, 0.0f, 0.3f);
    set(4, 8, 18.0f, 0.0f, 0.3f);         /* the cheapest hour */
    set(16, 32, 22.0f, 0.0f, 0.5f);
    set(32, 48, evening_ct, 0.0f, 2.0f);
}

static void test_cheap_night_charges_for_the_evening(void)
{
    night_day_evening(45.0f);
    em_plan_compute(&in, &out, &work);
    check_invariants();

    /* The evening is served from the battery ... */
    float base_evening = 8.0f;            /* 2 kW x 4 h without a plan */
    CHECK(import_kwh(32, 48) < 0.05f * base_evening);
    /* ... with the energy bought in the cheapest hour only ... */
    CHECK(count_act(EM_ACT_CHARGE, 0, 48) > 0);
    CHECK_I(count_act(EM_ACT_CHARGE, 0, 4) + count_act(EM_ACT_CHARGE, 8, 48), 0);
    /* ... and not more than the evening needs: what is left at the end is
     * a rounding remainder of the 0.25 kWh quantum, not a second evening. */
    CHECK(out.s[47].soc_end < in.soc_min_pct + 3.0f);
    /* The day in between (22 ct) is not worth serving from 18 ct energy
     * after losses and wear, so the charge must be held through it. */
    CHECK(count_act(EM_ACT_HOLD, 16, 32) + count_act(EM_ACT_CHARGE, 16, 32) > 0);
    CHECK(out.cost_plan_ct < out.cost_base_ct - 100.0f);
    for (int i = 0; i < 48; i++)
        if (out.s[i].act == EM_ACT_CHARGE) CHECK(out.s[i].for_slot >= 32);
}

static void test_spread_below_minimum_plans_nothing(void)
{
    /* 18 -> 30 ct pays after losses and wear (about 7 ct/kWh) ... */
    night_day_evening(30.0f);
    em_plan_compute(&in, &out, &work);
    CHECK(count_act(EM_ACT_CHARGE, 0, 48) > 0);

    /* ... but not when the operator asks for 15 ct of spread. */
    night_day_evening(30.0f);
    in.min_spread_ct = 15.0f;
    em_plan_compute(&in, &out, &work);
    CHECK_I(count_act(EM_ACT_NORMAL, 0, 48), 48);
    CHECK_F(out.cost_plan_ct, out.cost_base_ct, 1e-4);
    check_invariants();

    /* And a spread that the losses eat is never worth it, whatever the
     * operator's minimum: 18 ct bought is ~20.3 ct delivered (the inverter's
     * idle draw is paid in every slot, so only the losses on top of it
     * count). */
    night_day_evening(20.0f);
    set(16, 32, 20.0f, 0.0f, 0.5f);
    in.min_spread_ct = 0.0f;
    in.cycle_cost_ct = 0.0f;
    em_plan_compute(&in, &out, &work);
    CHECK_I(count_act(EM_ACT_CHARGE, 0, 48), 0);
}

static void test_morning_sun_makes_night_charge_pointless(void)
{
    /* Same night and evening, but a sunny morning fills the battery before
     * the peak. Charging at night would only push PV into the grid at 8 ct. */
    night_day_evening(45.0f);
    set(16, 32, 30.0f, 7.0f, 0.5f);
    em_plan_compute(&in, &out, &work);
    check_invariants();
    CHECK_I(count_act(EM_ACT_CHARGE, 0, 48), 0);
    CHECK(import_kwh(32, 48) < 0.1f);

    /* Even when the planner only trusts 80 % of that sun. */
    in.pv_confidence = 0.8f;
    em_plan_compute(&in, &out, &work);
    CHECK_I(count_act(EM_ACT_CHARGE, 0, 48), 0);
}

/* Grid charge planned for a slot inside the horizon (not for the end). */
static float charged_for_horizon_kwh(void)
{
    float s = 0.0f;
    for (int i = 0; i < out.n; i++)
        if (out.s[i].act == EM_ACT_CHARGE && out.s[i].for_slot >= 0)
            s += out.s[i].charge_kw * 0.25f;
    return s;
}

static void test_pv_confidence_buys_insurance(void)
{
    /* Sun that covers the evening with room to spare when trusted fully: no
     * grid charge for the evening. Trusted at half it does not, and the
     * night has to make up the rest. (Charges for the END may happen in
     * both: this 12 h horizon has a median of 30 ct, so cheap night energy
     * left over is worth keeping -- that is not what this test is about.) */
    night_day_evening(45.0f);
    set(16, 32, 30.0f, 3.5f, 0.5f);
    em_plan_compute(&in, &out, &work);
    CHECK_F(charged_for_horizon_kwh(), 0.0f, 0);
    CHECK(import_kwh(32, 48) < 0.1f);

    in.pv_confidence = 0.5f;
    em_plan_compute(&in, &out, &work);
    CHECK(charged_for_horizon_kwh() > 1.0f);
    CHECK(import_kwh(32, 48) < 0.1f);
    check_invariants();

    /* An unset confidence (0) is full trust, not "no sun". */
    in.pv_confidence = 0.0f;
    em_plan_compute(&in, &out, &work);
    CHECK_F(charged_for_horizon_kwh(), 0.0f, 0);
}

static void test_end_value_keeps_cheap_energy(void)
{
    /* Nothing inside the horizon imports -- the battery covers it all -- but
     * the night load is small (0.2 kW, the inverter's own 90 W make that 30 %
     * loss) and cheap, while energy kept for tomorrow is worth the median.
     * The plan keeps it: HOLD at the cheap slots, for the end. */
    base_in(32);
    in.soc_pct = 90.0f;
    in.min_spread_ct = 1.0f;
    set(0, 16, 15.0f, 0.0f, 0.2f);
    set(16, 32, 35.0f, 0.0f, 0.5f);
    em_plan_compute(&in, &out, &work);
    check_invariants();
    CHECK(count_act(EM_ACT_HOLD, 0, 16) > 0);
    for (int i = 0; i < 16; i++)
        if (out.s[i].act != EM_ACT_NORMAL) CHECK_I(out.s[i].for_slot, EM_FOR_END);
    CHECK_I(count_act(EM_ACT_HOLD, 16, 32), 0);   /* the dear slots use it */
    CHECK(out.end_value_ct > 0.0f);
}

/* ------------------------------ HOLD ----------------------------------- */

static void test_hold_beats_charge_when_the_energy_is_there(void)
{
    /* 5 kWh usable. Night (28 ct, 0.3 kW), afternoon (30 ct, 1 kW) and the
     * evening (50 ct, 2 kW) would together take 6.8 kWh DC: the battery runs
     * dry in the evening. It has enough for the evening alone -- so the
     * right move is to keep it, not to buy more at 28 ct and lose 15 % of it
     * in the conversion. */
    base_in(20);
    in.soc_pct = 60.0f;
    set(0, 4, 28.0f, 0.0f, 0.3f);
    set(4, 12, 30.0f, 0.0f, 1.0f);
    set(12, 20, 50.0f, 0.0f, 2.0f);
    em_plan_compute(&in, &out, &work);
    check_invariants();
    CHECK_I(count_act(EM_ACT_CHARGE, 0, 20), 0);
    CHECK(count_act(EM_ACT_HOLD, 0, 12) > 0);
    CHECK(import_kwh(12, 20) < 0.05f);
    for (int i = 0; i < 12; i++)
        if (out.s[i].act == EM_ACT_HOLD) CHECK(out.s[i].for_slot >= 12);
    CHECK(out.cost_plan_ct < out.cost_base_ct);
}

static void test_hold_bridges_cheap_afternoon(void)
{
    /* Full battery at noon, flat 30 ct afternoon, 40 ct evening: holding
     * one afternoon slot moves the empty point -- and so the saved energy --
     * into the evening. */
    base_in(32);
    in.soc_pct = 60.0f;                   /* 5 kWh usable */
    set(0, 16, 30.0f, 0.0f, 1.0f);
    set(16, 32, 40.0f, 0.0f, 1.0f);
    em_plan_compute(&in, &out, &work);
    check_invariants();
    CHECK(count_act(EM_ACT_HOLD, 0, 16) > 0);
    CHECK_I(count_act(EM_ACT_CHARGE, 0, 32), 0);
    /* The evening needs 4.4 kWh DC of the 5: all of it from the battery. */
    CHECK(import_kwh(16, 32) < 0.05f);
}

/* ------------------------------ limits --------------------------------- */

static float top_soc(int from, int to)
{
    float top = 0.0f;
    for (int i = from; i < to; i++) if (out.s[i].soc_end > top) top = out.s[i].soc_end;
    return top;
}

static void test_grid_charge_stops_at_soc_max_pv_fills_to_full(void)
{
    /* Night 18 ct, then an evening at 60 ct that needs more than the whole
     * battery. Without sun the grid fills it -- to soc_max and no further. */
    base_in(32);
    in.soc_pct = 10.0f;
    in.charge_kw = 10.0f;
    set(0, 8, 18.0f, 0.0f, 0.3f);
    set(8, 16, 30.0f, 0.0f, 0.5f);
    set(16, 32, 60.0f, 0.0f, 5.0f);
    em_plan_compute(&in, &out, &work);
    check_invariants();
    CHECK(count_act(EM_ACT_CHARGE, 0, 8) > 0);
    CHECK_F(top_soc(0, 32), in.soc_max_pct, 0.01);

    /* With a sunny day in between, the sun may take it to 100 % -- and the
     * night charge leaves exactly the room the sun needs: the grid charge
     * stops below soc_max and almost no PV goes to the grid. */
    set(8, 16, 30.0f, 3.0f, 0.5f);
    em_plan_compute(&in, &out, &work);
    check_invariants();
    CHECK(count_act(EM_ACT_CHARGE, 0, 8) > 0);
    CHECK(top_soc(0, 8) <= in.soc_max_pct + 1e-3f);
    CHECK_F(top_soc(0, 32), 100.0f, 0.01);
    float exported = 0.0f;
    for (int i = 8; i < 16; i++) if (out.s[i].grid_kw < 0.0f) exported -= out.s[i].grid_kw * 0.25f;
    CHECK(exported < 0.25f);                     /* less than one charge quantum */

    /* Above soc_max already: no grid charge, the sun still fills it. */
    in.soc_pct = 95.0f;
    em_plan_compute(&in, &out, &work);
    CHECK_I(count_act(EM_ACT_CHARGE, 0, 32), 0);
    CHECK_F(top_soc(0, 32), 100.0f, 0.01);
}

static void test_soc_min_is_never_undercut(void)
{
    base_in(32);
    in.soc_pct = 30.0f;
    in.soc_min_pct = 20.0f;
    set(0, 32, 40.0f, 0.0f, 3.0f);
    em_plan_compute(&in, &out, &work);
    check_invariants();
    float lo = 100.0f;
    for (int i = 0; i < 32; i++) if (out.s[i].soc_end < lo) lo = out.s[i].soc_end;
    CHECK(lo >= 20.0f - 1e-3f);
    CHECK(lo <  20.5f);                          /* and it does go down to it */

    /* Starting below the floor: no discharge at all. */
    in.soc_pct = 15.0f;
    em_plan_compute(&in, &out, &work);
    for (int i = 0; i < 32; i++) CHECK_F(out.s[i].soc_end, 15.0f, 1e-3);
}

static void test_tiny_load_is_not_worth_the_idle_loss(void)
{
    /* Loss model sanity: below the knee the loss runs from the idle draw
     * (0.05 kW) up to the fit at 0.15 kW (0.09 + 0.004 * 0.0225). */
    base_in(4);
    in.soc_pct = 50.0f;
    set(0, 4, 30.0f, 0.0f, 0.05f);
    em_plan_compute(&in, &out, &work);
    float dc = (50.0f - out.s[3].soc_end) / 100.0f * 10.0f;
    float knee = 0.09f + 0.004f * 0.0225f;
    float loss = EM_LOSS_IDLE + (knee - EM_LOSS_IDLE) / EM_LOSS_KNEE_KW * 0.05f;
    CHECK_F(dc, 4.0f * 0.25f * (0.05f + loss), 1e-4);
    CHECK_F(out.s[0].grid_kw, 0.0f, 1e-5);
}

/* The idle draw does not stop in a HOLD: the Deye only drives its AC output
 * to 0 W and keeps running on the battery (measured 2026-12-04). */
static void test_hold_still_draws_idle(void)
{
    base_in(4);
    in.soc_pct = 50.0f;
    in.idle_kw = 0.06f;
    set(0, 4, 30.0f, 0.0f, 0.5f);
    em_plan_compute(&in, &out, &work);
    /* through the planner's own simulator, a HOLD slot */
    ctx_t c;
    ctx_init(&c, &in, 4, &work);
    step_t st;
    float e = slot_step(&c, &in, 0, 5.0f, EM_ACT_HOLD, 0.0f, &st);
    CHECK_F(5.0f - e, 0.06f * 0.25f, 1e-6);
    CHECK_F(st.grid, 0.5f, 1e-6);                    /* the house from the grid */
    /* empty: the idle draw comes from the grid */
    e = slot_step(&c, &in, 0, c.e_min, EM_ACT_HOLD, 0.0f, &st);
    CHECK_F(e, c.e_min, 1e-6);
    CHECK_F(st.grid, 0.56f, 1e-6);
    e = slot_step(&c, &in, 0, c.e_min, EM_ACT_NORMAL, 0.0f, &st);
    CHECK_F(st.grid, 0.56f, 1e-6);
    /* serving nothing costs the same as holding: no free 0.1 kW in a HOLD */
    set(0, 4, 30.0f, 0.5f, 0.5f);
    float eh = slot_step(&c, &in, 0, 5.0f, EM_ACT_HOLD, 0.0f, &st);
    float en = slot_step(&c, &in, 0, 5.0f, EM_ACT_NORMAL, 0.0f, &st);
    CHECK_F(eh, en, 1e-6);
}

/* The house of 2026-12-04, 09:00: in one dear morning slot the sun just
 * about covers the load. The old model held the battery there for the dear
 * evening -- serving a 10 W gap "cost" its 90 W fixed loss, holding cost
 * nothing -- and the house bought at 98 ct whatever the sun fell short.
 * The battery must simply run there. */
static void test_no_hold_where_the_sun_covers_the_house(void)
{
    for (float gap = 0.005f; gap <= 0.1f; gap += 0.015f) {
        base_in(96);
        in.soc_pct = 40.0f; in.soc_max_pct = 100.0f;
        in.min_spread_ct = 3.0f; in.cycle_cost_ct = 1.17f; in.feedin_ct = 11.0f;
        set(0, 10, 98.0f, 0.0f, 0.7f);               /* dear morning, no sun yet */
        set(10, 11, 98.0f, 0.7f - gap, 0.7f);        /* sun just short of the load */
        set(11, 30, 90.0f, 1.7f, 0.7f);              /* sunny day */
        set(30, 40, 49.0f, 0.0f, 1.0f);              /* cheap night */
        set(40, 96, 106.0f, 0.0f, 1.0f);             /* dear evening */
        em_plan_compute(&in, &out, &work);
        check_invariants();
        CHECK_I(out.s[10].act, EM_ACT_NORMAL);
    }
}

/* --------------------------- randomised -------------------------------- */

static uint32_t rng = 12345;
static float frand(void)
{
    rng = rng * 1664525u + 1013904223u;
    return (float)(rng >> 8) / 16777216.0f;
}

/* Two days that look like Tibber: a night trough, a morning and an evening
 * peak, noise; PV as a bell around noon; load with an evening bump. */
static void realistic_two_days(float pv_peak, float noise)
{
    base_in(EM_MAX_SLOTS);
    in.cap_kwh = 15.0f;
    in.soc_pct = 20.0f + 60.0f * frand();
    in.charge_kw = 6.0f;
    in.pv_confidence = 0.8f;
    for (int i = 0; i < EM_MAX_SLOTS; i++) {
        float h = (float)(i % 96) / 4.0f;
        float p = 25.0f + 6.0f * sinf((h - 9.0f) / 24.0f * 6.2832f)
                + 8.0f * expf(-(h - 19.0f) * (h - 19.0f) / 4.0f)
                + 5.0f * expf(-(h - 7.5f) * (h - 7.5f) / 2.0f)
                - 6.0f * expf(-(h - 13.0f) * (h - 13.0f) / 6.0f);
        in.price_ct[i] = p + noise * (frand() - 0.5f);
        float s = (h - 13.0f) / 3.5f;
        in.pv_kw[i] = h > 6.0f && h < 20.0f ? pv_peak * expf(-s * s) : 0.0f;
        in.load_kw[i] = 0.35f + 0.4f * frand()
                      + 1.5f * expf(-(h - 19.0f) * (h - 19.0f) / 3.0f);
    }
}

static void test_random_scenarios_keep_invariants(void)
{
    for (int r = 0; r < 60; r++) {
        realistic_two_days(8.0f * frand(), 20.0f * frand());
        in.soc_min_pct = 5.0f + 20.0f * frand();
        in.soc_max_pct = in.soc_min_pct + (100.0f - in.soc_min_pct) * frand();
        in.feedin_ct = 10.0f * frand();
        in.min_spread_ct = 5.0f * frand();
        if (r % 7 == 0) in.price_ct[(int)(frand() * 190)] = -5.0f; /* negative price */
        if (r % 2) {
            /* prices for part of it, the forecast for the rest */
            uint16_t np = (uint16_t)(16 + frand() * 120);
            for (int i = np; i < EM_MAX_SLOTS; i++) in.price_ct[i] = NAN;
            in.n = np;
            in.n_ext = (uint16_t)(EM_MAX_SLOTS - np);
        }
        em_plan_compute(&in, &out, &work);
        if (r % 2) CHECK_I(out.n, in.n);
        check_invariants();
        /* Grid charging never lifts the battery above soc_max on its own:
         * a CHARGE slot without PV surplus ends at or below the ceiling,
         * or where it started. */
        for (int i = 0; i < out.n; i++) {
            if (out.s[i].act != EM_ACT_CHARGE) continue;
            float pv = in.pv_kw[i] * 0.8f;
            float before = i ? out.s[i - 1].soc_end : in.soc_pct;
            if (pv <= in.load_kw[i])
                CHECK(out.s[i].soc_end <= fmaxf(in.soc_max_pct, before) + 1e-3f);
        }
    }
}


/* ------------------------- forecast prices and the cap -------------------- */

/* An empty battery, a cheap night (slots 0..15) and a dear evening: the
 * plan charges at night for the evening -- unless the evening's price is a
 * forecast and the margin eats the advantage, or the night is above the
 * operator's cap. */
static void night_and_evening(float night, float evening)
{
    base_in(96);
    in.soc_pct = 10.0f; in.soc_min_pct = 10.0f;
    set(0, 16, night, 0.0f, 0.5f);
    set(16, 64, 24.0f, 0.0f, 0.5f);       /* not worth charging the night for */
    set(64, 84, evening, 0.0f, 1.0f);
    set(84, 96, 24.0f, 0.0f, 0.5f);
}

static void test_forecast_margin(void)
{
    /* 20 -> 38 ct: worth it with 2 ct spread and losses, not with 10 more */
    night_and_evening(20.0f, 30.0f + 8.0f);
    em_plan_compute(&in, &out, &work);
    CHECK(count_act(EM_ACT_CHARGE, 0, 16) > 0);

    night_and_evening(20.0f, 30.0f + 8.0f);
    in.fc_from = 64; in.fc_margin_ct = 10.0f;            /* the evening is a forecast */
    em_plan_compute(&in, &out, &work);
    CHECK_I(count_act(EM_ACT_CHARGE, 0, 96), 0);
    check_invariants();

    /* the same margin while the evening's price is real: charged as before */
    night_and_evening(20.0f, 30.0f + 8.0f);
    in.fc_from = 90; in.fc_margin_ct = 10.0f;
    em_plan_compute(&in, &out, &work);
    CHECK(count_act(EM_ACT_CHARGE, 0, 16) > 0);

    /* a wide advantage survives the margin */
    night_and_evening(10.0f, 60.0f);
    in.fc_from = 64; in.fc_margin_ct = 10.0f;
    em_plan_compute(&in, &out, &work);
    CHECK(count_act(EM_ACT_CHARGE, 0, 16) > 0);

    /* fc_from beyond the horizon or 0: no forecast at all */
    night_and_evening(20.0f, 38.0f);
    in.fc_from = 500; in.fc_margin_ct = 10.0f;
    em_plan_compute(&in, &out, &work);
    CHECK(count_act(EM_ACT_CHARGE, 0, 16) > 0);
}

static void test_charge_cap(void)
{
    night_and_evening(20.0f, 45.0f);
    in.max_chg_ct = 19.9f;                               /* below the night */
    em_plan_compute(&in, &out, &work);
    CHECK_I(count_act(EM_ACT_CHARGE, 0, 96), 0);
    check_invariants();

    night_and_evening(20.0f, 45.0f);
    in.max_chg_ct = 20.0f;                               /* at it: allowed */
    em_plan_compute(&in, &out, &work);
    CHECK(count_act(EM_ACT_CHARGE, 0, 16) > 0);
    for (int i = 0; i < out.n; i++)
        if (out.s[i].act == EM_ACT_CHARGE) CHECK(in.price_ct[i] <= 20.0f);

    /* the cap leaves holding alone: energy that is there is still kept */
    night_and_evening(20.0f, 45.0f);
    in.soc_pct = 40.0f;
    in.max_chg_ct = 5.0f;
    em_plan_compute(&in, &out, &work);
    CHECK_I(count_act(EM_ACT_CHARGE, 0, 96), 0);
    CHECK(count_act(EM_ACT_HOLD, 0, 64) > 0);
}

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

static void test_runtime_full_horizon(void)
{
    /* The work is counted in simulated quarter hours (em_plan_work_t.steps),
     * the same here as on the device, where ~0.4 M take a second. Realistic
     * six-day plans stay far below the budget; noise-like prices may reach it
     * and must then stop close to it with a valid plan. */
    double worst = 0.0;
    uint16_t it_max = 0;
    uint32_t steps_real = 0, steps_adv = 0;
    for (int r = 0; r < 20; r++) {
        realistic_two_days(3.0f + 6.0f * frand(), 6.0f);
        in.soc_pct = 10.0f;
        in.min_spread_ct = 1.0f;
        double t0 = now_ms();
        em_plan_compute(&in, &out, &work);
        double dt = now_ms() - t0;
        if (dt > worst) worst = dt;
        if (out.iterations > it_max) it_max = out.iterations;
        if (work.steps > steps_real) steps_real = work.steps;
        CHECK_I(out.n, EM_MAX_SLOTS);
        CHECK(out.iterations <= EM_PLAN_MAX_ITER);
        CHECK(!work.budget_hit);
        check_invariants();
    }
    /* Adversarial: pure noise prices, no spread, every slot a candidate. */
    for (int r = 0; r < 5; r++) {
        base_in(EM_MAX_SLOTS);
        in.cap_kwh = 20.0f; in.soc_pct = 10.0f; in.charge_kw = 10.0f;
        in.min_spread_ct = 0.0f; in.cycle_cost_ct = 0.0f;
        for (int i = 0; i < EM_MAX_SLOTS; i++) {
            in.price_ct[i] = 5.0f + 60.0f * frand();
            in.load_kw[i]  = 0.2f + 3.0f * frand();
        }
        double t0 = now_ms();
        em_plan_compute(&in, &out, &work);
        double dt = now_ms() - t0;
        if (dt > worst) worst = dt;
        if (out.iterations > it_max) it_max = out.iterations;
        if (work.steps > steps_adv) steps_adv = work.steps;
        /* stops close to the budget: at most one pass's candidate past it */
        CHECK(work.steps <= EM_PLAN_DEF_STEPS + 8u * EM_MAX_SLOTS);
        CHECK(out.cost_plan_ct < out.cost_base_ct);       /* it still found moves */
        check_invariants();
    }
    printf("    em_planner: %d slots, worst %.2f ms here, max %u passes, steps realistic %.2f M, noise %.2f M\n",
           EM_MAX_SLOTS, worst, (unsigned)it_max, steps_real / 1e6, steps_adv / 1e6);
    CHECK(steps_real < EM_PLAN_DEF_STEPS / 2);
}

/* A tight budget stops early with a plan that is still valid and no dearer
 * than doing nothing; the yield hook is called while it works. */
static int yields;
static void count_yield(void) { yields++; }
static void test_budget(void)
{
    realistic_two_days(6.0f, 6.0f);
    in.soc_pct = 10.0f;
    in.min_spread_ct = 1.0f;
    work.max_steps = 0;
    work.yield = count_yield;
    yields = 0;
    em_plan_compute(&in, &out, &work);
    float full = out.cost_plan_ct;
    uint32_t used = work.steps;
    CHECK(!work.budget_hit);
    /* every EM_PLAN_YIELD_STEPS units of work, the skipped slots counted:
     * never a stretch without a yield, whatever steps the budget counts */
    CHECK(work.work >= used);
    CHECK_I(yields, (int)(work.work / EM_PLAN_YIELD_STEPS));

    work.max_steps = used / 4;
    em_plan_compute(&in, &out, &work);
    CHECK(work.budget_hit);
    CHECK(out.cost_plan_ct <= out.cost_base_ct + 1e-3f);
    CHECK(out.cost_plan_ct >= full - 1e-3f);             /* less refined, not better */
    check_invariants();
    work.max_steps = 0;
    work.yield = NULL;
}

/* --------------------------- after the horizon --------------------------- */

static float charged_for_end_kwh(void)
{
    float s = 0.0f;
    for (int i = 0; i < out.n; i++)
        if (out.s[i].act == EM_ACT_CHARGE && out.s[i].for_slot == EM_FOR_END)
            s += out.s[i].charge_kw * 0.25f;
    return s;
}

/* Prices known until midnight only (before Tibber publishes tomorrow): an
 * evening at 40 ct, then a cheap late evening at 10 ct. What the battery
 * should take into the night depends on tomorrow -- the operator's point:
 * "if today's sun makes 60 kWh, that has to last two days", and the other
 * way round: no buying for a day the sun covers anyway. */
static void evening_then_tomorrow(float tomorrow_pv_kw)
{
    base_in(16);
    in.soc_pct = 15.0f;                       /* 1.5 kWh, floor 1 kWh */
    set(0, 8, 40.0f, 0.0f, 0.5f);
    set(8, 16, 10.0f, 0.0f, 0.5f);
    in.n_ext = 96;                            /* tomorrow, no prices yet */
    for (int i = 16; i < 16 + 96; i++) {
        int h = (i - 16) / 4;                 /* hour of tomorrow */
        in.price_ct[i] = NAN;
        in.load_kw[i]  = 0.8f;
        in.pv_kw[i]    = (h >= 6 && h < 18) ? tomorrow_pv_kw : 0.0f;
    }
}

static void test_tomorrows_sun_limits_the_night_charge(void)
{
    /* Cloudy tomorrow: what is bought cheaply tonight saves the median price
     * all day tomorrow -- charge up to soc_max. */
    evening_then_tomorrow(0.0f);
    em_plan_compute(&in, &out, &work);
    check_invariants();
    float cloudy = charged_for_end_kwh();
    CHECK(cloudy > 7.5f);
    CHECK(out.s[15].soc_end > 85.0f);

    /* Sunny tomorrow (4 kW from 6 to 18): the sun refills the battery in the
     * morning, so carried-over energy is worth only the night until the sun
     * comes -- 6 h x 0.8 kW plus losses. Charge for that, not to soc_max. */
    evening_then_tomorrow(4.0f);
    em_plan_compute(&in, &out, &work);
    check_invariants();
    float sunny = charged_for_end_kwh();
    CHECK(sunny > 3.0f);
    CHECK(sunny < 7.0f);
    CHECK(sunny < cloudy - 2.0f);
    CHECK(out.s[15].soc_end > 50.0f && out.s[15].soc_end < 75.0f);

    /* Without the forecast after the horizon (n_ext 0) the end is valued
     * flat, as before: like the cloudy day. */
    evening_then_tomorrow(4.0f);
    in.n_ext = 0;
    em_plan_compute(&in, &out, &work);
    CHECK(charged_for_end_kwh() > 7.5f);

    /* A forecast that stops early counts up to its first gap only; one
     * shorter than an hour is ignored (flat value). */
    evening_then_tomorrow(4.0f);
    in.pv_kw[16 + 2] = NAN;
    em_plan_compute(&in, &out, &work);
    CHECK(charged_for_end_kwh() > 7.5f);
    check_invariants();

    /* Enough in the battery for the night already, sun tomorrow: next to
     * nothing is bought, and the dear evening uses the battery -- no HOLD
     * for the end in the 40 ct slots. */
    evening_then_tomorrow(4.0f);
    in.soc_pct = 70.0f;
    em_plan_compute(&in, &out, &work);
    check_invariants();
    CHECK_I(count_act(EM_ACT_HOLD, 0, 8), 0);
    CHECK(charged_for_end_kwh() < 1.5f);
}

/* ------------------------------ saturation --------------------------- */

static void test_charge_slows_near_full(void)
{
    /* The simulator itself: below EM_TAPER_FROM_PCT the full charge power
     * goes in, above it less, at 100 % only EM_TAPER_END of it. */
    base_in(4);
    in.cap_kwh = 100.0f; in.soc_max_pct = 100.0f;
    ctx_t c;
    ctx_init(&c, &in, 4, &work);
    step_t st;
    CHECK_F(accept_kw(&c, 100.0f), 5.0f * EM_TAPER_END, 1e-4);
    CHECK_F(accept_kw(&c, 95.0f), 3.0f, 1e-4);
    CHECK(isinf(accept_kw(&c, 89.0f)));
    float e50 = slot_step(&c, &in, 0, 50.0f, EM_ACT_CHARGE, 5.0f, &st);
    CHECK(e50 - 50.0f > 1.0f);                    /* ~5 kW minus losses   */
    float e95 = slot_step(&c, &in, 0, 95.0f, EM_ACT_CHARGE, 5.0f, &st);
    /* Starts at 3 kW and slows on: a bit less than 0.75 kWh. */
    CHECK(e95 - 95.0f < 0.75f && e95 - 95.0f > 0.7f);
    CHECK(st.g_used < 5.0f * 0.7f);               /* takes less from the grid */
    /* PV is capped alike. */
    in.pv_kw[0] = 8.0f;
    float pv95 = slot_step(&c, &in, 0, 95.0f, EM_ACT_NORMAL, 0.0f, &st);
    CHECK(fabsf((pv95 - 95.0f) - (e95 - 95.0f)) < 1e-3f);

    /* The plan: half an hour of cheap power and a dear evening. Without the
     * taper half an hour at 10 kW would take 20 kWh from 80 % to 100 %; with
     * it the plan knows the last percent comes slowly -- it does not count
     * them. */
    base_in(24);
    in.cap_kwh = 20.0f;
    in.soc_pct = 80.0f; in.soc_max_pct = 100.0f; in.charge_kw = 10.0f;
    set(0, 2, 15.0f, 0.0f, 0.3f);
    set(2, 8, 30.0f, 0.0f, 0.3f);
    set(8, 24, 45.0f, 0.0f, 3.0f);
    em_plan_compute(&in, &out, &work);
    check_invariants();
    CHECK(count_act(EM_ACT_CHARGE, 0, 2) == 2);
    CHECK(out.s[1].soc_end < 99.0f);
    CHECK(out.s[1].soc_end > 95.0f);
}

/* A long cheap stretch, then a dearer hour, then the expensive evening:
 * the battery is filled in the cheap stretch -- started early enough that
 * the slow end still fits -- not topped up in the dearer hour. */
static void test_fills_early_rather_than_buying_dearer(void)
{
    base_in(48);
    in.cap_kwh = 20.0f; in.soc_pct = 20.0f; in.soc_max_pct = 100.0f;
    in.charge_kw = 10.0f;
    set(0, 16, 18.7f, 0.0f, 0.4f);
    set(16, 20, 21.0f, 0.0f, 0.4f);
    set(20, 48, 27.0f, 0.0f, 3.0f);
    em_plan_compute(&in, &out, &work);
    check_invariants();
    CHECK_I(count_act(EM_ACT_CHARGE, 16, 20), 0);
    CHECK(out.s[15].soc_end > 97.0f);
}

/* § 51 EEG: with feedin_neg0, an export at a negative price earns nothing. */
static void test_no_feed_in_pay_at_negative_prices(void)
{
    base_in(8);
    set(0, 8, -5.0f, 3.0f, 0.5f);         /* 2.5 kW export for 2 h, battery full */
    in.soc_pct = 100.0f;
    em_plan_compute(&in, &out, &work);
    float paid = out.cost_base_ct;
    in.feedin_neg0 = 1;
    em_plan_compute(&in, &out, &work);
    /* the 40 ct are gone -- of 2.5 kW less the full battery's idle draw */
    CHECK_F(out.cost_base_ct - paid, (2.5f - EM_LOSS_IDLE) * 2.0f * 8.0f, 0.1f);
    check_invariants();
    /* a positive price still pays */
    set(0, 8, 5.0f, 3.0f, 0.5f);
    in.feedin_neg0 = 0;
    em_plan_compute(&in, &out, &work);
    paid = out.cost_base_ct;
    in.feedin_neg0 = 1;
    em_plan_compute(&in, &out, &work);
    CHECK_F(out.cost_base_ct, paid, 1e-3f);
}

/* Paid to take energy: an empty battery charges at the negative price for
 * the dear evening. */
static void test_negative_price_charges(void)
{
    base_in(48);
    in.soc_pct = 10.0f;
    set(0, 8, -8.0f, 0.0f, 0.5f);
    set(8, 32, 30.0f, 0.0f, 0.5f);
    set(32, 48, 45.0f, 0.0f, 2.0f);
    in.feedin_neg0 = 1;
    em_plan_compute(&in, &out, &work);
    check_invariants();
    CHECK(count_act(EM_ACT_CHARGE, 0, 8) > 0);
    /* At 30 ct only what the held battery's idle draw takes is bought
     * back (24 slots x 0.05 kW x 0.25 h = 0.3 kWh, for the 45 ct evening),
     * in few slots, not a charge of its own. */
    float topup = 0.0f;
    for (int i = 8; i < 32; i++)
        if (out.s[i].act == EM_ACT_CHARGE) topup += (out.s[i].grid_kw - 0.5f) * 0.25f;
    CHECK(topup < 0.4f);
    CHECK(count_act(EM_ACT_CHARGE, 8, 48) <= 2);
}

/* ------------------- one-time reserve with a deadline ------------------ */

/* "Tomorrow at 07:00 at least 60 % in the BYD": 7.7 kWh, at 30 % now, 2 kW
 * from the grid, 95 % charge efficiency. 24 h of prices at 30 ct with a
 * cheap night (slots 8..15 at 20 ct, of which 10 and 11 at 12 ct) and one
 * cheaper hour AFTER the deadline (slots 40..43 at 5 ct). Deadline: the end
 * of slot 27. */
#define RSV_T0 1792000800LL
static float       rsv_price[96], rsv_pv[96], rsv_load[96];
static uint8_t     rsv_chg[96];
static em_rsv_in_t rsv;
static em_rsv_out_t rsv_out;

static void rsv_base(void)
{
    for (int i = 0; i < 96; i++) { rsv_price[i] = 30.0f; rsv_pv[i] = 0.0f; rsv_load[i] = 0.4f; }
    for (int i = 8; i < 16; i++)  rsv_price[i] = 20.0f;
    rsv_price[10] = rsv_price[11] = 12.0f;
    for (int i = 40; i < 44; i++) rsv_price[i] = 5.0f;
    memset(&rsv, 0, sizeof(rsv));
    rsv.t0 = RSV_T0; rsv.now = RSV_T0; rsv.n = 96;
    rsv.price_ct = rsv_price; rsv.pv_kw = rsv_pv; rsv.load_kw = rsv_load;
    rsv.soc_pct = 30.0f; rsv.cap_kwh = 7.7f; rsv.charge_kw = 2.0f; rsv.eta_chg = 0.95f;
    rsv.on = true; rsv.target_pct = 60.0f; rsv.until = RSV_T0 + 28 * EM_SLOT_S;
    memset(rsv_chg, 0xAA, sizeof(rsv_chg));
    memset(&rsv_out, 0xAA, sizeof(rsv_out));
}

static void test_reserve_takes_the_cheapest_slots_before_the_deadline(void)
{
    rsv_base();
    /* need: 30 % of 7.7 kWh / 0.95 = 2.432 kWh AC = 4.86 slots of 0.5 kWh */
    CHECK_I(em_rsv_plan(&rsv, rsv_chg, &rsv_out), 5);
    CHECK_I(rsv_out.state, EM_RSV_OK);
    CHECK(!rsv_out.unreachable && rsv_out.in_force);
    CHECK_I(rsv_out.slots, 5);
    CHECK_I(rsv_out.avail, 28);
    /* the two 12 ct slots, then the earliest three at 20 ct */
    for (int i = 0; i < 96; i++)
        CHECK_I(rsv_chg[i], i == 8 || i == 9 || i == 10 || i == 11 || i == 12);
    CHECK_I(rsv_out.first, 8);
    CHECK_I(rsv_out.last, 12);
    CHECK_F(rsv_out.need_kwh, 2.4316, 1e-3);
    CHECK_F(rsv_out.grid_kwh, 2.4316, 1e-3);             /* the last slot ends at the SoC */
    CHECK_F(rsv_out.cost_ct, 1.0 * 12.0 + 1.4316 * 20.0, 2e-2);
    CHECK(rsv_out.soc_at_pct >= 60.0f - 1e-3f);
    CHECK_F(rsv_out.soc_at_pct, 60.0, 1e-3);
    /* nothing after the deadline, however cheap */
    for (int i = 28; i < 96; i++) CHECK_I(rsv_chg[i], 0);
    /* while it is in force the BYD is not discharged below the target */
    CHECK_F(em_rsv_floor_pct(&rsv_out, 10.0f), 60.0, 1e-6);
    CHECK_F(em_rsv_floor_pct(&rsv_out, 70.0f), 70.0, 1e-6);

    /* A preview needs no mask and gives the same numbers. */
    em_rsv_out_t p;
    CHECK_I(em_rsv_plan(&rsv, NULL, &p), 5);
    CHECK_F(p.grid_kwh, rsv_out.grid_kwh, 1e-6);
    CHECK_F(p.cost_ct, rsv_out.cost_ct, 1e-4);
    CHECK_I(p.first, 8); CHECK_I(p.last, 12);

    /* Held already: no slot, still in force (the floor keeps it). */
    rsv.soc_pct = 59.8f;
    CHECK_I(em_rsv_plan(&rsv, rsv_chg, &rsv_out), 0);
    CHECK_I(rsv_out.state, EM_RSV_OK);
    CHECK_F(rsv_out.grid_kwh, 0.0, 0);
    rsv.soc_pct = 82.0f;
    CHECK_I(em_rsv_plan(&rsv, rsv_chg, &rsv_out), 0);
    CHECK_I(rsv_out.state, EM_RSV_OK);
    CHECK_F(rsv_out.soc_at_pct, 82.0, 1e-4);
    CHECK_F(em_rsv_floor_pct(&rsv_out, 10.0f), 60.0, 1e-6);

    /* Half of slot 0 is gone: at the cheapest price it still goes first,
     * with half its energy. */
    rsv_base();
    rsv_price[0] = 1.0f;
    rsv.now = RSV_T0 + 450;
    CHECK_I(em_rsv_plan(&rsv, rsv_chg, &rsv_out), 6);    /* 0.25 + 4 x 0.5 + 0.18 */
    CHECK_I(rsv_chg[0], 1);
    CHECK_I(rsv_out.first, 0);
    CHECK_F(rsv_out.grid_kwh, 2.4316, 1e-3);
    CHECK_F(rsv_out.cost_ct, 0.25 * 1.0 + 1.0 * 12.0 + 1.1816 * 20.0, 2e-2);

    /* The sun, as far as it is counted on, is taken off the need -- only
     * what shines before the deadline. */
    rsv_base();
    for (int i = 20; i < 24; i++) rsv_pv[i] = 2.4f;      /* 2 kW surplus for 1 h = 2 kWh */
    for (int i = 60; i < 70; i++) rsv_pv[i] = 5.0f;      /* after it: nothing            */
    em_rsv_plan(&rsv, rsv_chg, &rsv_out);
    CHECK_I(rsv_out.slots, 5);                           /* pv_share 0: no sun counted   */
    rsv.pv_share = 0.5f;
    CHECK_I(em_rsv_plan(&rsv, rsv_chg, &rsv_out), 3);    /* 2.43 - 1.0 = 1.43 kWh        */
    CHECK_F(rsv_out.pv_kwh, 1.0, 1e-4);
    CHECK_F(rsv_out.grid_kwh, 1.4316, 1e-3);
    CHECK_I(rsv_out.state, EM_RSV_OK);
}

static void test_reserve_that_cannot_be_reached_says_so(void)
{
    /* Too little time: the deadline in 45 min, 3 slots of 0.5 kWh. */
    rsv_base();
    rsv.until = RSV_T0 + 3 * EM_SLOT_S;
    CHECK_I(em_rsv_plan(&rsv, rsv_chg, &rsv_out), 3);
    CHECK_I(rsv_out.state, EM_RSV_SHORT);
    CHECK(rsv_out.unreachable && rsv_out.in_force);
    CHECK_F(rsv_out.grid_kwh, 1.5, 1e-5);
    CHECK_F(rsv_out.soc_at_pct, 30.0 + 1.5 * 0.95 / 7.7 * 100.0, 1e-2);   /* 48.5 % */
    CHECK(rsv_out.soc_at_pct < 60.0f);
    for (int i = 0; i < 96; i++) CHECK_I(rsv_chg[i], i < 3);              /* all it may use */
    CHECK_F(em_rsv_floor_pct(&rsv_out, 10.0f), rsv_out.soc_at_pct, 1e-6); /* keeps what it gets */

    /* The price cap is hard: only the two 12 ct slots are allowed. */
    rsv_base();
    rsv.max_chg_ct = 15.0f;
    CHECK_I(em_rsv_plan(&rsv, rsv_chg, &rsv_out), 2);
    CHECK_I(rsv_out.state, EM_RSV_SHORT);
    CHECK_I(rsv_out.avail, 2);
    for (int i = 0; i < 96; i++) CHECK_I(rsv_chg[i], i == 10 || i == 11);
    CHECK_F(rsv_out.soc_at_pct, 30.0 + 1.0 * 0.95 / 7.7 * 100.0, 1e-2);
    /* ... and with every slot above it, nothing is bought at all. */
    rsv.max_chg_ct = 10.0f;
    CHECK_I(em_rsv_plan(&rsv, rsv_chg, &rsv_out), 0);
    CHECK_I(rsv_out.state, EM_RSV_SHORT);
    CHECK_I(rsv_out.avail, 0);
    CHECK_F(rsv_out.soc_at_pct, 30.0, 1e-4);
    CHECK_F(rsv_out.grid_kwh, 0.0, 0);
    /* A cap that allows enough is no obstacle. */
    rsv.max_chg_ct = 20.0f;
    CHECK_I(em_rsv_plan(&rsv, rsv_chg, &rsv_out), 5);
    CHECK_I(rsv_out.state, EM_RSV_OK);
    for (int i = 0; i < 96; i++) if (rsv_chg[i]) CHECK(rsv_price[i] <= 20.0f);

    /* The upper charge limit is hard: 60 % wanted, 50 % allowed. */
    rsv_base();
    rsv.soc_max_pct = 50.0f;
    CHECK_I(em_rsv_plan(&rsv, rsv_chg, &rsv_out), 4);    /* 20 % = 1.62 kWh */
    CHECK_I(rsv_out.state, EM_RSV_SHORT);
    CHECK_F(rsv_out.soc_at_pct, 50.0, 1e-3);
    CHECK_F(rsv_out.target_pct, 60.0, 0);
    CHECK_F(em_rsv_floor_pct(&rsv_out, 10.0f), 50.0, 1e-3);

    /* The charge power is hard: at 0.5 kW the 28 slots give 3.5 kWh -- enough;
     * at 0.3 kW only 2.1 kWh -- not. */
    rsv_base();
    rsv.charge_kw = 0.5f;
    em_rsv_plan(&rsv, rsv_chg, &rsv_out);
    CHECK_I(rsv_out.state, EM_RSV_OK);
    CHECK_I(rsv_out.slots, 20);
    rsv.charge_kw = 0.3f;
    CHECK_I(em_rsv_plan(&rsv, rsv_chg, &rsv_out), 28);
    CHECK_I(rsv_out.state, EM_RSV_SHORT);

    /* A slot without a price is not one to charge in. */
    rsv_base();
    rsv_price[10] = NAN;
    em_rsv_plan(&rsv, rsv_chg, &rsv_out);
    CHECK_I(rsv_chg[10], 0);
    CHECK_I(rsv_out.avail, 27);
    CHECK_I(rsv_out.state, EM_RSV_OK);
}

/* After the deadline, without a reserve, and while the deadline lies beyond
 * the prices: no slot -- the BYD's charge plan is what it is without one. */
static void test_reserve_off_expired_or_pending_changes_nothing(void)
{
    uint8_t regular[96], with[96];
    rsv_base();
    /* the regular BYD grid charge of the same day (em_byd_grid.h) */
    int reg = em_byd_grid_plan(rsv_price, rsv_pv, rsv_load, 96, 2.0f, 2.0f, 0.0f, regular);
    CHECK_I(reg, 4);                                     /* the four 5 ct slots */

    for (int v = 0; v < 6; v++) {
        rsv_base();
        uint8_t want = EM_RSV_OFF;
        switch (v) {
        case 0: rsv.on = false; break;
        case 1: rsv.now = rsv.until; want = EM_RSV_EXPIRED; break;                 /* at the deadline */
        case 2: rsv.now = rsv.until + 3600; rsv.t0 = rsv.now - 300; want = EM_RSV_EXPIRED; break;
        case 3: rsv.until = RSV_T0 + 96 * EM_SLOT_S + 1; want = EM_RSV_PENDING; break;   /* beyond the prices */
        case 4: rsv.soc_pct = NAN; want = EM_RSV_NODATA; break;
        case 5: rsv.cap_kwh = 0.0f; want = EM_RSV_NODATA; break;
        }
        CHECK_I(em_rsv_plan(&rsv, rsv_chg, &rsv_out), 0);
        CHECK_I(rsv_out.state, want);
        CHECK(!rsv_out.unreachable && !rsv_out.in_force);
        CHECK_I(rsv_out.slots, 0);
        CHECK_F(rsv_out.grid_kwh, 0.0, 0);
        CHECK_I(rsv_out.first, -1);
        for (int i = 0; i < 96; i++) with[i] = regular[i] | rsv_chg[i];
        CHECK(memcmp(with, regular, sizeof(regular)) == 0);                        /* identical plan */
        CHECK_F(em_rsv_floor_pct(&rsv_out, 10.0f), 10.0, 0);                       /* no floor either */
    }
    CHECK(em_rsv_expired(1000, 1000));
    CHECK(em_rsv_expired(1000, 1001));
    CHECK(!em_rsv_expired(1000, 999));

    /* A deadline exactly at the end of the prices is within the horizon. */
    rsv_base();
    rsv.until = RSV_T0 + 96 * EM_SLOT_S;
    em_rsv_plan(&rsv, rsv_chg, &rsv_out);
    CHECK_I(rsv_out.state, EM_RSV_OK);
    CHECK_I(rsv_chg[40] + rsv_chg[41] + rsv_chg[42] + rsv_chg[43], 4);             /* now the 5 ct hour */

    /* In force it adds to the regular plan, and only before the deadline. */
    rsv_base();
    em_rsv_plan(&rsv, rsv_chg, &rsv_out);
    for (int i = 0; i < 96; i++) {
        with[i] = regular[i] | rsv_chg[i];
        CHECK_I(with[i], (i >= 8 && i <= 12) || (i >= 40 && i <= 43));
    }
    em_rsv_plan(NULL, NULL, &rsv_out);                   /* no input: off, no crash */
    CHECK_I(rsv_out.state, EM_RSV_OFF);
    em_rsv_plan(&rsv, NULL, NULL);
}

/* The Deye's plan does not know the reserve: em_plan_compute gives the same
 * plan as before, bit for bit, whatever a reserve computes next to it. */
static void test_reserve_leaves_the_deye_plan_alone(void)
{
    static em_plan_t ref;
    night_day_evening(40.0f);
    em_plan_compute(&in, &out, &work);
    ref = out;
    CHECK(count_act(EM_ACT_CHARGE, 0, out.n) > 0);       /* a plan worth comparing */
    rsv_base();
    em_rsv_plan(&rsv, rsv_chg, &rsv_out);
    em_plan_compute(&in, &out, &work);
    CHECK(memcmp(&ref, &out, sizeof(out)) == 0);
}

/* F04: 0 % and 100 % are states of charge. 101, or the 65535 of a register
 * that reads "not implemented", is none -- and is NOT pulled to 100 %: the
 * plan used to count on a full battery that nobody had measured, and the
 * reserve read "held already". */
static void test_soc_outside_0_to_100_is_unknown_not_full(void)
{
    static em_plan_t ref;
    static const float bad[] = { 101.0f, 65535.0f, 100.5f, -0.5f, INFINITY };

    /* a day on which the battery matters: cheap night, dear evening */
    night_day_evening(45.0f);
    in.soc_pct = NAN;
    em_plan_compute(&in, &out, &work);
    ref = out;                                           /* an unknown SoC plans nothing */
    CHECK_I(count_act(EM_ACT_NORMAL, 0, 48), 48);
    CHECK_F(import_kwh(32, 48), 8.0, 1e-3);              /* the evening straight from the grid */
    for (unsigned k = 0; k < sizeof(bad) / sizeof(bad[0]); k++) {
        night_day_evening(45.0f);
        in.soc_pct = bad[k];
        em_plan_compute(&in, &out, &work);
        CHECK(memcmp(&ref, &out, sizeof(out)) == 0);     /* exactly as for an unknown SoC */
        CHECK_F(import_kwh(32, 48), 8.0, 1e-3);          /* not served from a battery "at 100 %" */
        CHECK_I(out.iterations, 0);
        CHECK_F(out.s[0].soc_end, 0.0, 0);
    }

    /* 100 %: a value -- the evening comes out of the full battery */
    night_day_evening(45.0f);
    in.soc_pct = 100.0f;
    em_plan_compute(&in, &out, &work);
    check_invariants();
    CHECK(import_kwh(32, 48) < 0.4f);
    CHECK_I(count_act(EM_ACT_CHARGE, 0, 48), 0);
    CHECK(out.s[0].soc_end > 95.0f && out.s[0].soc_end <= 100.0f);
    /* 0 %: a value -- the empty battery is charged in the cheap hour */
    night_day_evening(45.0f);
    in.soc_pct = 0.0f;
    em_plan_compute(&in, &out, &work);
    check_invariants();
    CHECK(count_act(EM_ACT_CHARGE, 0, 48) > 0);
    CHECK(import_kwh(32, 48) < 0.05f * 8.0f);
    CHECK(out.s[0].soc_end >= 0.0f && out.s[0].soc_end < 30.0f);

    /* the reserve: no data, never "reached already" */
    for (unsigned k = 0; k < sizeof(bad) / sizeof(bad[0]); k++) {
        rsv_base();
        rsv.soc_pct = bad[k];
        CHECK_I(em_rsv_plan(&rsv, rsv_chg, &rsv_out), 0);
        CHECK_I(rsv_out.state, EM_RSV_NODATA);
        CHECK(!rsv_out.in_force && !rsv_out.unreachable);
        CHECK(isnan(rsv_out.soc_at_pct));
        for (int i = 0; i < 96; i++) CHECK_I(rsv_chg[i], 0);
        CHECK_F(em_rsv_floor_pct(&rsv_out, 10.0f), 10.0, 0);
    }
    rsv_base();
    rsv.soc_pct = 100.0f;                                /* really full: held, no slot */
    CHECK_I(em_rsv_plan(&rsv, rsv_chg, &rsv_out), 0);
    CHECK_I(rsv_out.state, EM_RSV_OK);
    CHECK_F(rsv_out.soc_at_pct, 100.0, 1e-4);
    rsv_base();
    rsv.soc_pct = 0.0f;                                  /* really empty: 60 % of 7.7 kWh / 0.95 = 4.86 kWh */
    CHECK_I(em_rsv_plan(&rsv, rsv_chg, &rsv_out), 10);
    CHECK_I(rsv_out.state, EM_RSV_OK);
    CHECK_F(rsv_out.grid_kwh, 4.8632, 1e-3);
    CHECK_F(rsv_out.soc_at_pct, 60.0, 1e-3);
}

/* B2: the reserve's charge slots as windows -- two cheap quarter hours apart
 * are two windows, not one span from the first to the last. */
static void test_rsv_windows_are_listed_one_by_one(void)
{
    uint8_t m[20] = { 0 };
    int64_t f[3], t[3];
    CHECK_I(em_rsv_windows(m, 20, 1000 * 900, f, t, 3), 0);
    CHECK_I(em_rsv_windows(NULL, 20, 0, f, t, 3), 0);
    m[2] = m[3] = 1; m[10] = 1; m[19] = 1;
    CHECK_I(em_rsv_windows(m, 20, 1000 * 900, f, t, 3), 3);
    CHECK(f[0] == 1002 * 900 && t[0] == 1004 * 900);
    CHECK(f[1] == 1010 * 900 && t[1] == 1011 * 900);
    CHECK(f[2] == 1019 * 900 && t[2] == 1020 * 900);          /* a run that ends with the table */
    /* more runs than room: all are counted, the first `max` listed */
    m[14] = 1;
    f[1] = t[1] = -1;
    CHECK_I(em_rsv_windows(m, 20, 0, f, t, 1), 4);
    CHECK(f[0] == 2 * 900 && t[0] == 4 * 900);
    CHECK(f[1] == -1 && t[1] == -1);
    /* one run over everything */
    memset(m, 1, sizeof(m));
    CHECK_I(em_rsv_windows(m, 20, 0, f, t, 3), 1);
    CHECK(f[0] == 0 && t[0] == 20 * 900);
    CHECK_I(em_rsv_windows(m, 20, 0, NULL, NULL, 0), 1);
}

int main(void)
{
    RUN(test_reserve_takes_the_cheapest_slots_before_the_deadline);
    RUN(test_reserve_that_cannot_be_reached_says_so);
    RUN(test_reserve_off_expired_or_pending_changes_nothing);
    RUN(test_reserve_leaves_the_deye_plan_alone);
    RUN(test_no_feed_in_pay_at_negative_prices);
    RUN(test_negative_price_charges);
    RUN(test_flat_price_plans_nothing);
    RUN(test_horizon_ends_at_first_nan);
    RUN(test_no_capacity_plans_nothing);
    RUN(test_cheap_night_charges_for_the_evening);
    RUN(test_spread_below_minimum_plans_nothing);
    RUN(test_morning_sun_makes_night_charge_pointless);
    RUN(test_pv_confidence_buys_insurance);
    RUN(test_end_value_keeps_cheap_energy);
    RUN(test_hold_beats_charge_when_the_energy_is_there);
    RUN(test_hold_bridges_cheap_afternoon);
    RUN(test_grid_charge_stops_at_soc_max_pv_fills_to_full);
    RUN(test_soc_min_is_never_undercut);
    RUN(test_tiny_load_is_not_worth_the_idle_loss);
    RUN(test_hold_still_draws_idle);
    RUN(test_no_hold_where_the_sun_covers_the_house);
    RUN(test_tomorrows_sun_limits_the_night_charge);
    RUN(test_charge_slows_near_full);
    RUN(test_fills_early_rather_than_buying_dearer);
    RUN(test_random_scenarios_keep_invariants);
    RUN(test_runtime_full_horizon);
    RUN(test_budget);
    RUN(test_forecast_margin);
    RUN(test_charge_cap);
    RUN(test_rsv_windows_are_listed_one_by_one);
    RUN(test_soc_outside_0_to_100_is_unknown_not_full);
    return t_report("em_planner");
}
