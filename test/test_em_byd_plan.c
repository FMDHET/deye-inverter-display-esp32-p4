#include "harness.h"

/* The BYD keeps its energy for the dearest hours before the next sun. */
#include "em_byd_plan.h"
#include "em_byd_grid.h"
#include "em_thr.h"

static float pr[96], pv[96], ld[96];
static uint8_t blk[96];

static void evening(void)
{
    /* 16:00 .. 16:00 next day in quarter hours: afternoon 25 ct, evening
     * 17-21 h 45 ct, night 20 ct, sun from 9 h (slot 68) */
    for (int i = 0; i < 96; i++) {
        pr[i] = 25; pv[i] = 0; ld[i] = 0.8f;
        if (i >= 4 && i < 20) pr[i] = 45;
        if (i >= 20) pr[i] = 20;
        if (i >= 68) { pv[i] = 4.0f; pr[i] = 18; }
    }
}

static void test_keeps_it_for_the_evening(void)
{
    evening();
    /* 2 kWh: 0.8 kW x 0.25 h = 0.2 kWh per slot -> 10 evening slots */
    float p = em_byd_plan(pr, pv, ld, 96, 2.0f, 2.0f, blk);
    CHECK_F(p, 45, 0);
    int blocked_af = 0, blocked_ev = 0, blocked_night = 0, blocked_sun = 0;
    for (int i = 0; i < 4; i++) blocked_af += blk[i];
    for (int i = 4; i < 20; i++) blocked_ev += blk[i];
    for (int i = 20; i < 68; i++) blocked_night += blk[i];
    for (int i = 68; i < 96; i++) blocked_sun += blk[i];
    CHECK_I(blocked_af, 4);            /* the cheap afternoon waits          */
    CHECK_I(blocked_ev, 6);            /* 10 of 16 evening slots are served  */
    CHECK_I(blocked_night, 48);
    CHECK_I(blocked_sun, 0);           /* past the refill nothing is blocked */
}

static void test_enough_energy_blocks_nothing(void)
{
    evening();
    float p = em_byd_plan(pr, pv, ld, 96, 50.0f, 2.0f, blk);
    CHECK(isnan(p));
    int b = 0;
    for (int i = 0; i < 96; i++) b += blk[i];
    CHECK_I(b, 0);
}

static void test_no_energy_blocks_nothing(void)
{
    evening();
    CHECK(isnan(em_byd_plan(pr, pv, ld, 96, 0.0f, 2.0f, blk)));
    int b = 0;
    for (int i = 0; i < 96; i++) b += blk[i];
    CHECK_I(b, 0);
}

static void test_surplus_slots_never_blocked(void)
{
    evening();
    for (int i = 0; i < 2; i++) pv[i] = 1.0f;     /* 0.2 kW surplus, not a refill */
    em_byd_plan(pr, pv, ld, 96, 1.0f, 2.0f, blk);
    CHECK_I(blk[0], 0);
    CHECK_I(blk[1], 0);
    CHECK_I(blk[2], 1);
}


/* ------------------------------------------------ the BYD's grid charge */
static uint8_t chg[200];

static void test_grid_charge_takes_the_cheapest_quarter_hours(void)
{
    evening();
    /* 2 kWh at 2 kW: 0.5 kWh per slot -> 4 slots, the 18 ct morning has
     * sun (surplus 3.2 kW x 7 h = 22 kWh) -> nothing needed at all */
    CHECK_I(em_byd_grid_plan(pr, pv, ld, 96, 2.0f, 2.0f, 0.0f, chg), 0);

    for (int i = 0; i < 96; i++) pv[i] = 0.0f;           /* a winter day */
    for (int i = 40; i < 44; i++) pr[i] = 15.0f;         /* the cheapest hour */
    int n = em_byd_grid_plan(pr, pv, ld, 96, 2.0f, 2.0f, 0.0f, chg);
    CHECK_I(n, 4);
    for (int i = 40; i < 44; i++) CHECK_I(chg[i], 1);

    /* 2.1 kWh: one more slot, the next cheapest (18 ct, the earliest) */
    n = em_byd_grid_plan(pr, pv, ld, 96, 2.1f, 2.0f, 0.0f, chg);
    CHECK_I(n, 5);
    CHECK_I(chg[68], 1);
    int other = 0;
    for (int i = 0; i < 96; i++) if (i < 40 || i >= 44) other += chg[i];
    CHECK_I(other, 1);
}

