#include "harness.h"

/* Which grid meter steers the Deye (mb_active_grid, modbus_tcp.h). The device
 * list of 2026-12-16: Eltako DSZ16 as grid meter, three Fronius inverters,
 * plus the Fronius Smart Meter (Symo Hybrid, unit 240) as a second one. */
#include <string.h>
#include <math.h>
#include "modbus_tcp.h"

static int list(mb_dev_cfg_t *d)
{
    memset(d, 0, sizeof(mb_dev_cfg_t) * MB_MAX_DEVICES);
    d[0] = (mb_dev_cfg_t){ .ip = "192.168.176.50", .slave = 1,   .mfr = MB_MFR_ELTAKO,  .role = MB_ROLE_GRID,     .enabled = 1 };
    d[1] = (mb_dev_cfg_t){ .ip = "192.168.177.30", .slave = 1,   .mfr = MB_MFR_FRONIUS, .role = MB_ROLE_INVERTER, .enabled = 1 };
    d[2] = (mb_dev_cfg_t){ .ip = "192.168.177.30", .slave = 2,   .mfr = MB_MFR_FRONIUS, .role = MB_ROLE_INVERTER, .enabled = 1 };
    d[3] = (mb_dev_cfg_t){ .ip = "192.168.177.33", .slave = 1,   .mfr = MB_MFR_FRONIUS, .role = MB_ROLE_INVERTER, .enabled = 1 };
    d[4] = (mb_dev_cfg_t){ .ip = "192.168.177.33", .slave = 240, .mfr = MB_MFR_FRONIUS, .role = MB_ROLE_GRID,     .enabled = 1 };
    return 5;
}

static void test_without_flag_first_wins(void)
{
    mb_dev_cfg_t d[MB_MAX_DEVICES];
    int n = list(d);
    CHECK_I(mb_active_grid(d, n), 0);          /* as before the choice existed */
}

static void test_flag_selects(void)
{
    mb_dev_cfg_t d[MB_MAX_DEVICES];
    int n = list(d);
    d[4].ctrl = 1;
    CHECK_I(mb_active_grid(d, n), 4);
}

static void test_flag_on_disabled_or_wrong_role_ignored(void)
{
    mb_dev_cfg_t d[MB_MAX_DEVICES];
    int n = list(d);
    d[4].ctrl = 1; d[4].enabled = 0;           /* switched off: Eltako steers */
    CHECK_I(mb_active_grid(d, n), 0);
    d[4].enabled = 1; d[4].ctrl = 0;
    d[3].ctrl = 1;                             /* an inverter cannot steer    */
    CHECK_I(mb_active_grid(d, n), 0);
    d[0].enabled = 0;                          /* Eltako off: Fronius meter   */
    CHECK_I(mb_active_grid(d, n), 4);
}

static void test_no_grid_meter(void)
{
    mb_dev_cfg_t d[MB_MAX_DEVICES];
    int n = list(d);
    d[0].role = MB_ROLE_PRODMETER; d[4].enabled = 0;
    CHECK_I(mb_active_grid(d, n), -1);
    CHECK_I(mb_active_grid(d, 0), -1);
}

static void test_layout_unchanged(void)
{
    /* ctrl took over the pad byte: the stored record must stay 68 bytes. */
    CHECK_I((int)sizeof(mb_dev_cfg_t), 68);
}

/* ------------- the control value: age and configuration -----------------
 * mb_gridctl_t is what modbus_tcp.c keeps the Eastron emulation's input in.
 * The poll publishes into it, modbus_tcp_grid_w_fresh() reads it. */

/* The four seconds start when the power answer ARRIVES, not when the poll of
 * the device is over. Total at second 0, then the optional counter read
 * hangs for 3 s: the value must be gone at second 4, not at second 7. */
static void test_age_counts_from_reception(void)
{
    mb_gridctl_t g = {0};
    uint32_t gen = mb_gridctl_reconf(&g);
    float w = 0;
    CHECK(!mb_gridctl_fresh(&g, 0, MB_CTRL_MAX_AGE_MS, &w));   /* nothing read yet */

    const uint32_t rx = 10000;                 /* answer received           */
    /* ...the worker is still busy with the counters until rx + 3000 ...    */
    CHECK(mb_gridctl_publish(&g, gen, -3000.0f, rx));
    CHECK(mb_gridctl_fresh(&g, rx + 3000, MB_CTRL_MAX_AGE_MS, &w));
    CHECK_F(w, -3000, 0.01);
    CHECK(mb_gridctl_fresh(&g, rx + 4000, MB_CTRL_MAX_AGE_MS, &w));
    CHECK(!mb_gridctl_fresh(&g, rx + 4001, MB_CTRL_MAX_AGE_MS, &w));
    CHECK(!mb_gridctl_fresh(&g, rx + 6000, MB_CTRL_MAX_AGE_MS, &w));   /* was "fresh" before */

    /* the millisecond counter wraps after 49 days; the age must not */
    CHECK(mb_gridctl_publish(&g, gen, 100.0f, 0xFFFFFF00u));
    CHECK(mb_gridctl_fresh(&g, 0x00000100u, MB_CTRL_MAX_AGE_MS, &w));
    CHECK(!mb_gridctl_fresh(&g, 0x00001000u, MB_CTRL_MAX_AGE_MS, &w));
}

/* A poll copies the device list, waits for the meter, and comes back. If the
 * list was replaced meanwhile -- same slot, but the sign flipped -- its
 * answer describes the old configuration. Hold the first answer back, change
 * the sign, release it: the emulation must stay in the bridge (no fresh
 * value) until the first answer read under the NEW configuration. */
