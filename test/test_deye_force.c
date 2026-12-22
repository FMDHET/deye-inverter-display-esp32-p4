#include "harness.h"
#include "fakes.h"

/* The Deye's forced mode by hand: it ends at the SoC (both directions), at
 * the time, and when someone else takes the Deye over -- and in the last
 * case it must not write anything back. deye_ctrl and the live values are
 * faked: what matters is what deye_force asks of them. */
#include "deye_force.c"

static deye_mode_t f_mode;
static int         f_user_w, f_applies, f_auto_soc;
static uint32_t    f_auto_limit, f_seq;
static esp_err_t   f_auto_rc;
static deye_src_t  f_src;
deye_mode_t deye_ctrl_get_mode(void) { return f_mode; }
int  deye_ctrl_get_user_power(void) { return f_user_w; }
uint32_t deye_ctrl_get_seq(void) { return f_seq; }
/* someone else (display, MQTT, deye_ctrl's time limit) gives an order */
static void other_order(deye_mode_t m, int w) { f_mode = m; f_user_w = w; f_seq++; }
esp_err_t deye_ctrl_release(uint32_t seq, deye_src_t src)
{
    (void)src;
    if (seq != f_seq || f_mode == DEYE_MODE_NORMAL) return ESP_ERR_INVALID_STATE;
    f_mode = DEYE_MODE_NORMAL; f_seq++; f_applies++;
    return ESP_OK;
}
esp_err_t deye_ctrl_apply_auto_from(deye_src_t src, deye_mode_t m, int w, int soc, uint32_t lim, uint32_t *seq)
{
    if (f_auto_rc != ESP_OK) return f_auto_rc;
    f_mode = m; f_user_w = w; f_auto_soc = soc; f_auto_limit = lim; f_applies++; f_src = src;
    if (seq) *seq = ++f_seq;
    return ESP_OK;
}
/* deye_ctrl_apply_timed: the order is placed, then the session is taken over
 * through `placed` -- as in deye_ctrl, before the call returns. f_after_place
 * runs right AFTER the placement, as a second source would if it got the CPU
 * between deye_ctrl's return and its caller's next line (F05). */
static int        f_floor;
static uint8_t    f_end_why;                 /* deye_ctrl_end_reason for f_end_seq */
static uint32_t   f_end_seq;
static void     (*f_after_place)(void);
esp_err_t deye_ctrl_apply_timed(deye_src_t src, deye_mode_t m, int w, int soc, int floor_soc, uint32_t lim,
                                deye_placed_fn placed, void *arg, uint32_t *seq)
{
    if (f_auto_rc != ESP_OK) return f_auto_rc;
    f_mode = m; f_user_w = w; f_auto_soc = soc; f_auto_limit = lim; f_applies++; f_src = src;
    f_floor = floor_soc;
    uint32_t n = ++f_seq;
    if (seq) *seq = n;
    deye_placed_t p = { .seq = n, .bus = 0, .slave = 1 };
    if (placed) placed(&p, arg);
    if (f_after_place) { void (*h)(void) = f_after_place; f_after_place = NULL; h(); }
    return ESP_OK;
}
uint8_t deye_ctrl_end_reason(uint32_t seq) { return seq && seq == f_end_seq ? f_end_why : DEYE_END_NONE; }
/* The energy manager's task: created, has run rounds, the last one this old. */
static bool     f_em_started;
static uint32_t f_em_age_s;
bool     em_mgr_started(uint32_t min_ticks) { (void)min_ticks; return f_em_started; }
uint32_t em_mgr_round_age_s(void) { return f_em_age_s; }

static mb_deye_live_t f_live;
void modbus_rtu_get_deye_live(mb_deye_live_t *o) { *o = f_live; }
/* The battery poll's own clock: the SoC is f_live.bat_soc, measured
 * f_soc_age_ms ago -- independent of f_live.age_ms, the end of the round. */
