#include "harness.h"
#include "fakes.h"

/* The energy manager's settings come from a web form and from MQTT. What
 * matters: nothing out of range gets stored, the Tibber token can only be
 * set on purpose, and a stored record survives a restart. */
#include "em_cfg.c"

static em_cfg_t base(void)
{
    em_cfg_t c;
    memset(&c, 0, sizeof(c));
    c.lat = 48.80912f; c.lon = 9.27697f;
    c.nplanes = 2;
    snprintf(c.plane[0].name, sizeof(c.plane[0].name), "Ost");
    c.plane[0].kwp = 4.5f; c.plane[0].tilt = 30; c.plane[0].azimuth = 90;  c.plane[0].meter = 1;
    snprintf(c.plane[1].name, sizeof(c.plane[1].name), "Süd");
    c.plane[1].kwp = 5.2f; c.plane[1].tilt = 35; c.plane[1].azimuth = 180; c.plane[1].meter = 3;
    c.deye_kwh = 30.0f; c.byd_kwh = 7.7f; c.byd_reserve_pct = 10;
    c.charge_kw = 3.0f; c.min_spread_ct = 3.0f; c.cycle_cost_ct = 2.0f;
    c.soc_min_pct = 15; c.soc_max_pct = 95; c.mode = EM_MODE_SHADOW;
    return c;
}

static void reset(void)
{
    fake_nvs_reset();
    fake_nvs_reset_em();
    memset(&s_cfg, 0, sizeof(s_cfg));
}

static void test_a_good_record_is_stored_and_loaded(void)
{
    reset();
    em_cfg_t c = base();
    c.plane[1].ac_w = 5000;
    char err[100] = "";
    CHECK_I(em_cfg_set(&c, err, sizeof(err)), ESP_OK);
    memset(&s_cfg, 0, sizeof(s_cfg));
    em_cfg_init();                               /* the restart */
    em_cfg_t back;
    em_cfg_get(&back);
    CHECK_I(back.nplanes, 2);
    CHECK(strcmp(back.plane[1].name, "Süd") == 0);
    CHECK_F(back.plane[1].kwp, 5.2, 1e-5);
    CHECK_I(back.plane[0].azimuth, 90);
    CHECK_I(back.plane[1].ac_w, 5000);
    CHECK_I(back.plane[0].ac_w, 0);              /* none */
    CHECK_I(back.mode, EM_MODE_SHADOW);
    CHECK_F(back.lat, 48.80912, 1e-4);
}

static void test_out_of_range_is_refused_and_changes_nothing(void)
{
    reset();
    em_cfg_t good = base();
    char err[100];
    em_cfg_set(&good, err, sizeof(err));

    for (int i = 0; i < 14; i++) {                /* one bad field each */
        em_cfg_t c = base();
        switch (i) {
        case 0:  c.plane[0].kwp = 0.0f; break;
        case 1:  c.plane[0].tilt = 91; break;
        case 2:  c.plane[0].azimuth = 360; break;
        case 3:  c.plane[0].meter = 8; break;
        case 4:  c.lat = 95.0f; break;
        case 5:  c.deye_kwh = -1.0f; break;
        case 6:  c.byd_reserve_pct = 101; break;
        case 7:  c.charge_kw = 25.0f; break;
        case 8:  c.soc_min_pct = 90; c.soc_max_pct = 95; break;
        case 9:  c.mode = 3; break;
        case 10: c.plane[1].kwp = NAN; break;
        case 11: c.nplanes = EM_MAX_PLANES + 1; break;
        case 12: c.plane[0].ac_w = EM_PLANE_AC_MAX_W + 1; break;
        case 13: c.byd_max_soc = 30; break;           /* below 50 %: a typo, not a limit */
        }
        err[0] = '\0';
        CHECK(em_cfg_set(&c, err, sizeof(err)) != ESP_OK);
        CHECK(err[0] != '\0');                   /* says why */
        em_cfg_t now;
        em_cfg_get(&now);
        CHECK(memcmp(&now, &s_cfg, sizeof(now)) == 0);
        CHECK_F(now.plane[0].kwp, 4.5, 1e-5);    /* the good record stands */
    }
}

static void test_names_are_tidied(void)
{
    reset();
    em_cfg_t c = base();
    snprintf(c.plane[0].name, sizeof(c.plane[0].name), "a\"b\\c\nd");
    char err[100];
    CHECK_I(em_cfg_set(&c, err, sizeof(err)), ESP_OK);
    em_cfg_get(&c);
    CHECK(strcmp(c.plane[0].name, "a b c d") == 0);   /* nothing that breaks JSON */
}