static void test_answer_of_an_old_configuration_is_dropped(void)
{
    mb_gridctl_t g = {0};
    float w = 123;
    uint32_t gen_old = mb_gridctl_reconf(&g);          /* list loaded       */
    CHECK(mb_gridctl_publish(&g, gen_old, 2000.0f, 1000));
    CHECK(mb_gridctl_fresh(&g, 1500, MB_CTRL_MAX_AGE_MS, &w));

    /* worker starts a round under gen_old and waits for the meter ...      */
    uint32_t gen_new = mb_gridctl_reconf(&g);          /* sign inverted     */
    CHECK(gen_new != gen_old);
    CHECK(!mb_gridctl_fresh(&g, 1600, MB_CTRL_MAX_AGE_MS, &w));   /* dropped at once */

    /* ... and its answer arrives now: +2000 W, read with the OLD sign.     */
    CHECK(!mb_gridctl_publish(&g, gen_old, 2000.0f, 1700));
    CHECK(!mb_gridctl_fresh(&g, 1700, MB_CTRL_MAX_AGE_MS, &w));   /* still bridging  */
    CHECK(!g.valid);

    /* first answer of the new configuration ends the bridge                */
    CHECK(mb_gridctl_publish(&g, gen_new, -2000.0f, 2400));
    CHECK(mb_gridctl_fresh(&g, 2500, MB_CTRL_MAX_AGE_MS, &w));
    CHECK_F(w, -2000, 0.01);
}

/* ---------------------- phases next to the total ------------------------ */

static void test_phases_of_the_same_round_are_served_as_measured(void)
{
    const float ph[3] = { 100, 200, -300 };
    float out[3];
    CHECK_I(mb_phase_split(0, 5000, true, ph, 5000, 5500, MB_CTRL_MAX_AGE_MS, out), MB_SPLIT_REAL);
    CHECK_F(out[0], 100, 0.01); CHECK_F(out[1], 200, 0.01); CHECK_F(out[2], -300, 0.01);
    /* split read: the phase block arrives a second AFTER the total */
    CHECK_I(mb_phase_split(0, 5000, true, ph, 6000, 6100, MB_CTRL_MAX_AGE_MS, out), MB_SPLIT_REAL);
}

/* "Old phases say export, new total says import": the phase block of this
 * round is missing, the one before is still young. It used to win -- the Deye
 * was shown -900 W although the meter already read +1500 W. */
static void test_old_phases_never_override_a_newer_total(void)
{
    const float old_ph[3] = { -500, -300, -100 };      /* sum -900: export   */
    float out[3];
    mb_split_t r = mb_phase_split(1500.0f, 6000, true, old_ph, 5000, 6200,
                                  MB_CTRL_MAX_AGE_MS, out);
    CHECK_I(r, MB_SPLIT_EST);                          /* flagged as estimated */
    CHECK_F(out[0] + out[1] + out[2], 1500, 0.01);     /* the NEW total       */
    /* the imbalance between the phases is the last one measured */
    CHECK_F(out[1] - out[0], 200, 0.01);
    CHECK_F(out[2] - out[1], 200, 0.01);
    CHECK_F(out[0], 300, 0.01);                        /* -500 + 2400/3       */
}

static void test_missing_or_expired_phases_split_evenly(void)
{
    const float ph[3] = { -500, -300, -100 };
    float out[3];
    /* never read */
    CHECK_I(mb_phase_split(900, 6000, false, ph, 0, 6100, MB_CTRL_MAX_AGE_MS, out), MB_SPLIT_EVEN);
    CHECK_F(out[0], 300, 0.01); CHECK_F(out[1], 300, 0.01); CHECK_F(out[2], 300, 0.01);
    /* read, but older than the control window: not even good for an estimate */
    CHECK_I(mb_phase_split(900, 6000, true, ph, 1000, 6100, MB_CTRL_MAX_AGE_MS, out), MB_SPLIT_EVEN);
    CHECK_F(out[0] + out[1] + out[2], 900, 0.01);
}

/* A quantity without a source is NAN in modbus_tcp_status_t; this is the test
 * consumers use before they print or learn from it. */
static void test_a_missing_value_is_not_a_number(void)
{
    CHECK(mb_val_ok(0.0f));
    CHECK(mb_val_ok(-4200.5f));
    CHECK(!mb_val_ok(NAN));
    CHECK(!mb_val_ok(INFINITY));
    CHECK(!(NAN > 0.0f));        /* what the "byd_soc > 0" guards rely on */
}

/* ============ the review of 2026-12-21 (agenten.md) ===================== */

/* ------------- 2.1: not configured / failed / measured 0 W --------------
 * 2 kW PV, 1 kW from the grid, the Deye discharging 3 kW, read over RS485
 * only: 6 kW of house load. The RS485 poll fails. Nothing else changes --
 * and 3 kW used to be stored as the new load. */
static bool house(mb_rtu_deye_state_t rtu, float rtu_w, bool ac_v, float ac_w, float *h)
{
    float deye = 0; bool missing = false;
    bool deye_v = mb_deye_term(ac_v, ac_w, false, 0, rtu, rtu_w, &deye, &missing);
    return mb_house_balance(true, 2000, true, 1000, false, 0, deye_v, deye, missing, h);
}