static uint32_t f_soc_age_ms;
static bool     f_soc_never;
bool modbus_rtu_deye_soc(float *soc, uint32_t *age_ms)
{
    if (f_soc_never) { if (age_ms) *age_ms = UINT32_MAX; return false; }
    if (soc) *soc = f_live.bat_soc;
    if (age_ms) *age_ms = f_soc_age_ms;
    return true;
}

#define T0 1792700000LL

static void fresh(void)
{
    memset(&s_f, 0, sizeof(s_f));
    fake_time_set_ms(1000);
    f_mode = DEYE_MODE_NORMAL; f_user_w = 3000; f_applies = 0; f_auto_rc = ESP_OK; f_seq = 100;
    memset(&f_live, 0, sizeof(f_live));
    f_live.valid = f_live.online = true; f_live.bat_soc = 40;
    f_soc_age_ms = 0; f_soc_never = false;
    f_floor = -1; f_end_why = DEYE_END_NONE; f_end_seq = 0; f_after_place = NULL;
    f_em_started = true; f_em_age_s = 3;
}
/* The uptime follows the wall clock handed to the tick. */
static void tick_at(int64_t t) { fake_time_set_ms(1000 + (t - T0) * 1000); deye_force_tick(t); }
static deye_force_t get(void) { deye_force_t f; deye_force_get(&f); return f; }

static void test_charge_to_soc(void)
{
    fresh();
    CHECK_I(deye_force_set(DEYE_FORCE_CHARGE, 4000, 90, 80, T0), ESP_OK);
    CHECK_I(f_mode, DEYE_MODE_FORCE_CHARGE);
    CHECK_I(f_auto_soc, 80);                   /* target into the inverter */
    CHECK_I(f_auto_limit, 90 * 60);            /* the time into deye_ctrl  */
    CHECK(get().active);
    f_live.bat_soc = 79.5f;
    tick_at(T0 + 600);
    CHECK_I(get().mode, DEYE_FORCE_CHARGE);
    f_live.bat_soc = 80.0f;
    tick_at(T0 + 610);
    CHECK_I(get().mode, DEYE_FORCE_OFF);
    CHECK_I(f_mode, DEYE_MODE_NORMAL);
    CHECK(strcmp(get().end, "Ziel-SoC erreicht") == 0);
}

static void test_discharge_floor_watched_here(void)
{
    fresh();
    f_live.bat_soc = 60;
    CHECK_I(deye_force_set(DEYE_FORCE_DISCHARGE, 5000, 60, 30, T0), ESP_OK);
    CHECK_I(f_auto_soc, 100);                  /* no floor register: not 30 */
    f_live.bat_soc = 31;
    tick_at(T0 + 10);
    CHECK_I(f_mode, DEYE_MODE_FORCE_DISCHARGE);
    f_live.bat_soc = 30;
    tick_at(T0 + 20);
    CHECK_I(f_mode, DEYE_MODE_NORMAL);
    /* 3.2: live values gone while discharging -- a short gap is ridden out,
     * then the session ends: the floor cannot be kept blind. */
    fresh();
    f_live.bat_soc = 60;
    deye_force_set(DEYE_FORCE_DISCHARGE, 5000, 60, 30, T0);
    f_live.online = false; f_live.bat_soc = 5;
    tick_at(T0 + 10);
    CHECK_I(f_mode, DEYE_MODE_FORCE_DISCHARGE);
    tick_at(T0 + DEYE_FORCE_SOC_LOST_S);
    CHECK_I(f_mode, DEYE_MODE_FORCE_DISCHARGE);
    tick_at(T0 + DEYE_FORCE_SOC_LOST_S + 10);
    CHECK_I(f_mode, DEYE_MODE_NORMAL);
    CHECK(strcmp(get().end, "SoC-Messung ausgefallen") == 0);
    /* an implausible value is no SoC either */
    fresh();
    f_live.bat_soc = 60;
    deye_force_set(DEYE_FORCE_DISCHARGE, 5000, 60, 30, T0);
    f_live.bat_soc = 250;
    tick_at(T0 + DEYE_FORCE_SOC_LOST_S + 10);
    CHECK_I(f_mode, DEYE_MODE_NORMAL);
    /* a charge has its target in the inverter: it goes on */
    fresh();
    deye_force_set(DEYE_FORCE_CHARGE, 3000, 60, 80, T0);
    f_live.online = false;
    tick_at(T0 + 1000);
    CHECK_I(f_mode, DEYE_MODE_FORCE_CHARGE);
}

