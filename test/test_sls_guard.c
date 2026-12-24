#include "harness.h"

/* The SLS export guard's decision. It lowers the power an inverter feeds into
 * the grid so the house connection fuse is not overloaded -- the one piece of
 * this firmware whose failure mode is a fuse, not a wrong number on a screen.
 *
 * Every case here used to need a real forced discharge against a real meter:
 * "export has had headroom for a full minute", "the first correction was not
 * enough", "the operator lowered the slider while throttled". With the clock
 * in hand they cost microseconds. */
#include "sls_guard.h"

/* 35 A fuse: 35 x 3 x 230 x 0.9 = 21735 W. The number the device runs on. */
#define MAX35   (35.0f * 3.0f * 230.0f * 0.9f)
#define PMIN    1000

static sls_guard_state_t st;
static uint32_t          t;

static void reset_all(void)
{
    memset(&st, 0, sizeof(st));
    t = 100000;                 /* not 0: catches "never written" mix-ups */
}

/* Run one tick and advance the clock by the aggregator's cadence (800 ms). */
static sls_decision_t tick(float export_w, int applied, int user)
{
    sls_decision_t d = sls_guard_decide(export_w, MAX35, applied, user,
                                        t, PMIN, &st);
    t += 800;
    return d;
}

/* ------------------------- throttling down ----------------------------- */

static void test_within_limit_writes_nothing(void)
{
    reset_all();
    sls_decision_t d = tick(10000.0f, 10000, 10000);
    CHECK(!d.write);                       /* far below the fuse: no traffic */
    CHECK_I(d.target_w, 10000);
}

static void test_over_the_limit_throttles(void)
{
    reset_all();
    /* 23000 W out, 21735 allowed -> 1265 over. 10000 - 1265 = 8735,
     * rounded down to the 500 W step = 8500. */
    sls_decision_t d = tick(23000.0f, 10000, 10000);
    CHECK(d.write);
    CHECK_I(d.target_w, 8500);
    CHECK(!d.urgent);                      /* 1265 W is under the urgent mark */
}

static void test_correction_is_measured_from_the_applied_power(void)
{
    reset_all();
    /* THE bug this rewrite exists for. Already throttled to 9000 and still
     * 500 W over the limit. Measured against the USER setpoint the target
     * came out at 10000 - 500 = 9500 -- MORE power while the fuse is over
     * its rating. From the applied value it goes down, as it must. */
    sls_decision_t d = tick(MAX35 + 500.0f, 9000, 10000);
    CHECK(d.write);
    CHECK_I(d.target_w, 8500);
    CHECK(d.target_w < 9000);
}

static void test_throttle_converges_instead_of_oscillating(void)
{
    reset_all();
    /* The old guard restored to the user setpoint as soon as the export was
     * back under the limit -- which it only was BECAUSE of the throttle -- so
     * it throttled and restored forever, two EEPROM writes per 1.6 s.
     *
     * Model that exact feedback: export follows the applied power. At 10000 W
     * applied the house exports 23000 W; every watt of throttle is a watt
     * less export. Count the writes over five simulated minutes. */
    int   applied = 10000;
    int   writes  = 0;
    for (int i = 0; i < 375; i++) {           /* 375 x 800 ms = 5 min */
        float export_w = 23000.0f - (float)(10000 - applied);
        sls_decision_t d = tick(export_w, applied, 10000);
        if (d.write) { applied = d.target_w; writes++; }
    }
    /* It must settle, not hunt. The old code wrote on almost every tick. */
    CHECK(writes < 10);
    /* And it must settle at a power whose export actually fits the fuse. */
    float settled = 23000.0f - (float)(10000 - applied);
    CHECK(settled <= MAX35);
}

static void test_a_large_excess_ignores_the_rate_limit(void)
{
    reset_all();
    sls_decision_t d = tick(23000.0f, 10000, 10000);   /* first write */
    CHECK(d.write);
    int applied = d.target_w;

    /* Immediately afterwards, a big new excursion. The rate limit must not
     * hold the protective direction back. */
    d = tick(MAX35 + 5000.0f, applied, 10000);
    CHECK(d.write);
    CHECK(d.urgent);
    CHECK(d.target_w < applied);
}

static void test_a_small_excess_waits_for_the_rate_limit(void)
{
    reset_all();
    sls_decision_t d = tick(23000.0f, 10000, 10000);
    CHECK(d.write);
    int applied = d.target_w;

    /* Still a little over, but not urgent, and only 800 ms later. */
    d = tick(MAX35 + 600.0f, applied, 10000);
    CHECK(!d.write);

    /* Past the gap it goes through. */
    t += SLS_MIN_WRITE_MS;
    d = tick(MAX35 + 600.0f, applied, 10000);
    CHECK(d.write);
    CHECK(d.target_w < applied);
}