static void test_the_token_only_changes_on_purpose(void)
{
    reset();
    char err[100];
    em_cfg_t c = base();
    em_cfg_set(&c, err, sizeof(err));
    CHECK(!em_cfg_has_token());
    CHECK_I(em_cfg_set_token("abc-DEF_123.x", err, sizeof(err)), ESP_OK);
    CHECK(em_cfg_has_token());

    /* A settings save does not touch it, even with garbage in the field. */
    c = base();
    snprintf(c.tibber_token, sizeof(c.tibber_token), "overwritten");
    em_cfg_set(&c, err, sizeof(err));
    em_cfg_get(&c);
    CHECK(strcmp(c.tibber_token, "abc-DEF_123.x") == 0);

    CHECK(em_cfg_set_token("with space", err, sizeof(err)) != ESP_OK);
    CHECK(em_cfg_set_token("quote\"", err, sizeof(err)) != ESP_OK);
    em_cfg_get(&c);
    CHECK(strcmp(c.tibber_token, "abc-DEF_123.x") == 0);

    CHECK_I(em_cfg_set_token("", err, sizeof(err)), ESP_OK);   /* delete */
    CHECK(!em_cfg_has_token());
}

static void test_defaults_for_an_old_record(void)
{
    reset();
    em_cfg_t c = base();
    c.charge_kw = 0.0f; c.min_spread_ct = 0.0f; c.soc_max_pct = 0; c.soc_min_pct = 0;
    char err[100];
    CHECK_I(em_cfg_set(&c, err, sizeof(err)), ESP_OK);
    em_cfg_get(&c);
    CHECK_F(c.charge_kw, EM_DEF_CHARGE_KW, 1e-6);
    CHECK_F(c.min_spread_ct, EM_DEF_MIN_SPREAD, 1e-6);
    CHECK_I(c.soc_max_pct, EM_DEF_SOC_MAX);
}

static void test_a_failed_write_keeps_the_old_settings(void)
{
    reset();
    char err[100];
    em_cfg_t c = base();
    em_cfg_set(&c, err, sizeof(err));
    c.deye_kwh = 12.0f;
    fake_nvs_fail = true;
    CHECK(em_cfg_set(&c, err, sizeof(err)) != ESP_OK);
    fake_nvs_fail = false;
    em_cfg_get(&c);
    CHECK_F(c.deye_kwh, 30.0, 1e-6);
}

static void test_the_byd_charge_cap(void)
{
    reset();
    char err[100];
    em_cfg_t c = base();
    c.byd_max_soc = 80;
    CHECK_I(em_cfg_set(&c, err, sizeof(err)), ESP_OK);
    em_cfg_t now;
    em_cfg_get(&now);
    CHECK_I(now.byd_max_soc, 80);
    c.byd_max_soc = 100;                          /* 100 % = no limit = 0 */
    CHECK_I(em_cfg_set(&c, err, sizeof(err)), ESP_OK);
    em_cfg_get(&now);
    CHECK_I(now.byd_max_soc, 0);
    c.byd_max_soc = 50;
    CHECK_I(em_cfg_set(&c, err, sizeof(err)), ESP_OK);
    em_cfg_get(&now);
    CHECK_I(now.byd_max_soc, 50);
}

static void test_feed_in_and_byd_efficiency(void)
{
    reset();
    em_cfg_t c = base();
    char err[100] = "";
    CHECK_I(em_cfg_set(&c, err, sizeof(err)), ESP_OK);
    em_cfg_t back;
    em_cfg_get(&back);
    CHECK_F(back.feedin_ct, 0.0, 1e-9);            /* not set: no accounting */
    CHECK_I(back.byd_eff_pct, EM_DEF_BYD_EFF);     /* 0 in an old record     */
    c.feedin_ct = 11.0f; c.byd_eff_pct = 92;
    CHECK_I(em_cfg_set(&c, err, sizeof(err)), ESP_OK);
    memset(&s_cfg, 0, sizeof(s_cfg));
    em_cfg_init();
    em_cfg_get(&back);
    CHECK_F(back.feedin_ct, 11.0, 1e-6);
    CHECK_I(back.byd_eff_pct, 92);
    c.feedin_ct = 120.0f;
    CHECK(em_cfg_set(&c, err, sizeof(err)) != ESP_OK);
    c.feedin_ct = NAN;
    CHECK(em_cfg_set(&c, err, sizeof(err)) != ESP_OK);
    c.feedin_ct = 8.2f; c.byd_eff_pct = 40;
    CHECK(em_cfg_set(&c, err, sizeof(err)) != ESP_OK);
    em_cfg_get(&back);
    CHECK_F(back.feedin_ct, 11.0, 1e-6);           /* refused: unchanged */
}