static void test_discharge_needs_a_soc_above_the_floor(void)
{
    fresh();
    f_live.online = false;
    CHECK_I(deye_force_set(DEYE_FORCE_DISCHARGE, 5000, 60, 30, T0), DEYE_FORCE_ERR_NO_SOC);
    fresh();
    f_live.bat_soc = 30;
    CHECK_I(deye_force_set(DEYE_FORCE_DISCHARGE, 5000, 60, 30, T0), DEYE_FORCE_ERR_SOC_LOW);
    fresh();
    f_live.bat_soc = 120;
    CHECK_I(deye_force_set(DEYE_FORCE_DISCHARGE, 5000, 60, 30, T0), DEYE_FORCE_ERR_NO_SOC);
    CHECK_I(f_applies, 0);
    CHECK_I(get().mode, DEYE_FORCE_OFF);
    /* a charge starts without one */
    fresh();
    f_live.online = false;
    CHECK_I(deye_force_set(DEYE_FORCE_CHARGE, 3000, 60, 80, T0), ESP_OK);
    CHECK_I(f_src, DEYE_SRC_WEB);
}

static void test_same_values_from_someone_else_are_not_ours(void)
{
    /* 1.4: the display asks for the very same mode and power. By mode and
     * watts this looked like our own session, and its end wrote Normal over
     * the display's order. */
    fresh();
    deye_force_set(DEYE_FORCE_CHARGE, 3000, 30, 100, T0);
    other_order(DEYE_MODE_FORCE_CHARGE, 3000);
    int n = f_applies;
    tick_at(T0 + 100);
    CHECK_I(get().mode, DEYE_FORCE_OFF);
    CHECK_I(f_applies, n);
    CHECK_I(f_mode, DEYE_MODE_FORCE_CHARGE);
}

static void test_time_and_takeover(void)
{
    fresh();
    deye_force_set(DEYE_FORCE_CHARGE, 3000, 30, 100, T0);
    tick_at(T0 + 30 * 60);
    CHECK_I(get().mode, DEYE_FORCE_OFF);
    CHECK_I(f_mode, DEYE_MODE_NORMAL);
    CHECK(strcmp(get().end, "Zeit abgelaufen") == 0);

    /* someone sets another mode at the display: let go, write nothing */
    fresh();
    deye_force_set(DEYE_FORCE_CHARGE, 3000, 60, 100, T0);
    other_order(DEYE_MODE_FORCE_DISCHARGE, 2000);
    int n = f_applies;
    tick_at(T0 + 100);
    CHECK_I(get().mode, DEYE_FORCE_OFF);
    CHECK_I(f_applies, n);
    CHECK_I(f_mode, DEYE_MODE_FORCE_DISCHARGE);
    CHECK(strstr(get().end, "geändert") != NULL);

    /* deye_ctrl's own fallback at the end came first: "Zeit abgelaufen" */
    fresh();
    deye_force_set(DEYE_FORCE_CHARGE, 3000, 30, 100, T0);
    other_order(DEYE_MODE_NORMAL, 3000);
    tick_at(T0 + 30 * 60 - 5);
    CHECK(strcmp(get().end, "Zeit abgelaufen") == 0);

    /* off by hand */
    fresh();
    deye_force_set(DEYE_FORCE_DISCHARGE, 3000, 30, 20, T0);
    CHECK_I(deye_force_set(DEYE_FORCE_OFF, 0, 0, 0, T0 + 5), ESP_OK);
    CHECK_I(f_mode, DEYE_MODE_NORMAL);
    CHECK(strcmp(get().end, "von Hand beendet") == 0);
}