static void test_a_failed_deye_reading_is_not_zero_watts(void)
{
    float h = -1;

    CHECK(house(MB_RTU_DEYE_OK, 3000, false, 0, &h));
    CHECK_F(h, 6000, 0.01);

    /* measurement failed: no balance at all -- above all not 3000 */
    h = -1;
    CHECK(!house(MB_RTU_DEYE_FAILED, 0, false, 0, &h));
    CHECK_F(h, -1, 0);

    /* measured 0 W is a measurement */
    CHECK(house(MB_RTU_DEYE_OK, 0, false, 0, &h));
    CHECK_F(h, 3000, 0.01);

    /* no Deye read over RS485 at all: there is no such term, the balance stands */
    CHECK(house(MB_RTU_DEYE_NONE, 0, false, 0, &h));
    CHECK_F(h, 3000, 0.01);

    /* the AC meter in front of the Deye still delivers: RS485 is not needed */
    CHECK(house(MB_RTU_DEYE_FAILED, 0, true, 3000, &h));
    CHECK_F(h, 6000, 0.01);
    /* ...and it wins over the battery register, as before */
    CHECK(house(MB_RTU_DEYE_OK, 2800, true, 3000, &h));
    CHECK_F(h, 6000, 0.01);

    /* the sources in order, and what "missing" means */
    float w = 0; bool miss = true;
    CHECK(mb_deye_term(false, 0, true, 1500, MB_RTU_DEYE_OK, 1700, &w, &miss));
    CHECK_F(w, 1700, 0.01);                          /* RS485 over the TCP register */
    CHECK(!miss);
    CHECK(mb_deye_term(false, 0, true, 1500, MB_RTU_DEYE_FAILED, 0, &w, &miss));
    CHECK_F(w, 1500, 0.01);                          /* TCP still there: no hole */
    CHECK(!miss);
    CHECK(!mb_deye_term(false, 0, false, 0, MB_RTU_DEYE_NONE, 0, &w, &miss));
    CHECK(!miss);
    CHECK(!mb_deye_term(false, 0, false, 0, MB_RTU_DEYE_FAILED, 0, &w, &miss));
    CHECK(miss);

    /* the balance: a hole anywhere withholds it, and it never goes below 0 */
    CHECK(!mb_house_balance(false, 0, true, 1000, false, 0, false, 0, false, &h));
    CHECK(!mb_house_balance(true, 2000, false, 0, false, 0, false, 0, false, &h));
    CHECK(!mb_house_balance(true, 2000, true, 1000, true, 500, false, 0, true, &h));
    CHECK(mb_house_balance(true, 2000, true, -5000, true, 500, true, 300, false, &h));
    CHECK_F(h, 0, 0);
}

/* A reading nobody refreshes turns into "failed" by itself; "no source"
 * stays "no source". */
static void test_an_rtu_reading_ages_into_failed(void)
{
    mb_rtu_deye_t d = { .st = MB_RTU_DEYE_OK, .w = 3000, .soc = 60, .ms = 1000 };
    CHECK_I(mb_rtu_deye_judge(&d, 1000, 20000), MB_RTU_DEYE_OK);
    CHECK_I(mb_rtu_deye_judge(&d, 21000, 20000), MB_RTU_DEYE_OK);
    CHECK_I(mb_rtu_deye_judge(&d, 21001, 20000), MB_RTU_DEYE_FAILED);
    d.st = MB_RTU_DEYE_FAILED;
    CHECK_I(mb_rtu_deye_judge(&d, 1000, 20000), MB_RTU_DEYE_FAILED);
    d.st = MB_RTU_DEYE_NONE;
    CHECK_I(mb_rtu_deye_judge(&d, 999999, 20000), MB_RTU_DEYE_NONE);
    /* across the 32-bit millisecond wrap */
    d = (mb_rtu_deye_t){ .st = MB_RTU_DEYE_OK, .ms = 0xFFFFFF00u };
    CHECK_I(mb_rtu_deye_judge(&d, 0x00000100u, 20000), MB_RTU_DEYE_OK);
}

/* ------------- 2.2: battery discharge is not solar production -----------
 * Night. The BYD delivers 2 kW through the hybrid, solar DC is 0 W, and the
 * SoC read succeeds on one round and fails on the next. The split used to
 * follow the SoC read: every failed one booked 2 kW of PV. */