static void test_throttle_never_goes_below_the_inverter_minimum(void)
{
    reset_all();
    /* Absurd excess: the target would be far negative. */
    sls_decision_t d = tick(MAX35 + 90000.0f, 5000, 10000);
    CHECK(d.write);
    CHECK_I(d.target_w, PMIN);
}

/* -------------------------- giving power back -------------------------- */

static void test_restore_needs_headroom_not_just_being_under(void)
{
    reset_all();
    st.written = true;              /* pretend the guard has throttled before */
    /* 500 W under the limit is inside the hysteresis band: that is where the
     * old code restored to full power and started the oscillation. */
    int writes = 0;
    for (int i = 0; i < 200; i++)
        if (tick(MAX35 - 500.0f, 8500, 10000).write) writes++;
    CHECK_I(writes, 0);
}

static void test_restore_needs_the_headroom_to_last(void)
{
    reset_all();
    /* Real headroom, but only for a moment -- 30 s is not the full minute. */
    int writes = 0;
    for (int i = 0; i < 37; i++)                   /* 37 x 800 ms = 29.6 s */
        if (tick(MAX35 - 5000.0f, 8500, 10000).write) writes++;
    CHECK_I(writes, 0);
}

static void test_restore_steps_up_once_the_hold_has_passed(void)
{
    reset_all();
    sls_decision_t d = tick(MAX35 - 5000.0f, 8500, 10000);
    CHECK(!d.write);                               /* hold starts here */

    t += (uint32_t)SLS_RESTORE_HOLD_S * 1000u;
    d = tick(MAX35 - 5000.0f, 8500, 10000);
    CHECK(d.write);
    CHECK_I(d.target_w, 8500 + SLS_STEP_W);        /* one step, not a jump */
    CHECK(d.excess_w == 0.0f);
}

static void test_restore_walks_up_one_step_per_hold(void)
{
    reset_all();
    int applied = 8500;
    for (int step = 0; step < 3; step++) {
        sls_decision_t d = tick(MAX35 - 5000.0f, applied, 10000);
        CHECK(!d.write);                           /* hold restarts each time */
        t += (uint32_t)SLS_RESTORE_HOLD_S * 1000u;
        d = tick(MAX35 - 5000.0f, applied, 10000);
        CHECK(d.write);
        CHECK_I(d.target_w, applied + SLS_STEP_W);
        applied = d.target_w;
    }
    CHECK_I(applied, 10000);
}

static void test_restore_stops_at_the_user_setpoint(void)
{
    reset_all();
    /* Already at what the user asked for: nothing to give back, however much
     * headroom there is. */
    int writes = 0;
    for (int i = 0; i < 300; i++)
        if (tick(0.0f, 10000, 10000).write) writes++;
    CHECK_I(writes, 0);
}

static void test_restore_lands_exactly_on_an_odd_user_setpoint(void)
{
    reset_all();
    /* 5300 W is not a multiple of the step. Rounding down alone would stop at
     * 5000 and never reach it; the cap has to be applied after the rounding. */
    sls_decision_t d = tick(0.0f, 5000, 5300);
    CHECK(!d.write);
    t += (uint32_t)SLS_RESTORE_HOLD_S * 1000u;
    d = tick(0.0f, 5000, 5300);
    CHECK(d.write);
    CHECK_I(d.target_w, 5300);
}

static void test_an_excess_cancels_a_running_hold(void)
{
    reset_all();
    sls_decision_t d = tick(MAX35 - 5000.0f, 8500, 10000);   /* hold starts */
    CHECK(!d.write);

    t += 50u * 1000u;                                        /* 50 s of it */
    d = tick(MAX35 + 3000.0f, 8500, 10000);                  /* over again */
    CHECK(d.write);
    int applied = d.target_w;

    /* The hold must start from scratch -- the remaining 10 s must not let it
     * hand power back seconds after an excursion. */
    t += 15u * 1000u;
    d = tick(MAX35 - 5000.0f, applied, 10000);
    CHECK(!d.write);
}

/* ------------------------- operator interaction ------------------------ */

static void test_lowering_the_setpoint_below_the_throttle_is_respected(void)
{
    reset_all();
    /* Throttled to 8500, then the operator drags the slider down to 3000.
     * The guard must never push the power back above what the user asked. */
    t += (uint32_t)SLS_RESTORE_HOLD_S * 1000u;
    int writes = 0;
    for (int i = 0; i < 200; i++)
        if (tick(0.0f, 3000, 3000).write) writes++;
    CHECK_I(writes, 0);
}