static void test_args(void)
{
    fresh();
    CHECK_I(deye_force_set(DEYE_FORCE_CHARGE, 100, 30, 80, T0), ESP_ERR_INVALID_ARG);
    CHECK_I(deye_force_set(DEYE_FORCE_CHARGE, 3000, DEYE_FORCE_MAX_MIN + 1, 80, T0), ESP_ERR_INVALID_ARG);
    CHECK_I(deye_force_set(DEYE_FORCE_CHARGE, 3000, 30, 5, T0), ESP_ERR_INVALID_ARG);
    CHECK_I(deye_force_set(DEYE_FORCE_CHARGE, 3000, 30, 80, 1000), DEYE_ERR_NO_CLOCK);   /* F16 */
    CHECK_I(deye_force_set((deye_force_mode_t)7, 3000, 30, 80, T0), ESP_ERR_INVALID_ARG);
    CHECK_I(f_applies, 0);
    CHECK_I(deye_force_set(DEYE_FORCE_CHARGE, 3000, 0, 80, T0), ESP_OK);    /* 0 = 60 min */
    CHECK_I(get().until, T0 + 3600);
    /* deye_ctrl refuses: no session */
    fresh();
    f_auto_rc = ESP_FAIL;
    CHECK_I(deye_force_set(DEYE_FORCE_CHARGE, 3000, 30, 80, T0), ESP_FAIL);
    CHECK_I(get().mode, DEYE_FORCE_OFF);
}

static void test_an_old_soc_is_not_a_measurement(void)
{
    /* 1.6: a valid value above the floor, then only the clock runs on. The
     * online flag still stands (no poll round came about, none failed). */
    fresh();
    f_live.bat_soc = 60; f_soc_age_ms = 180000;
    CHECK_I(deye_force_set(DEYE_FORCE_DISCHARGE, 5000, 60, 30, T0), DEYE_FORCE_ERR_NO_SOC);
    CHECK_I(f_applies, 0);

    f_soc_age_ms = 2000;
    CHECK_I(deye_force_set(DEYE_FORCE_DISCHARGE, 5000, 60, 30, T0), ESP_OK);
    /* from here on the same value, ageing: it must NOT renew the grace period */
    for (int t = 10; t <= DEYE_FORCE_SOC_LOST_S - 10; t += 10) {
        f_soc_age_ms = 2000 + (uint32_t)t * 1000;
        tick_at(T0 + t);
    }
    CHECK_I(f_mode, DEYE_MODE_FORCE_DISCHARGE);
    f_soc_age_ms = 2000 + (DEYE_FORCE_SOC_LOST_S + 10) * 1000u;
    tick_at(T0 + DEYE_FORCE_SOC_LOST_S + 10);
    CHECK_I(f_mode, DEYE_MODE_NORMAL);
    CHECK(strcmp(get().end, "SoC-Messung ausgefallen") == 0);
}

static void test_the_soc_age_is_the_battery_polls_own(void)
{
    /* A6, last paragraph: the round ended a second ago (slow follow-up
     * requests), but the SoC in it was read long before. The age of the
     * ROUND must neither make that SoC usable ... */
    fresh();
    f_live.bat_soc = 60; f_live.age_ms = 1000; f_soc_age_ms = DEYE_FORCE_SOC_FRESH_MS + 1000;
    CHECK_I(deye_force_set(DEYE_FORCE_DISCHARGE, 5000, 60, 30, T0), DEYE_FORCE_ERR_NO_SOC);
    f_soc_never = true;                          /* nor a SoC never measured */
    CHECK_I(deye_force_set(DEYE_FORCE_DISCHARGE, 5000, 60, 30, T0), DEYE_FORCE_ERR_NO_SOC);
    CHECK_I(f_applies, 0);
    f_soc_never = false;

    /* ... nor start the 120 s late. Started on a SoC measured 25 s ago; from
     * then on every round "ends" a second ago while the SoC only ages. The
     * session must end 120 s after the MEASUREMENT: 95 s from now, not 120. */
    f_soc_age_ms = 25000;
    CHECK_I(deye_force_set(DEYE_FORCE_DISCHARGE, 5000, 60, 30, T0), ESP_OK);
    for (int t = 10; t <= 90; t += 10) {
        f_soc_age_ms = 25000 + (uint32_t)t * 1000;
        f_live.age_ms = 1000;
        tick_at(T0 + t);
    }
    CHECK_I(f_mode, DEYE_MODE_FORCE_DISCHARGE);
    f_soc_age_ms = 25000 + 100000;
    tick_at(T0 + 100);
    CHECK_I(f_mode, DEYE_MODE_NORMAL);
    CHECK(strcmp(get().end, "SoC-Messung ausgefallen") == 0);

    /* The other way round: a round that has not ended for a while, with a
     * battery value read just now, is a measurement. */
    fresh();
    f_live.bat_soc = 60; f_live.age_ms = 9000; f_soc_age_ms = 500;
    CHECK_I(deye_force_set(DEYE_FORCE_DISCHARGE, 5000, 60, 30, T0), ESP_OK);
    f_live.bat_soc = 29;
    tick_at(T0 + 10);
    CHECK(strcmp(get().end, "Ziel-SoC erreicht") == 0);
}