static void test_a_hybrid_stays_a_hybrid_when_the_soc_read_fails(void)
{
    mb_fro_split_t o;
    bool proven = false;
    float pv_booked = 0;
    for (int round = 0; round < 10; round++) {
        bool have_soc = (round % 2) == 0;            /* succeeds, fails, succeeds ... */
        if (have_soc) proven = true;                 /* what poll_device_io keeps in the cache */
        mb_fronius_split(true, proven, true, true, true, 2000, true, 0, &o);
        CHECK(o.pv_v);
        CHECK_F(o.pv, 0, 0);                         /* never 2000 */
        CHECK(o.bat_v);
        CHECK_F(o.bat_w, 2000, 0.01);                /* the battery, + discharge */
        CHECK(!o.bat_missing && !o.pv_missing);
        pv_booked += o.pv;
    }
    CHECK_F(pv_booked, 0, 0);

    /* by day: 3 kW solar DC, 1 kW of it into the battery */
    mb_fronius_split(true, true, true, true, true, 2000, true, 3000, &o);
    CHECK_F(o.pv, 3000, 0.01);
    CHECK_F(o.bat_w, -1000, 0.01);

    /* only a part answers: book what can still be shown, flag the rest */
    mb_fronius_split(true, true, true, true, true, 2000, false, 0, &o);       /* AC only */
    CHECK(!o.pv_v);                                  /* AC alone cannot be told apart */
    CHECK(o.pv_missing);
    CHECK(!o.bat_v);
    CHECK(o.bat_missing);
    mb_fronius_split(true, true, true, true, false, 0, true, 1200, &o);       /* DC only */
    CHECK(o.pv_v);
    CHECK_F(o.pv, 1200, 0.01);
    CHECK(!o.pv_missing);
    CHECK(!o.bat_v);
    CHECK(o.bat_missing);
    mb_fronius_split(true, true, true, true, false, 0, false, 0, &o);         /* SoC only */
    CHECK(!o.pv_v && o.pv_missing && !o.bat_v && o.bat_missing);

    /* role BATTERY: the same unit, but it books no PV */
    mb_fronius_split(true, true, true, false, true, 2000, true, 500, &o);
    CHECK(!o.pv_v && !o.pv_missing);
    CHECK_F(o.bat_w, 1500, 0.01);

    /* a plain string inverter: PV = AC, exactly as before, whatever DC says */
    mb_fronius_split(false, false, true, true, true, 4000, true, 4150, &o);
    CHECK(o.pv_v);
    CHECK_F(o.pv, 4000, 0.01);
    CHECK(!o.bat_v && !o.bat_missing && !o.pv_missing);
    mb_fronius_split(false, false, true, true, true, -12, false, 0, &o);      /* night draw */
    CHECK_F(o.pv, 0, 0);
    mb_fronius_split(false, false, true, true, false, 0, true, 4150, &o);     /* no AC: nothing, as before */
    CHECK(!o.pv_v && !o.pv_missing && !o.bat_v && !o.bat_missing);

    /* storage model, but it has never delivered a SoC (a GEN24 without a
     * battery): a plain inverter -- no phantom battery out of the losses */
    mb_fronius_split(true, false, true, true, true, 4000, true, 4150, &o);
    CHECK_F(o.pv, 4000, 0.01);
    CHECK(!o.bat_v && !o.bat_missing);
    /* ...unless the AC side clearly delivers more than the sun does: then
     * there IS a battery behind it, and its discharge is not booked as PV
     * even before the first SoC came in (restart at night) */
    mb_fronius_split(true, false, true, true, true, 2000, true, 0, &o);
    CHECK(o.pv_v);
    CHECK_F(o.pv, 0, 0);
    CHECK(o.bat_missing);
    mb_fronius_split(true, false, true, true, true, 2000, true, 1900, &o);    /* inside the margin */
    CHECK_F(o.pv, 2000, 0.01);
    CHECK(!o.bat_missing);
}

/* ------------- E / 2.2: before the first SoC, with the DC read failing ---
 * The unit carries the storage model and a DC model, the battery is not
 * proven yet (restart at night, SoC reads failing) -- and in this round the
 * DC read fails as well. AC alone was then still booked as PV: 2 kW of
 * battery discharge as sunshine. */
static void test_ac_alone_is_not_pv_before_the_first_soc(void)
{
    mb_fro_split_t o;
    mb_fronius_split(true, false, true, true, true, 2000, false, 0, &o);
    CHECK(!o.pv_v);
    CHECK(o.pv_missing);                             /* a hole, not 2000 W and not 0 W */
    CHECK(!o.bat_v);
    /* role BATTERY books no PV either way */
    mb_fronius_split(true, false, true, false, true, 2000, false, 0, &o);
    CHECK(!o.pv_v && !o.pv_missing);
    /* a unit with the storage model but NO DC model has nothing else to go
     * by: PV = AC, as before */
    mb_fronius_split(true, false, false, true, true, 2000, false, 0, &o);
    CHECK(o.pv_v);
    CHECK_F(o.pv, 2000, 0.01);
    /* and a plain inverter is untouched by all of this */
    mb_fronius_split(false, false, true, true, true, 2000, false, 0, &o);
    CHECK(o.pv_v && !o.pv_missing);
    CHECK_F(o.pv, 2000, 0.01);
}

/* ------------- B4: one of several PV sources stops delivering ------------
 * East 2 kW, West 3 kW, grid 1 kW import, batteries idle: 6 kW of house
 * load. When only West's poll fails the plant has not changed -- and the
 * house must not become 3 kW. */
static mb_pv_src_t pv_src(bool fresh, bool had, float pv)
{
    return (mb_pv_src_t){ .expected = true, .fresh = fresh, .pv_v = fresh, .had = had, .pv = pv };
}

static bool house_of(const mb_pv_sum_t *ps, float grid, float *h)
{
    return mb_house_balance(ps->pv_v, ps->pv, true, grid, false, 0, false, 0, false, h);
}