static void test_the_decision_leaves_the_user_setpoint_alone(void)
{
    reset_all();
    /* The guard reports a target; it has no way to express a change to the
     * user setpoint, which is exactly the property that keeps the Home
     * Assistant slider from jumping on its own. Guarded by construction --
     * asserted here so a future signature change has to think about it. */
    int user = 10000;
    sls_decision_t d = tick(23000.0f, 10000, user);
    CHECK(d.write);
    CHECK_I(user, 10000);
    CHECK(d.target_w < user);
}

/* ------------------------------ edges ---------------------------------- */

static void test_the_clock_may_wrap(void)
{
    reset_all();
    /* uptime ms in a uint32 wraps after 49 days. The arithmetic is unsigned
     * differences throughout; a hold that straddles the wrap must still end
     * after its minute, not after another 49 days. */
    t = 0xFFFFFF00u;
    sls_decision_t d = tick(MAX35 - 5000.0f, 8500, 10000);
    CHECK(!d.write);
    t += (uint32_t)SLS_RESTORE_HOLD_S * 1000u;    /* wraps past zero */
    d = tick(MAX35 - 5000.0f, 8500, 10000);
    CHECK(d.write);
    CHECK_I(d.target_w, 9000);
}

static void test_exactly_at_the_limit_does_nothing(void)
{
    reset_all();
    sls_decision_t d = tick(MAX35, 8500, 10000);
    CHECK(!d.write);                  /* not over, and no headroom either */
}

static void test_import_is_not_an_export_excess(void)
{
    reset_all();
    /* Negative export = the house is importing. Nothing to protect against,
     * and it counts as headroom like any other value under the limit. */
    sls_decision_t d = tick(-4000.0f, 8500, 10000);
    CHECK(!d.write);
    t += (uint32_t)SLS_RESTORE_HOLD_S * 1000u;
    d = tick(-4000.0f, 8500, 10000);
    CHECK(d.write);
    CHECK_I(d.target_w, 9000);
}

/* ------------- requested, confirmed, and the sample's time ------------- */
/* (the same against a simulated register and a slow write: test_deye_ctrl) */

static sls_decision_t tick_fb(float export_w, int requested, int user, bool confirmed,
                              int confirmed_w, uint32_t conf_age, uint32_t sample_age)
{
    sls_feedback_t fb = { .confirmed = confirmed, .confirmed_w = confirmed_w,
                          .conf_age_ms = conf_age, .sample_age_ms = sample_age };
    sls_decision_t d = sls_guard_decide_fb(export_w, MAX35, requested, user, t, PMIN, &st, &fb);
    t += 800;
    return d;
}

static void test_confirmed_with_a_newer_sample_decides_as_before(void)
{
    reset_all();
    sls_decision_t d = tick_fb(23000.0f, 10000, 10000, true, 10000, 60000, 300);
    CHECK(d.write);
    CHECK_I(d.target_w, 8500);
    CHECK(!d.waiting && !d.old_sample && !d.gave_up);
    reset_all();
    d = tick_fb(10000.0f, 10000, 10000, true, 10000, 60000, 300);
    CHECK(!d.write);
}

static void test_a_sample_from_before_the_confirmation_does_not_count(void)
{
    /* Throttled to 8000 and confirmed 400 ms ago; the meter value is 900 ms
     * old and still shows the export at 10000 W. Not a reason to go to 5000. */
    reset_all();
    sls_decision_t d = tick_fb(MAX35 + 3000.0f, 8000, 10000, true, 8000, 400, 900);
    CHECK(!d.write);
    CHECK(d.old_sample);
    d = tick_fb(MAX35 + 3000.0f, 8000, 10000, true, 8000, 400, 400);   /* same instant: old */
    CHECK(!d.write);
    /* the next sample, taken after it, does */
    d = tick_fb(MAX35 + 3000.0f, 8000, 10000, true, 8000, 1200, 100);
    CHECK(d.write);
    CHECK_I(d.target_w, 5000);
    /* and it holds for giving power back too */
    reset_all();
    st.below_ms = t - 61000;
    d = tick_fb(MAX35 - 3000.0f, 8000, 10000, true, 8000, 400, 900);
    CHECK(!d.write);
}