static void test_the_grace_period_does_not_hang_on_the_wall_clock(void)
{
    /* the clock is set back by an hour (NTP, DST by hand): the uptime decides */
    fresh();
    f_live.bat_soc = 60;
    deye_force_set(DEYE_FORCE_DISCHARGE, 5000, 60, 30, T0);
    f_live.online = false;
    fake_time_set_ms(1000 + (DEYE_FORCE_SOC_LOST_S + 10) * 1000);
    deye_force_tick(T0 - 3600);
    CHECK_I(f_mode, DEYE_MODE_NORMAL);
}

static void test_two_sessions_in_one_second_are_two_sessions(void)
{
    /* 1.5: same mode, same length, same second -- the first session's end
     * must not clear the second one's state. */
    fresh();
    deye_force_set(DEYE_FORCE_CHARGE, 3000, 60, 80, T0);
    deye_force_t a = get();
    deye_force_set_from(DEYE_SRC_MQTT, DEYE_FORCE_CHARGE, 3000, 60, 80, T0);
    CHECK(get().seq != a.seq);
    CHECK_I(get().src, DEYE_SRC_MQTT);
    CHECK_I(f_src, DEYE_SRC_MQTT);
    finish(&a, "alt", false);
    CHECK_I(get().mode, DEYE_FORCE_CHARGE);
    CHECK(get().active);
}

/* F03: no new session while the task that watches it is gone. */
static void test_no_session_without_the_energy_manager_task(void)
{
    fresh();
    f_live.bat_soc = 60;
    f_em_started = false;                        /* never created / no round yet */
    CHECK_I(deye_force_set(DEYE_FORCE_DISCHARGE, 3000, 30, 20, T0), DEYE_ERR_NO_MONITOR);
    CHECK_I(deye_force_set(DEYE_FORCE_CHARGE, 3000, 30, 80, T0), DEYE_ERR_NO_MONITOR);
    CHECK_I(f_applies, 0);
    CHECK_I(get().mode, DEYE_FORCE_OFF);
    f_em_started = true; f_em_age_s = DEYE_FORCE_EM_STALE_S + 1;   /* stands still */
    CHECK_I(deye_force_set(DEYE_FORCE_DISCHARGE, 3000, 30, 20, T0), DEYE_ERR_NO_MONITOR);
    CHECK_I(f_applies, 0);
    CHECK(strstr(deye_ctrl_refusal_de(DEYE_ERR_NO_MONITOR), "Energiemanager") != NULL);
    /* running: accepted, with the floor in the order for the writer */
    f_em_age_s = 5;
    CHECK_I(deye_force_set(DEYE_FORCE_DISCHARGE, 3000, 30, 20, T0), ESP_OK);
    CHECK_I(f_floor, 20);
    /* stopping always works, also with the task gone again */
    f_em_started = false;
    CHECK_I(deye_force_set(DEYE_FORCE_OFF, 0, 0, 0, T0 + 5), ESP_OK);
    CHECK_I(f_mode, DEYE_MODE_NORMAL);
    /* a charge carries no floor */
    fresh();
    CHECK_I(deye_force_set(DEYE_FORCE_CHARGE, 3000, 30, 80, T0), ESP_OK);
    CHECK_I(f_floor, 0);
}