static void test_a_missing_pv_source_makes_the_sum_partial(void)
{
    mb_pv_src_t s[3];
    mb_pv_sum_t ps;
    float h = -1;
    memset(s, 0, sizeof(s));                         /* s[2]: the grid meter, not a PV source */

    /* both deliver */
    s[0] = pv_src(true, true, 2000); s[1] = pv_src(true, true, 3000);
    mb_pv_sum(s, 3, MB_SUN_UP, &ps);
    CHECK(ps.pv_v && !ps.partial);
    CHECK_F(ps.pv, 5000, 0.01);
    CHECK(house_of(&ps, 1000, &h));
    CHECK_F(h, 6000, 0.01);

    /* West goes quiet by day (its last value: 3 kW): a hole, the rest a part */
    s[1] = pv_src(false, true, 3000);
    mb_pv_sum(s, 3, MB_SUN_UP, &ps);
    CHECK(ps.partial);
    CHECK(!ps.pv_v);
    CHECK_F(ps.pv, 2000, 0.01);                      /* shown as "at least", never balanced */
    CHECK_I(ps.n_gap, 1);
    h = -1;
    CHECK(!house_of(&ps, 1000, &h));                 /* no 3 kW house: no value */

    /* the same from the START: West has never been read */
    s[1] = pv_src(false, false, 0);
    mb_pv_sum(s, 3, MB_SUN_UP, &ps);
    CHECK(ps.partial && !ps.pv_v);
    CHECK(!house_of(&ps, 1000, &h));
    /* ...and nothing at all read yet, by day: no PV value, not 0 W */
    s[0] = pv_src(false, false, 0);
    mb_pv_sum(s, 3, MB_SUN_UP, &ps);
    CHECK(ps.partial && !ps.pv_v);
    CHECK_I(ps.n_gap, 2);

    /* West returns: the full sum again, at once */
    s[0] = pv_src(true, true, 2000); s[1] = pv_src(true, true, 2900);
    mb_pv_sum(s, 3, MB_SUN_UP, &ps);
    CHECK(ps.pv_v && !ps.partial);
    CHECK_F(ps.pv, 4900, 0.01);
    CHECK(house_of(&ps, 1000, &h));
    CHECK_F(h, 5900, 0.01);

    /* answering, but without a PV value this round: a hole just the same */
    s[1] = pv_src(true, true, 3000); s[1].pv_v = false;
    mb_pv_sum(s, 3, MB_SUN_UP, &ps);
    CHECK(ps.partial && !ps.pv_v);
    s[1].pv_miss = true;                             /* the hybrid's own flag */
    mb_pv_sum(s, 3, MB_SUN_UP, &ps);
    CHECK(ps.partial && !ps.pv_v);
    CHECK_I(ps.n_gap, 1);
}

static void test_a_sleeping_inverter_is_zero_not_a_gap(void)
{
    mb_pv_src_t s[2];
    mb_pv_sum_t ps;
    float h = -1;

    /* night: both switched off and silent -> 0 W, measured; the balance holds */
    s[0] = pv_src(false, true, 12); s[1] = pv_src(false, true, 0);
    mb_pv_sum(s, 2, MB_SUN_DOWN, &ps);
    CHECK(ps.pv_v && !ps.partial);
    CHECK_F(ps.pv, 0, 0);
    CHECK_I(ps.n_night, 2);
    CHECK(house_of(&ps, 800, &h));
    CHECK_F(h, 800, 0.01);
    /* night, restart: never read -- still night */
    s[0] = pv_src(false, false, 0); s[1] = pv_src(false, false, 0);
    mb_pv_sum(s, 2, MB_SUN_DOWN, &ps);
    CHECK(ps.pv_v && !ps.partial);
    /* night, and it went quiet at 3 kW hours ago: the sun is down, 0 W */
    s[1] = pv_src(false, true, 3000);
    mb_pv_sum(s, 2, MB_SUN_DOWN, &ps);
    CHECK(ps.pv_v && !ps.partial);

    /* dusk: West fell asleep with 40 W while East still trickles 150 W */
    s[0] = pv_src(true, true, 150); s[1] = pv_src(false, true, 40);
    mb_pv_sum(s, 2, MB_SUN_LOW, &ps);
    CHECK(ps.pv_v && !ps.partial);
    CHECK_F(ps.pv, 150, 0.01);
    /* low sun, but it went out at 1.5 kW: that is no going to sleep */
    s[1] = pv_src(false, true, 1500);
    mb_pv_sum(s, 2, MB_SUN_LOW, &ps);
    CHECK(ps.partial && !ps.pv_v);
    /* low sun, never read, a neighbour producing: unknown, a gap */
    s[1] = pv_src(false, false, 0);
    mb_pv_sum(s, 2, MB_SUN_LOW, &ps);
    CHECK(ps.partial);

    /* a dark day (snow): the sun is up, the one that answers makes 0 W, the
     * other never woke up -> asleep, not missing */
    s[0] = pv_src(true, true, 0); s[1] = pv_src(false, true, 0);
    mb_pv_sum(s, 2, MB_SUN_UP, &ps);
    CHECK(ps.pv_v && !ps.partial);
    s[1] = pv_src(false, false, 0);                  /* ...also right after a restart */
    mb_pv_sum(s, 2, MB_SUN_UP, &ps);
    CHECK(ps.pv_v && !ps.partial);
    s[1] = pv_src(false, true, 2500);                /* but not one that dropped out under load */
    mb_pv_sum(s, 2, MB_SUN_UP, &ps);
    CHECK(ps.partial);
    /* asleep since last night, the neighbour produces by day: it should be
     * awake -- a gap */
    s[0] = pv_src(true, true, 1800); s[1] = pv_src(false, true, 20);
    mb_pv_sum(s, 2, MB_SUN_UP, &ps);
    CHECK(ps.partial && !ps.pv_v);

    /* no clock, no location: only what the devices themselves show */
    s[0] = pv_src(true, true, 2000); s[1] = pv_src(false, false, 0);
    mb_pv_sum(s, 2, MB_SUN_UNKNOWN, &ps);            /* a neighbour produces: there is light */
    CHECK(ps.partial);
    s[0] = pv_src(true, true, 0); s[1] = pv_src(false, true, 30);
    mb_pv_sum(s, 2, MB_SUN_UNKNOWN, &ps);            /* dark all round */
    CHECK(ps.pv_v && !ps.partial);
    s[0] = pv_src(false, true, 3000);                /* a single one that stopped at 3 kW */
    mb_pv_sum(s, 1, MB_SUN_UNKNOWN, &ps);
    CHECK(ps.partial);
    s[0] = pv_src(false, true, 30);                  /* a single one that went to sleep: */
    mb_pv_sum(s, 1, MB_SUN_UNKNOWN, &ps);            /* nothing provable, as before --   */
    CHECK(!ps.pv_v && !ps.partial);                  /* no value, but no hole either     */
    CHECK_F(ps.pv, 0, 0);

    /* the sun itself */
    CHECK_I(mb_sun_judge(false, 40), MB_SUN_UNKNOWN);
    CHECK_I(mb_sun_judge(true, -0.5f), MB_SUN_DOWN);
    CHECK_I(mb_sun_judge(true, 3), MB_SUN_LOW);
    CHECK_I(mb_sun_judge(true, 8), MB_SUN_UP);
}