/* A record from build 402 (EM_CFG_SIZE_V2 bytes) gets the six-day fields'
 * defaults on load: a 3 ct margin, EPEX on, the BYD's grid charge off, no
 * cap -- and a 0 the operator chose later stays 0. */
static void test_the_six_day_fields(void)
{
    reset();
    em_cfg_t c = base();
    char err[100] = "";
    CHECK_I(em_cfg_set(&c, err, sizeof(err)), ESP_OK);
    em_cfg_t old;
    em_cfg_get(&old);
    memset((char *)&old + EM_CFG_SIZE_V2, 0, sizeof(old) - EM_CFG_SIZE_V2);
    nvs_store_set_em_cfg(&old, EM_CFG_SIZE_V2);          /* what 402 left behind */
    memset(&s_cfg, 0, sizeof(s_cfg));
    em_cfg_init();
    em_cfg_t back;
    em_cfg_get(&back);
    CHECK_I(back.nplanes, 2);                            /* the old part is read */
    CHECK_I(back.v2, 1);
    CHECK_I(back.fc_margin_ct, EM_DEF_FC_MARGIN);
    CHECK_I(back.epex_off, 0);
    CHECK_I(back.byd_grid, 0);
    CHECK_I(back.byd_grid_w, EM_DEF_BYD_GRID_W);
    CHECK_F(back.max_chg_ct, 0.0, 0);

    back.fc_margin_ct = 0; back.max_chg_ct = 38.0f; back.epex_off = 1;
    back.byd_grid = 7; back.byd_grid_w = 1500;
    CHECK_I(em_cfg_set(&back, err, sizeof(err)), ESP_OK);
    memset(&s_cfg, 0, sizeof(s_cfg));
    em_cfg_init();
    em_cfg_get(&c);
    CHECK_I(c.fc_margin_ct, 0);                          /* chosen, not "unset" */
    CHECK_F(c.max_chg_ct, 38.0, 1e-6);
    CHECK_I(c.epex_off, 1);
    CHECK_I(c.byd_grid, 1);
    CHECK_I(c.byd_grid_w, 1500);

    c.fc_margin_ct = 51;
    CHECK(em_cfg_set(&c, err, sizeof(err)) != ESP_OK);
    c.fc_margin_ct = 3; c.max_chg_ct = -1.0f;
    CHECK(em_cfg_set(&c, err, sizeof(err)) != ESP_OK);
    c.max_chg_ct = 0.0f; c.byd_grid_w = 50;
    CHECK(em_cfg_set(&c, err, sizeof(err)) != ESP_OK);
}

/* The price thresholds per battery: off in an older record, with the Deye's
 * charge power from the planner's; set, kept over a restart, refused out of
 * range. A negative threshold is fine ("below 0 ct"). */
static void test_the_price_thresholds(void)
{
    reset();
    em_cfg_t c = base();
    c.charge_kw = 18.0f;
    char err[100] = "";
    CHECK_I(em_cfg_set(&c, err, sizeof(err)), ESP_OK);
    em_cfg_t old;
    em_cfg_get(&old);
    memset((char *)&old + EM_CFG_SIZE_V3, 0, sizeof(old) - EM_CFG_SIZE_V3);
    nvs_store_set_em_cfg(&old, EM_CFG_SIZE_V3);          /* what 405 left behind */
    memset(&s_cfg, 0, sizeof(s_cfg));
    em_cfg_init();
    em_cfg_t back;
    em_cfg_get(&back);
    CHECK_I(back.v3, 1);
    CHECK_I(back.thr_on[EM_THR_DEYE], 0);
    CHECK_I(back.thr_on[EM_THR_BYD], 0);
    CHECK_I(back.thr_w[EM_THR_DEYE], 18000);
    CHECK_I(back.thr_w[EM_THR_BYD], EM_DEF_BYD_GRID_W);
    CHECK_I(back.thr_soc[EM_THR_DEYE], 100);
    CHECK_I(back.v2, 1);                                 /* the 405 fields stay */

    back.thr_on[EM_THR_DEYE] = 1; back.thr_ct[EM_THR_DEYE] = 30.0f;
    back.thr_w[EM_THR_DEYE] = 9000; back.thr_soc[EM_THR_DEYE] = 90;
    back.thr_on[EM_THR_BYD] = 1;  back.thr_ct[EM_THR_BYD] = -0.5f;
    CHECK_I(em_cfg_set(&back, err, sizeof(err)), ESP_OK);
    memset(&s_cfg, 0, sizeof(s_cfg));
    em_cfg_init();
    em_cfg_get(&c);
    CHECK_I(c.thr_on[EM_THR_DEYE], 1);
    CHECK_F(c.thr_ct[EM_THR_DEYE], 30.0, 1e-6);
    CHECK_I(c.thr_w[EM_THR_DEYE], 9000);
    CHECK_I(c.thr_soc[EM_THR_DEYE], 90);
    CHECK_F(c.thr_ct[EM_THR_BYD], -0.5, 1e-6);

    em_cfg_t bad = c;
    bad.thr_ct[EM_THR_BYD] = NAN;
    CHECK(em_cfg_set(&bad, err, sizeof(err)) != ESP_OK);
    bad = c; bad.thr_ct[EM_THR_DEYE] = -101.0f;
    CHECK(em_cfg_set(&bad, err, sizeof(err)) != ESP_OK);
    bad = c; bad.thr_soc[EM_THR_BYD] = 5;
    CHECK(em_cfg_set(&bad, err, sizeof(err)) != ESP_OK);
    bad = c; bad.thr_w[EM_THR_DEYE] = 100;               /* Deye: at least 250 W */
    CHECK(em_cfg_set(&bad, err, sizeof(err)) != ESP_OK);
    bad = c; bad.thr_w[EM_THR_BYD] = 12000;              /* BYD: at most 10 kW */
    CHECK(em_cfg_set(&bad, err, sizeof(err)) != ESP_OK);
    em_cfg_get(&back);
    CHECK_I(back.thr_w[EM_THR_DEYE], 9000);              /* refused: unchanged */
}