/* F05: web places order N, and before its caller runs on, MQTT places N+1.
 * The session must watch N+1 -- the web call must not overwrite it with N. */
static void mqtt_in_between(void)
{
    f_live.bat_soc = 70;
    CHECK_I(deye_force_set_from(DEYE_SRC_MQTT, DEYE_FORCE_DISCHARGE, 4000, 30, 40, T0), ESP_OK);
}

static void test_two_sources_cannot_split_order_and_session(void)
{
    fresh();
    f_live.bat_soc = 70;
    f_after_place = mqtt_in_between;
    CHECK_I(deye_force_set(DEYE_FORCE_DISCHARGE, 2000, 30, 20, T0), ESP_OK);
    CHECK_I(get().seq, f_seq);                   /* the order in force: MQTT's */
    CHECK_I(get().src, DEYE_SRC_MQTT);
    CHECK_I(get().soc, 40);
    CHECK_I(get().w, 4000);
    CHECK_I(get().slave, 1);
    /* ... and nothing ends it as "someone else's" */
    tick_at(T0 + 10);
    CHECK_I(get().mode, DEYE_FORCE_DISCHARGE);
    CHECK_I(f_mode, DEYE_MODE_FORCE_DISCHARGE);
    /* its floor ends the RIGHT order */
    uint32_t mine = get().seq;
    f_live.bat_soc = 40;
    tick_at(T0 + 20);
    CHECK_I(get().mode, DEYE_FORCE_OFF);
    CHECK_I(f_mode, DEYE_MODE_NORMAL);
    CHECK_I(f_seq, mine + 1);                    /* released by its number */
    CHECK(strcmp(get().end, "Ziel-SoC erreicht") == 0);
}

/* F03: the writer ended it at the floor (or blind): said as such. */
static void test_an_end_by_the_writer_is_named(void)
{
    fresh();
    f_live.bat_soc = 60;
    deye_force_set(DEYE_FORCE_DISCHARGE, 3000, 60, 30, T0);
    uint32_t s = get().seq;
    f_end_seq = s; f_end_why = DEYE_END_FLOOR;
    other_order(DEYE_MODE_NORMAL, 3000);         /* the writer's own Normal */
    int n = f_applies;
    tick_at(T0 + 10);
    CHECK(strcmp(get().end, "Ziel-SoC erreicht") == 0);
    CHECK_I(f_applies, n);                       /* nothing written on top */
    fresh();
    f_live.bat_soc = 60;
    deye_force_set(DEYE_FORCE_DISCHARGE, 3000, 60, 30, T0);
    f_end_seq = get().seq; f_end_why = DEYE_END_SOC_LOST;
    other_order(DEYE_MODE_NORMAL, 3000);
    tick_at(T0 + 10);
    CHECK(strcmp(get().end, "SoC-Messung ausgefallen") == 0);
}

int main(void)
{
    RUN(test_no_session_without_the_energy_manager_task);
    RUN(test_two_sources_cannot_split_order_and_session);
    RUN(test_an_end_by_the_writer_is_named);
    RUN(test_charge_to_soc);
    RUN(test_discharge_floor_watched_here);
    RUN(test_discharge_needs_a_soc_above_the_floor);
    RUN(test_same_values_from_someone_else_are_not_ours);
    RUN(test_time_and_takeover);
    RUN(test_args);
    RUN(test_an_old_soc_is_not_a_measurement);
    RUN(test_the_soc_age_is_the_battery_polls_own);
    RUN(test_the_grace_period_does_not_hang_on_the_wall_clock);
    RUN(test_two_sessions_in_one_second_are_two_sessions);
    return t_report("deye_force");
}