/* ------------- B6: validity per field of the device table ---------------- */
static void test_a_device_value_is_shown_only_when_measured(void)
{
    /* a hybrid, everything measured, the battery idle: a real 0 W */
    mb_dev_live_t l = { .connected = true, .pv_meas = true, .w_meas = true, .soc_meas = true,
                        .pv_w = 1200, .w = 0, .soc = 65 };
    CHECK(mb_dev_pv_ok(&l) && mb_dev_bat_ok(&l) && mb_dev_soc_ok(&l));
    /* 65 %, the DC read failed: no battery power, no PV -- the SoC stands */
    l = (mb_dev_live_t){ .connected = true, .soc_meas = true, .soc = 65,
                         .pv_unknown = true, .w_unknown = true };
    CHECK(!mb_dev_pv_ok(&l) && !mb_dev_bat_ok(&l) && mb_dev_soc_ok(&l));
    /* the SoC read failed: power measured, "0 %" is not a state of charge */
    l = (mb_dev_live_t){ .connected = true, .pv_meas = true, .w_meas = true, .soc_unknown = true };
    CHECK(mb_dev_pv_ok(&l) && mb_dev_bat_ok(&l) && !mb_dev_soc_ok(&l));
    /* a valid 0 % is a value */
    l = (mb_dev_live_t){ .connected = true, .w_meas = true, .soc_meas = true, .soc = 0 };
    CHECK(mb_dev_soc_ok(&l));
    /* a grid meter has none of the three; a device that is gone neither */
    l = (mb_dev_live_t){ .connected = true, .w = 1000 };
    CHECK(!mb_dev_pv_ok(&l) && !mb_dev_bat_ok(&l) && !mb_dev_soc_ok(&l));
    l = (mb_dev_live_t){ .connected = false, .pv_meas = true, .w_meas = true, .soc_meas = true };
    CHECK(!mb_dev_pv_ok(&l) && !mb_dev_bat_ok(&l) && !mb_dev_soc_ok(&l));
}

/* ------------- F04: the Deye's SoC register as a measurement ------------ */
static void test_a_deye_soc_register_is_a_percentage_or_nothing(void)
{
    CHECK_F(mb_deye_soc_pct(0), 0, 0.001);           /* empty is a value */
    CHECK_F(mb_deye_soc_pct(57), 57, 0.001);
    CHECK_F(mb_deye_soc_pct(100), 100, 0.001);
    CHECK(isnan(mb_deye_soc_pct(101)));              /* no percentage ... */
    CHECK(isnan(mb_deye_soc_pct(0xFFFF)));           /* ... and "no value" */
    CHECK(!mb_val_ok(mb_deye_soc_pct(0xFFFF)));
}

/* ------------- F19: battery equipment is not momentary measurability -----
 * The page shows a battery line by bat_has (mb_dev_has_battery) and fills it
 * by the per-field flags. Three devices: an empty hybrid at rest, a hybrid
 * whose battery part does not answer, a pure PV inverter. */