/* Price and cycles per battery: the wear per kWh is price / (capacity x
 * cycles); with both set it is the Deye's wear in the planner, else the
 * value by hand. A record from before has them 0 = not set. */
static void test_the_battery_prices(void)
{
    reset();
    em_cfg_t c = base();                                 /* Deye 30 kWh, BYD 7.7 kWh, wear 2 ct */
    char err[100] = "";
    CHECK_I(em_cfg_set(&c, err, sizeof(err)), ESP_OK);
    em_cfg_t old;
    em_cfg_get(&old);
    nvs_store_set_em_cfg(&old, EM_CFG_SIZE_V4);
    memset(&s_cfg, 0, sizeof(s_cfg));
    em_cfg_init();
    em_cfg_get(&c);
    CHECK_F(c.inv_eur[EM_THR_DEYE], 0.0, 0);
    CHECK_I(c.cycles[EM_THR_BYD], 0);
    CHECK(isnan(em_cfg_wear_ct(&c, EM_THR_DEYE)));
    CHECK_F(em_cfg_deye_wear_ct(&c), 2.0, 1e-6);         /* by hand */

    c.inv_eur[EM_THR_BYD] = 7000.0f; c.cycles[EM_THR_BYD] = 6000;
    c.inv_eur[EM_THR_DEYE] = 9000.0f; c.cycles[EM_THR_DEYE] = 6000;
    CHECK_I(em_cfg_set(&c, err, sizeof(err)), ESP_OK);
    memset(&s_cfg, 0, sizeof(s_cfg));
    em_cfg_init();
    em_cfg_get(&c);
    CHECK_F(em_cfg_wear_ct(&c, EM_THR_BYD), 700000.0 / (7.7 * 6000.0), 1e-3);   /* 15.15 ct */
    CHECK_F(em_cfg_wear_ct(&c, EM_THR_DEYE), 5.0, 1e-4);                        /* 900000 / 180000 */
    CHECK_F(em_cfg_deye_wear_ct(&c), 5.0, 1e-4);         /* replaces the 2 ct by hand */
    CHECK_F(c.cycle_cost_ct, 2.0, 1e-6);                 /* which is kept */

    c.deye_kwh = 0.0f;                                   /* no capacity: not computable */
    CHECK(isnan(em_cfg_wear_ct(&c, EM_THR_DEYE)));
    em_cfg_get(&c);
    c.cycles[EM_THR_DEYE] = 50001;
    CHECK(em_cfg_set(&c, err, sizeof(err)) != ESP_OK);
    em_cfg_get(&c);
    c.inv_eur[EM_THR_BYD] = -1.0f;
    CHECK(em_cfg_set(&c, err, sizeof(err)) != ESP_OK);
}

int main(void)
{
    RUN(test_a_good_record_is_stored_and_loaded);
    RUN(test_out_of_range_is_refused_and_changes_nothing);
    RUN(test_names_are_tidied);
    RUN(test_the_token_only_changes_on_purpose);
    RUN(test_the_byd_charge_cap);
    RUN(test_defaults_for_an_old_record);
    RUN(test_a_failed_write_keeps_the_old_settings);
    RUN(test_feed_in_and_byd_efficiency);
    RUN(test_the_six_day_fields);
    RUN(test_the_price_thresholds);
    RUN(test_the_battery_prices);
    return t_report("em_cfg");
}