static void test_an_unconfirmed_step_is_not_stacked_on(void)
{
    /* The review's case: 8 -> 6 kW asked for and not in the inverter; the
     * same 2 kW (and a bit) of excess again. Not 4 kW. */
    reset_all();
    for (int i = 0; i < 10; i++) {
        sls_decision_t d = tick_fb(MAX35 + 2100.0f, 5500, 8000, false, 8000, 30000, 200);
        CHECK(!d.write);
        CHECK(d.waiting);
        CHECK_I(d.target_w, 5500);
    }
    /* a smaller excess than the pending step covers must not RAISE the request */
    sls_decision_t d = tick_fb(MAX35 + 600.0f, 5500, 8000, false, 8000, 30000, 200);
    CHECK(!d.write);
}

static void test_a_grown_excess_is_answered_from_the_confirmed_power(void)
{
    reset_all();
    sls_decision_t d = tick_fb(MAX35 + 4200.0f, 5500, 8000, false, 8000, 30000, 200);
    CHECK(d.write);
    CHECK(d.urgent);
    CHECK_I(d.target_w, 3500);                 /* 8000 - 4200, down to the step */
    d = tick_fb(MAX35 + 4200.0f, 3500, 8000, false, 8000, 30000, 200);
    CHECK(!d.write);                           /* once */
    /* a small growth obeys the EEPROM rate limit like any small step */
    reset_all();
    st.written = true; st.write_ms = t - 1000;
    d = tick_fb(MAX35 + 1200.0f, 7500, 8000, false, 8000, 30000, 200);
    CHECK(!d.write);
    t += SLS_MIN_WRITE_MS;
    d = tick_fb(MAX35 + 1200.0f, 7500, 8000, false, 8000, 30000, 200);
    CHECK(d.write);
    CHECK_I(d.target_w, 6500);
}

static void test_the_wait_for_a_confirmation_is_bounded(void)
{
    reset_all();
    uint32_t t0 = t;
    sls_decision_t d = { 0 };
    while ((uint32_t)(t - t0) < SLS_CONFIRM_WAIT_MS) {
        d = tick_fb(MAX35 + 2100.0f, 5500, 8000, false, 8000, 30000, 200);
        CHECK(!d.write);
    }
    /* From here on as before D4: from the request, the lower value. */
    d = tick_fb(MAX35 + 2100.0f, 5500, 8000, false, 8000, 30000, 200);
    CHECK(d.write);
    CHECK(d.gave_up);
    CHECK_I(d.target_w, 3000);
    /* a confirmation ends that state; the next unconfirmed step waits anew */
    d = tick_fb(MAX35 - 100.0f, 3000, 8000, true, 3000, 5000, 200);
    CHECK(!st.unconf);
    d = tick_fb(MAX35 + 2100.0f, 1000, 8000, false, 3000, 5000, 200);
    CHECK(!d.write);
    CHECK(d.waiting);
}

static void test_nothing_is_given_back_on_an_unconfirmed_step(void)
{
    reset_all();
    st.below_ms = t - 120000;                  /* headroom for two minutes */
    sls_decision_t d = tick_fb(MAX35 - 3000.0f, 6000, 8000, false, 6500, 30000, 200);
    CHECK(!d.write);
    CHECK(d.waiting);
}

static void test_a_start_still_being_written_is_waited_for(void)
{
    /* Nothing of this discharge has been read back yet (confirmed_w < 0):
     * no step during the wait, the old behaviour after it. */
    reset_all();
    uint32_t t0 = t;
    sls_decision_t d = tick_fb(MAX35 + 5000.0f, 8000, 8000, false, -1, UINT32_MAX, 200);
    CHECK(!d.write);
    while ((uint32_t)(t - t0) < SLS_CONFIRM_WAIT_MS)
        d = tick_fb(MAX35 + 5000.0f, 8000, 8000, false, -1, UINT32_MAX, 200);
    CHECK(!d.write);
    d = tick_fb(MAX35 + 5000.0f, 8000, 8000, false, -1, UINT32_MAX, 200);
    CHECK(d.write);
    CHECK_I(d.target_w, 3000);
}

/* F08: the state belongs to one order -- a new one (same mode and watts
 * included: another number) starts clean, the same one keeps everything. */
static void test_the_state_is_bound_to_one_order(void)
{
    sls_guard_state_t s = { 0 };
    sls_guard_bind(&s, 10);
    s.unconf = true; s.unconf_ms = 5; s.written = true; s.write_ms = 7; s.below_ms = 9;
    sls_guard_bind(&s, 10);
    CHECK(s.unconf);
    CHECK(s.written);
    CHECK_I(s.below_ms, 9);
    sls_guard_bind(&s, 11);
    CHECK_I(s.seq, 11);
    CHECK(!s.unconf);
    CHECK(!s.written);
    CHECK_I(s.below_ms, 0);
    CHECK_I(s.write_ms, 0);
}