static void test_battery_equipment_is_not_measurability(void)
{
    /* who has a battery at all */
    CHECK(mb_dev_has_battery(MB_ROLE_BATTERY, false));      /* by role, from the start */
    CHECK(mb_dev_has_battery(MB_ROLE_INVERTER, true));      /* a hybrid that showed it */
    CHECK(!mb_dev_has_battery(MB_ROLE_INVERTER, false));    /* pure PV inverter */
    CHECK(!mb_dev_has_battery(MB_ROLE_GRID, true));         /* a meter never */
    CHECK(!mb_dev_has_battery(MB_ROLE_PRODMETER, true));
    CHECK(!mb_dev_has_battery(MB_ROLE_DEYE_METER, true));

    /* a Deye shows its battery by the voltage, also when empty and idle */
    CHECK(mb_deye_shows_battery(5120, 0));                  /* 51.2 V, 0 % */
    CHECK(mb_deye_shows_battery(0, 40));                    /* a SoC proves it too */
    CHECK(!mb_deye_shows_battery(0, 0));                    /* an empty port */
    CHECK(!mb_deye_shows_battery(30, 0xFFFF));              /* 0xFFFF proves nothing */
    CHECK(!mb_deye_shows_battery(0, 101));

    /* empty hybrid at rest: battery there, 0 W and 0 % both measured */
    mb_dev_live_t l = { .connected = true, .role = MB_ROLE_INVERTER, .bat_has = true,
                        .pv_meas = true, .w_meas = true, .soc_meas = true,
                        .pv_w = 0, .w = 0, .soc = 0 };
    CHECK(l.bat_has && mb_dev_bat_ok(&l) && mb_dev_soc_ok(&l));
    CHECK_I(mb_dev_last_mask(&l), MB_DEV_LAST_PV | MB_DEV_LAST_BAT | MB_DEV_LAST_SOC);

    /* hybrid whose battery part does not answer: battery there, no values */
    l = (mb_dev_live_t){ .connected = true, .role = MB_ROLE_INVERTER, .bat_has = true,
                         .pv_meas = true, .w_unknown = true, .soc_unknown = true };
    CHECK(l.bat_has && !mb_dev_bat_ok(&l) && !mb_dev_soc_ok(&l));
    CHECK_I(mb_dev_last_mask(&l), MB_DEV_LAST_PV);

    /* the same hybrid gone quiet: still a battery, nothing measurable now, its
     * last answered round is remembered */
    l.connected = false;
    CHECK(l.bat_has && !mb_dev_pv_ok(&l));
    CHECK_I(mb_dev_last_mask(&l), MB_DEV_LAST_PV);

    /* pure PV inverter: no battery, whatever its battery flags say */
    l = (mb_dev_live_t){ .connected = true, .role = MB_ROLE_INVERTER, .bat_has = false,
                         .pv_meas = true, .pv_w = 3400 };
    CHECK(!l.bat_has && !mb_dev_bat_ok(&l) && !mb_dev_soc_ok(&l));
    CHECK_I(mb_dev_last_mask(&l), MB_DEV_LAST_PV);
}

/* ------------- 4.3: two grid meters side by side -------------------------
 * Purely an observer: sections of 2 s, a pair = both meters in one section. */
static mb_cmp_t s_ring;                              /* ~19 kB: not on the stack */

static void test_meter_compare_pairs_and_deviation(void)
{
    memset(&s_ring, 0, sizeof(s_ring));
    int64_t t0 = 1000000;
    mb_cmp_reset(&s_ring, t0);
    mb_cmp_result_t r;

    /* nothing yet: no sections, no division by zero */
    mb_cmp_eval(&s_ring, 0, 1, t0 + 500, &r);
    CHECK_I(r.slots, 0);
    CHECK_I(r.pairs, 0);
    CHECK_F(r.diff_w, 0, 0);

    /* 100 s, both once a second. Meter 1 reads 40 W more in total, and its
     * L2 and L3 are swapped against meter 0. */
    for (int sec = 0; sec < 100; sec++) {
        int64_t t = t0 + 2000 + sec * 1000;          /* starts on a section edge */
        const float pa[3] = { 500, -800, 1200 };
        const float pb[3] = { 520, 1210, -790 };
        mb_cmp_feed(&s_ring, 0, t + 100, 900, pa);
        mb_cmp_feed(&s_ring, 1, t + 600, 940, pb);
    }
    int64_t now = t0 + 2000 + 100 * 1000 + 100;      /* in the section after the last one */
    mb_cmp_eval(&s_ring, 0, 1, now, &r);
    CHECK_I(r.slots, 50);
    CHECK_I(r.window_s, 100);
    CHECK_I(r.pairs, 50);
    CHECK_I(r.pairs_ph, 50);
    CHECK_I(r.miss_a, 0);
    CHECK_I(r.miss_b, 0);
    CHECK_F(r.mean_a_w, 900, 0.01);
    CHECK_F(r.mean_b_w, 940, 0.01);
    CHECK_F(r.diff_w, 40, 0.01);
    CHECK_F(r.absdiff_w, 40, 0.01);
    CHECK_I(r.sign, 0);                              /* the totals agree ... */
    CHECK_F(r.ph_diff_w[0], 20, 0.01);
    CHECK_I(r.ph_sign[0], 0);
    CHECK_F(r.ph_diff_w[1], 2010, 0.01);             /* ... two phases do not */
    CHECK_F(r.ph_diff_w[2], -1990, 0.01);
    CHECK_I(r.ph_sign[1], 50);
    CHECK_I(r.ph_sign[2], 50);

    /* the other way round: same pairs, the deviation flips */
    mb_cmp_result_t q;
    mb_cmp_eval(&s_ring, 1, 0, now, &q);
    CHECK_I(q.pairs, 50);
    CHECK_F(q.diff_w, -40, 0.01);

    /* a meter that is not fed at all: every section is a dropout, no pairs */
    mb_cmp_eval(&s_ring, 0, 2, now, &r);
    CHECK_I(r.pairs, 0);
    CHECK_I(r.miss_a, 0);
    CHECK_I(r.miss_b, 50);
    CHECK_F(r.diff_w, 0, 0);
}