static void test_grid_charge_respects_the_cap_and_the_window(void)
{
    evening();
    for (int i = 0; i < 96; i++) pv[i] = 0.0f;
    /* cap 19 ct: only the 18 ct slots qualify */
    int n = em_byd_grid_plan(pr, pv, ld, 96, 7.7f, 2.0f, 19.0f, chg);
    CHECK_I(n, 16);                                      /* 15.4 kWh / 0.5 -> 16 */
    for (int i = 0; i < 96; i++) if (chg[i]) CHECK(pr[i] <= 19.0f);
    /* cap below everything: nothing */
    CHECK_I(em_byd_grid_plan(pr, pv, ld, 96, 2.0f, 2.0f, 10.0f, chg), 0);
    /* nothing to do */
    CHECK_I(em_byd_grid_plan(pr, pv, ld, 96, 0.0f, 2.0f, 0.0f, chg), 0);
    CHECK_I(em_byd_grid_plan(pr, pv, ld, 96, NAN, 2.0f, 0.0f, chg), 0);

    /* only the next 24 h count, however cheap the day after is */
    static float p2[200], v2[200], l2[200];
    for (int i = 0; i < 200; i++) { p2[i] = i < 96 ? 30.0f : 5.0f; v2[i] = 0; l2[i] = 0.5f; }
    n = em_byd_grid_plan(p2, v2, l2, 200, 1.0f, 2.0f, 0.0f, chg);
    CHECK_I(n, 2);
    for (int i = 96; i < 200; i++) CHECK_I(chg[i], 0);
    CHECK_I(chg[0] + chg[1], 2);                         /* equal prices: the earliest */
}

/* ------------------------------------------------ charge below X ct */
static void test_threshold(void)
{
    bool full = false;
    CHECK(em_thr_want(true, 30.0f, 29.99f, 50.0f, 100.0f, &full));     /* below: charge */
    CHECK(!em_thr_want(true, 30.0f, 30.0f, 50.0f, 100.0f, &full));     /* at it: not    */
    CHECK(!em_thr_want(false, 30.0f, 10.0f, 50.0f, 100.0f, &full));    /* switched off  */
    CHECK(em_thr_want(true, 0.0f, -2.5f, 50.0f, 100.0f, &full));       /* "below 0 ct"  */
    CHECK(!em_thr_want(true, 0.0f, 0.5f, 50.0f, 100.0f, &full));
    CHECK(!em_thr_want(true, 30.0f, NAN, 50.0f, 100.0f, &full));       /* price unknown */
    CHECK(!em_thr_want(true, 30.0f, 10.0f, NAN, 100.0f, &full));       /* SoC unknown   */

    /* at the target it stops, and starts again only 3 points below */
    full = false;
    CHECK(em_thr_want(true, 30.0f, 10.0f, 79.0f, 80.0f, &full));
    CHECK(!em_thr_want(true, 30.0f, 10.0f, 79.6f, 80.0f, &full));
    CHECK(full);
    CHECK(!em_thr_want(true, 30.0f, 10.0f, 78.0f, 80.0f, &full));      /* a little lost: no */
    CHECK(!em_thr_want(true, 30.0f, 10.0f, 77.1f, 80.0f, &full));
    CHECK(em_thr_want(true, 30.0f, 10.0f, 76.9f, 80.0f, &full));       /* 3 below: again */
    CHECK(!full);
    /* an unknown SoC keeps the state */
    full = true;
    CHECK(!em_thr_want(true, 30.0f, 10.0f, NAN, 80.0f, &full));
    CHECK(full);
}

int main(void)
{
    RUN(test_keeps_it_for_the_evening);
    RUN(test_enough_energy_blocks_nothing);
    RUN(test_no_energy_blocks_nothing);
    RUN(test_surplus_slots_never_blocked);
    RUN(test_grid_charge_takes_the_cheapest_quarter_hours);
    RUN(test_grid_charge_respects_the_cap_and_the_window);
    RUN(test_threshold);
    return t_report("em_byd_plan");
}