/* 2026-12-24, the import side: 10 kW charge, car 11 kW, 35 A SLS (7245 W a
 * phase). One step down, no second one while the Deye ramps, and back up in
 * one step once there is room -- not 1.5 kW and 500 W a minute. */
static void test_import_one_step_down_and_up_again(void)
{
    sls_imp_state_t st = { 0 };
    sls_imp_bind(&st, 7);
    const float lim = 35 * 230.0f * 0.9f;
    uint32_t t = 1000;
    sls_decision_t d = sls_import_decide(7750, lim, 10000, 10000, 10000, t, 250, &st);
    CHECK(d.write);
    CHECK_I(d.target_w, 8000);                    /* 3 x 505 W off, rounded down to 500 */
    /* 6 s later: the register holds 8000, the Deye still charges 10 kW, the
     * meter still shows the old import -- no second step on the same excess */
    t += 6000;
    d = sls_import_decide(7750, lim, 8000, 10000, 10000, t, 250, &st);
    CHECK(!d.write);
    /* arrived: 8 kW, the phase at 7083 W -- inside, nothing to do */
    t += 6000;
    d = sls_import_decide(7083, lim, 8000, 10000, 8000, t, 250, &st);
    CHECK(!d.write);
    /* a real new excess (the BYD starts) is answered at once, from 8 kW */
    d = sls_import_decide(8800, lim, 8000, 10000, 8000, t + 100, 250, &st);
    CHECK(d.write);
    CHECK(d.urgent);
    CHECK_I(d.target_w, 3000);                    /* 3 x 1555 W off */
    /* the car stops: 20 A on every phase; up after 30 s in ONE step */
    t += 20000;
    d = sls_import_decide(4500, lim, 3000, 10000, 3000, t, 250, &st);
    CHECK(!d.write);                              /* the room starts counting */
    d = sls_import_decide(4500, lim, 3000, 10000, 3000, t + 29000, 250, &st);
    CHECK(!d.write);
    d = sls_import_decide(4500, lim, 3000, 10000, 3000, t + 30000, 250, &st);
    CHECK(d.write);
    CHECK_I(d.target_w, 10000);                   /* 3000 + 3 x 2445, capped at the wish */
    /* no room: no step up; at the floor and still over: nothing to write */
    sls_imp_state_t s2 = { 0 };
    d = sls_import_decide(7300, lim, 250, 10000, 250, 50000, 250, &s2);
    CHECK(!d.write);
    CHECK(d.excess_w > 0);
    /* a new order starts clean */
    sls_imp_bind(&st, 8);
    CHECK(!st.written && st.room_ms == 0);
}

int main(void)
{
    RUN(test_import_one_step_down_and_up_again);
    RUN(test_the_state_is_bound_to_one_order);
    RUN(test_within_limit_writes_nothing);
    RUN(test_over_the_limit_throttles);
    RUN(test_correction_is_measured_from_the_applied_power);
    RUN(test_throttle_converges_instead_of_oscillating);
    RUN(test_a_large_excess_ignores_the_rate_limit);
    RUN(test_a_small_excess_waits_for_the_rate_limit);
    RUN(test_throttle_never_goes_below_the_inverter_minimum);

    RUN(test_restore_needs_headroom_not_just_being_under);
    RUN(test_restore_needs_the_headroom_to_last);
    RUN(test_restore_steps_up_once_the_hold_has_passed);
    RUN(test_restore_walks_up_one_step_per_hold);
    RUN(test_restore_stops_at_the_user_setpoint);
    RUN(test_restore_lands_exactly_on_an_odd_user_setpoint);
    RUN(test_an_excess_cancels_a_running_hold);

    RUN(test_lowering_the_setpoint_below_the_throttle_is_respected);
    RUN(test_the_decision_leaves_the_user_setpoint_alone);

    RUN(test_the_clock_may_wrap);
    RUN(test_exactly_at_the_limit_does_nothing);
    RUN(test_import_is_not_an_export_excess);

    RUN(test_confirmed_with_a_newer_sample_decides_as_before);
    RUN(test_a_sample_from_before_the_confirmation_does_not_count);
    RUN(test_an_unconfirmed_step_is_not_stacked_on);
    RUN(test_a_grown_excess_is_answered_from_the_confirmed_power);
    RUN(test_the_wait_for_a_confirmation_is_bounded);
    RUN(test_nothing_is_given_back_on_an_unconfirmed_step);
    RUN(test_a_start_still_being_written_is_waited_for);

    return t_report("sls_guard");
}