static void test_meter_compare_dropouts_signs_and_window(void)
{
    memset(&s_ring, 0, sizeof(s_ring));
    int64_t t0 = 5000000;
    mb_cmp_reset(&s_ring, t0);
    mb_cmp_result_t r;

    /* 20 sections. Meter 1 is wired the other way round (sign flipped), has
     * no phases, and drops out for sections 5..8. Near zero nothing counts
     * as a contradiction. */
    for (int k = 0; k < 20; k++) {
        int64_t t = t0 + 2000 + (int64_t)k * MB_CMP_SLOT_MS;
        float w = (k < 10) ? 600.0f : 30.0f;         /* the last ten: about zero */
        const float p[3] = { w / 3, w / 3, w / 3 };
        mb_cmp_feed(&s_ring, 0, t + 200, w, p);
        mb_cmp_feed(&s_ring, 0, t + 1200, w, p);     /* twice a section: averaged */
        if (k < 5 || k > 8) mb_cmp_feed(&s_ring, 1, t + 700, -w, NULL);
    }
    int64_t now = t0 + 2000 + 20 * MB_CMP_SLOT_MS + 10;
    mb_cmp_eval(&s_ring, 0, 1, now, &r);
    CHECK_I(r.slots, 20);
    CHECK_I(r.miss_a, 0);
    CHECK_I(r.miss_b, 4);
    CHECK_I(r.pairs, 16);
    CHECK_I(r.pairs_ph, 0);                          /* meter 1 has no phases */
    CHECK_I(r.sign, 6);                              /* sections 0..4 and 9; not the ones near 0 */
    CHECK_F(r.mean_a_w, (6 * 600.0 + 10 * 30.0) / 16, 0.01);
    CHECK_F(r.absdiff_w, (6 * 1200.0 + 10 * 60.0) / 16, 0.01);
    CHECK_F(r.ph_diff_w[0], 0, 0);

    /* the section under way is left out: meter 1 has simply not come yet */
    mb_cmp_feed(&s_ring, 0, now, 600, NULL);
    mb_cmp_eval(&s_ring, 0, 1, now + 5, &r);
    CHECK_I(r.slots, 20);
    CHECK_I(r.miss_b, 4);

    /* ten minutes and no more: after an hour of pairs the window is the
     * ring, and what is older has been overwritten */
    mb_cmp_reset(&s_ring, t0);
    for (int k = 0; k < 1800; k++) {
        int64_t t = t0 + 2000 + (int64_t)k * MB_CMP_SLOT_MS;
        float w = (k < 1700) ? 100.0f : 1000.0f;     /* only the tail is 1000 */
        mb_cmp_feed(&s_ring, 0, t + 100, w, NULL);
        mb_cmp_feed(&s_ring, 1, t + 900, w + 10, NULL);
    }
    now = t0 + 2000 + 1800LL * MB_CMP_SLOT_MS + 10;
    mb_cmp_eval(&s_ring, 0, 1, now, &r);
    CHECK_I(r.slots, MB_CMP_SLOTS - 1);
    CHECK_I(r.window_s, (MB_CMP_SLOTS - 1) * 2);
    CHECK_I(r.pairs, MB_CMP_SLOTS - 1);
    CHECK_F(r.diff_w, 10, 0.01);
    CHECK_F(r.mean_a_w, (199 * 100.0 + 100 * 1000.0) / 299, 0.5);

    /* both meters gone for a while: the old sections do not come back as
     * pairs, they are dropouts of both */
    now += 100LL * MB_CMP_SLOT_MS;
    mb_cmp_eval(&s_ring, 0, 1, now, &r);
    CHECK_I(r.slots, MB_CMP_SLOTS - 1);
    CHECK_I(r.pairs, 199);
    CHECK_I(r.miss_a, 100);
    CHECK_I(r.miss_b, 100);

    /* a new device list: everything before it is void at once */
    mb_cmp_reset(&s_ring, now);
    mb_cmp_eval(&s_ring, 0, 1, now + 3 * MB_CMP_SLOT_MS, &r);
    CHECK_I(r.pairs, 0);
    CHECK_I(r.slots, 2);                             /* the partial first section is left out */
    CHECK_I(r.miss_a, 2);

    /* out-of-range arguments do nothing */
    mb_cmp_feed(&s_ring, MB_CMP_METERS, now, 1, NULL);
    mb_cmp_feed(&s_ring, -1, now, 1, NULL);
    mb_cmp_eval(&s_ring, 0, MB_CMP_METERS, now, &r);
    CHECK_I(r.slots, 0);
    CHECK(mb_cmp_sign_clash(-200, 300, 100));
    CHECK(!mb_cmp_sign_clash(-200, 30, 100));
    CHECK(!mb_cmp_sign_clash(200, 300, 100));
}

int main(void)
{
    RUN(test_without_flag_first_wins);
    RUN(test_flag_selects);
    RUN(test_flag_on_disabled_or_wrong_role_ignored);
    RUN(test_no_grid_meter);
    RUN(test_layout_unchanged);
    RUN(test_age_counts_from_reception);
    RUN(test_answer_of_an_old_configuration_is_dropped);
    RUN(test_phases_of_the_same_round_are_served_as_measured);
    RUN(test_old_phases_never_override_a_newer_total);
    RUN(test_missing_or_expired_phases_split_evenly);
    RUN(test_a_missing_value_is_not_a_number);
    RUN(test_a_failed_deye_reading_is_not_zero_watts);
    RUN(test_an_rtu_reading_ages_into_failed);
    RUN(test_a_hybrid_stays_a_hybrid_when_the_soc_read_fails);
    RUN(test_ac_alone_is_not_pv_before_the_first_soc);
    RUN(test_a_missing_pv_source_makes_the_sum_partial);
    RUN(test_a_sleeping_inverter_is_zero_not_a_gap);
    RUN(test_a_device_value_is_shown_only_when_measured);
    RUN(test_a_deye_soc_register_is_a_percentage_or_nothing);
    RUN(test_battery_equipment_is_not_measurability);
    RUN(test_meter_compare_pairs_and_deviation);
    RUN(test_meter_compare_dropouts_signs_and_window);
    return t_report("mb_grid");
}
