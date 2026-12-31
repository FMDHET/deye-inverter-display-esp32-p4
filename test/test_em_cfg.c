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

/* C4: settings and token are one save. A refused token leaves the other
 * fields as they were, a refused field leaves the token -- in RAM and in NVS. */
static void test_settings_and_token_are_one_save(void)
{
    reset();
    char err[100] = "";
    em_cfg_t c = base();
    CHECK_I(em_cfg_set(&c, err, sizeof(err)), ESP_OK);
    CHECK_I(em_cfg_set_token("old-token", err, sizeof(err)), ESP_OK);

    /* good fields, bad token: nothing is taken */
    em_cfg_t n = base();
    n.charge_kw = 4.5f; n.soc_max_pct = 80;
    err[0] = '\0';
    CHECK(em_cfg_set_all(&n, "bad token", err, sizeof(err)) != ESP_OK);
    CHECK(strstr(err, "Tibber-Token") != NULL);
    em_cfg_t g;
    em_cfg_get(&g);
    CHECK_F(g.charge_kw, 3.0, 1e-6);
    CHECK_I(g.soc_max_pct, 95);
    CHECK(strcmp(g.tibber_token, "old-token") == 0);
    memset(&s_cfg, 0, sizeof(s_cfg));
    em_cfg_init();                               /* the restart: NVS says the same */
    em_cfg_get(&g);
    CHECK_F(g.charge_kw, 3.0, 1e-6);
    CHECK(strcmp(g.tibber_token, "old-token") == 0);

    /* bad field, good token: the token is not taken either */
    n = base();
    n.soc_min_pct = 90; n.soc_max_pct = 20;
    CHECK(em_cfg_set_all(&n, "new-token", err, sizeof(err)) != ESP_OK);
    em_cfg_get(&g);
    CHECK(strcmp(g.tibber_token, "old-token") == 0);
    CHECK_I(g.soc_max_pct, 95);

    /* both good: both taken, with one write */
    n = base();
    n.charge_kw = 4.5f;
    CHECK_I(em_cfg_set_all(&n, "new-token", err, sizeof(err)), ESP_OK);
    memset(&s_cfg, 0, sizeof(s_cfg));
    em_cfg_init();
    em_cfg_get(&g);
    CHECK_F(g.charge_kw, 4.5, 1e-6);
    CHECK(strcmp(g.tibber_token, "new-token") == 0);

    /* NULL keeps the token whatever stands in the candidate; "" deletes */
    n = base();
    snprintf(n.tibber_token, sizeof(n.tibber_token), "garbage in the field");
    CHECK_I(em_cfg_set_all(&n, NULL, err, sizeof(err)), ESP_OK);
    em_cfg_get(&g);
    CHECK(strcmp(g.tibber_token, "new-token") == 0);
    CHECK_F(g.charge_kw, 3.0, 1e-6);
    CHECK_I(em_cfg_set_all(&n, "", err, sizeof(err)), ESP_OK);
    CHECK(!em_cfg_has_token());

    /* the write fails: nothing changes in RAM */
    CHECK_I(em_cfg_set_token("kept", err, sizeof(err)), ESP_OK);
    fake_nvs_fail = true;
    n = base(); n.charge_kw = 6.0f;
    CHECK(em_cfg_set_all(&n, "lost", err, sizeof(err)) != ESP_OK);
    fake_nvs_fail = false;
    em_cfg_get(&g);
    CHECK_F(g.charge_kw, 3.0, 1e-6);
    CHECK(strcmp(g.tibber_token, "kept") == 0);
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

/* The one-time reserve: "tomorrow at 07:00 at least 60 % in the BYD". A
 * record from before has none; what is stored is checked without a clock,
 * what is entered against one; after its deadline it is deleted. */
static void test_the_one_time_reserve(void)
{
    const int64_t now = 1798000000LL;
    reset();
    em_cfg_t c = base();
    c.byd_ctrl = 1;
    char err[100] = "";
    CHECK_I(em_cfg_set(&c, err, sizeof(err)), ESP_OK);
    em_cfg_t old;
    em_cfg_get(&old);
    CHECK_I(EM_CFG_SIZE_V6, EM_CFG_SIZE_V5 + 8);
    nvs_store_set_em_cfg(&old, EM_CFG_SIZE_V5);          /* what the build before left behind */
    memset(&s_cfg, 0, sizeof(s_cfg));
    em_cfg_init();
    em_cfg_get(&c);
    CHECK_I(c.nplanes, 2);                               /* the old record loads ... */
    CHECK_I(c.byd_ctrl, 1);
    CHECK_I(c.rsv_on, 0);                                /* ... without a reserve */
    CHECK_I(c.rsv_until, 0);
    CHECK(!em_cfg_rsv_expired(&c, now));
    CHECK_I(em_cfg_rsv_check(&c, now, err, sizeof(err)), ESP_OK);   /* off: nothing to refuse */

    c.rsv_on = 1; c.rsv_soc = 60; c.rsv_until = (uint32_t)(now + 18 * 3600);
    CHECK_I(em_cfg_rsv_check(&c, now, err, sizeof(err)), ESP_OK);
    CHECK_I(em_cfg_set(&c, err, sizeof(err)), ESP_OK);
    memset(&s_cfg, 0, sizeof(s_cfg));
    em_cfg_init();                                       /* the restart */
    em_cfg_get(&c);
    CHECK_I(c.rsv_on, 1);
    CHECK_I(c.rsv_soc, 60);
    CHECK_I(c.rsv_until, now + 18 * 3600);
    CHECK(!em_cfg_rsv_expired(&c, now));
    CHECK(!em_cfg_rsv_expired(&c, now + 18 * 3600 - 1));
    CHECK(em_cfg_rsv_expired(&c, now + 18 * 3600));      /* from the deadline on */
    CHECK(!em_cfg_rsv_expired(&c, 0));                   /* never by a clock that is not set */
    CHECK(!em_cfg_rsv_expired(&c, 86400));

    /* Stored without a clock: only the target and "a deadline at all". */
    for (int i = 0; i < 4; i++) {
        em_cfg_t b;
        em_cfg_get(&b);
        switch (i) {
        case 0: b.rsv_soc = 9; break;
        case 1: b.rsv_soc = 101; break;
        case 2: b.rsv_until = 0; break;
        case 3: b.rsv_on = 0; b.rsv_soc = 150; break;    /* nonsense stays out even when off */
        }
        err[0] = '\0';
        CHECK(em_cfg_set(&b, err, sizeof(err)) != ESP_OK);
        CHECK(err[0] != '\0');
    }
    em_cfg_get(&c);
    CHECK_I(c.rsv_soc, 60);                              /* nothing changed */

    /* Entered against the clock. */
    for (int i = 0; i < 7; i++) {
        em_cfg_t b;
        em_cfg_get(&b);
        int64_t t = now;
        switch (i) {
        case 0: b.rsv_until = (uint32_t)now; break;                          /* now is past */
        case 1: b.rsv_until = (uint32_t)(now + EM_RSV_MAX_AHEAD_S + 1); break;  /* beyond any horizon */
        case 2: b.byd_kwh = 0.0f; break;
        case 3: b.byd_ctrl = 0; break;
        case 4: b.byd_max_soc = 55; break;                                   /* target above the limit */
        case 5: t = 1000; break;                                             /* clock not set */
        case 6: b.rsv_soc = 5; break;
        }
        err[0] = '\0';
        CHECK(em_cfg_rsv_check(&b, t, err, sizeof(err)) != ESP_OK);
        CHECK(err[0] != '\0');
    }
    em_cfg_get(&c);
    c.rsv_until = (uint32_t)(now + EM_RSV_MAX_AHEAD_S);  /* six days: the limit itself is fine */
    c.byd_max_soc = 60;
    CHECK_I(em_cfg_rsv_check(&c, now, err, sizeof(err)), ESP_OK);

    /* Lowering the BYD's upper limit later is not blocked by the reserve. */
    em_cfg_get(&c);
    c.byd_max_soc = 55;
    CHECK_I(em_cfg_set(&c, err, sizeof(err)), ESP_OK);

    /* Deleted: gone after a restart too; the target stays as a suggestion. */
    CHECK_I(em_cfg_rsv_clear(), ESP_OK);
    memset(&s_cfg, 0, sizeof(s_cfg));
    em_cfg_init();
    em_cfg_get(&c);
    CHECK_I(c.rsv_on, 0);
    CHECK_I(c.rsv_until, 0);
    CHECK_I(c.rsv_soc, 60);
    CHECK_I(c.byd_max_soc, 55);                          /* the rest is untouched */
    CHECK_I(c.nplanes, 2);
    CHECK_I(em_cfg_rsv_clear(), ESP_OK);                 /* none: fine, nothing written */

    /* Switched off by the form: the deadline goes with it. */
    c.rsv_on = 1; c.rsv_until = (uint32_t)(now + 3600);
    CHECK_I(em_cfg_set(&c, err, sizeof(err)), ESP_OK);
    c.rsv_on = 0;
    CHECK_I(em_cfg_set(&c, err, sizeof(err)), ESP_OK);
    em_cfg_get(&c);
    CHECK_I(c.rsv_until, 0);

    /* A failed write keeps the reserve. */
    c.rsv_on = 1; c.rsv_until = (uint32_t)(now + 3600);
    CHECK_I(em_cfg_set(&c, err, sizeof(err)), ESP_OK);
    fake_nvs_fail = true;
    CHECK(em_cfg_rsv_clear() != ESP_OK);
    fake_nvs_fail = false;
    em_cfg_get(&c);
    CHECK_I(c.rsv_on, 1);
}

/* ---- the planes remember their device ---- */
#include "modbus_tcp.h"

static uint32_t K_NETZ, K_OST, K_WEST, K_SUED, K_SM;
static void keys(void)
{
    K_NETZ = mb_dev_id("192.168.1.50", 502, 1);
    K_OST  = mb_dev_id("192.168.1.30", 502, 1);
    K_WEST = mb_dev_id("192.168.1.30", 502, 2);     /* same address, other unit */
    K_SUED = mb_dev_id("192.168.1.33", 0, 1);       /* 0 = the default port     */
    K_SM   = mb_dev_id("192.168.1.33", 502, 240);
}
#define DEVS(ed, old, ...) em_cfg_devs_changed((const uint32_t[]){ __VA_ARGS__ }, \
                              (int)(sizeof((uint32_t[]){ __VA_ARGS__ }) / 4), ed, old)

static em_cfg_t got(void) { em_cfg_t g; em_cfg_get(&g); return g; }
static void reboot(void)
{
    memset(&s_cfg, 0, sizeof(s_cfg));
    memset(s_dev, 0, sizeof(s_dev));
    s_ndev = -1;
    em_cfg_init();
}
/* Netz, Ost, West, Süd with a plane each on Ost, West, Süd and the Deye. */
static void house(void)
{
    reset();
    s_ndev = -1;
    keys();
    CHECK_I(DEVS(-1, NULL, K_NETZ, K_OST, K_WEST, K_SUED), 0);
    em_cfg_t c = base();
    c.nplanes = 4;
    c.plane[2] = c.plane[3] = c.plane[1];
    c.plane[0].meter = 1; c.plane[1].meter = 2; c.plane[2].meter = 3; c.plane[3].meter = EM_METER_DEYE;
    char err[100] = "";
    CHECK_I(em_cfg_set(&c, err, sizeof(err)), ESP_OK);
}
#define PLANES(a, b, c_, d) do { em_cfg_t gx = got(); \
    CHECK_I(gx.plane[0].meter, a); CHECK_I(gx.plane[1].meter, b); \
    CHECK_I(gx.plane[2].meter, c_); CHECK_I(gx.plane[3].meter, d); } while (0)
#define TAGS(a, b, c_, d) do { em_cfg_t gx = got(); \
    CHECK_I(gx.mtag[0], a); CHECK_I(gx.mtag[1], b); \
    CHECK_I(gx.mtag[2], c_); CHECK_I(gx.mtag[3], d); } while (0)

static void test_ids_tell_devices_apart(void)
{
    keys();
    CHECK(K_OST != K_WEST);
    CHECK(K_SUED != K_SM);
    CHECK(K_SUED == mb_dev_id("192.168.1.33", 502, 1));
    CHECK(K_SUED != mb_dev_id("192.168.1.33", 503, 1));
    CHECK(mb_dev_id("", 0, 0) != 0);
}

static void test_planes_follow_their_device(void)
{
    house();
    CHECK(got().mkey[0] == K_OST && got().mkey[2] == K_SUED && got().mkey[3] == 0);
    TAGS(1, 2, 3, EM_METER_DEYE);

    /* What went wrong in December: a meter inserted in front, another order. */
    CHECK_I(DEVS(-1, NULL, K_NETZ, K_SM, K_OST, K_WEST, K_SUED), 0);
    PLANES(2, 3, 4, EM_METER_DEYE);
    TAGS(1, 2, 3, EM_METER_DEYE);                   /* factor and curve go on */
    CHECK_I(DEVS(-1, NULL, K_SUED, K_WEST, K_OST), 0);
    PLANES(2, 1, 0, EM_METER_DEYE);
    reboot();                                       /* stored, not only in RAM */
    PLANES(2, 1, 0, EM_METER_DEYE);
    TAGS(1, 2, 3, EM_METER_DEYE);
    /* a restored backup brought another list: found again at start */
    CHECK_I(DEVS(-1, NULL, K_NETZ, K_OST, K_WEST, K_SUED), 0);
    PLANES(1, 2, 3, EM_METER_DEYE);
}

static void test_edited_deleted_and_back(void)
{
    house();
    /* West gets a new address: the plane goes with it, nobody else does. */
    uint32_t neu = mb_dev_id("192.168.1.99", 502, 2);
    CHECK_I(DEVS(2, NULL, K_NETZ, K_OST, neu, K_SUED), 0);
    PLANES(1, 2, 3, EM_METER_DEYE);
    CHECK(got().mkey[1] == neu);
    TAGS(1, 2, 3, EM_METER_DEYE);

    /* Ost deleted: no measurement, and not West's by accident. */
    CHECK_I(DEVS(-1, NULL, K_NETZ, neu, K_SUED), 1);
    PLANES(EM_METER_NONE, 1, 2, EM_METER_DEYE);
    CHECK_I(DEVS(-1, NULL, K_NETZ, neu, K_SUED), 0);       /* counted once */
    /* another setting saved in between does not forget it */
    em_cfg_t c = got();
    c.byd_reserve_pct = 20;
    char err[100] = "";
    CHECK_I(em_cfg_set(&c, err, sizeof(err)), ESP_OK);
    CHECK(got().mkey[0] == K_OST);
    CHECK_I(DEVS(-1, NULL, K_NETZ, neu, K_SUED, K_OST), 0);
    PLANES(3, 1, 2, EM_METER_DEYE);
    TAGS(1, 2, 3, EM_METER_DEYE);
}

static void test_another_device_gets_another_tag(void)
{
    house();
    CHECK_I(DEVS(-1, NULL, K_SM, K_NETZ, K_OST, K_WEST, K_SUED), 0);   /* Ost at 2, tag 1 */
    em_cfg_t c = got();
    c.plane[0].meter = 1;                           /* Netz: at the place Ost's tag came from */
    char err[100] = "";
    CHECK_I(em_cfg_set(&c, err, sizeof(err)), ESP_OK);
    CHECK(got().mkey[0] == K_NETZ);
    CHECK_I(got().mtag[0], 17);
    CHECK_I(got().mtag[1], 2);                      /* the others keep theirs */
    c = got();
    c.plane[0].meter = EM_METER_NONE;               /* chosen: nothing remembered */
    CHECK_I(em_cfg_set(&c, err, sizeof(err)), ESP_OK);
    CHECK_I(got().mkey[0], 0);
    CHECK_I(got().mtag[0], EM_METER_NONE);
    int8_t t = 1;
    for (int i = 0; i < 20; i++) {
        int8_t u = new_tag(1, t);
        CHECK(u != t && u >= 0 && u < EM_METER_DEYE);
        t = u;
    }
}

static void test_device_list_write_failures(void)
{
    house();
    em_meters_t old;
    CHECK_I(DEVS(-1, &old, K_OST, K_WEST, K_SUED), 0);
    PLANES(0, 1, 2, EM_METER_DEYE);
    CHECK_I(em_cfg_devs_restore(&old), ESP_OK);     /* the list was not saved */
    PLANES(1, 2, 3, EM_METER_DEYE);
    CHECK_I(em_cfg_dev_find(K_OST), 1);
    fake_nvs_fail = true;
    CHECK_I(DEVS(-1, NULL, K_OST, K_WEST, K_SUED), -1);
    fake_nvs_fail = false;
    PLANES(1, 2, 3, EM_METER_DEYE);
    CHECK_I(em_cfg_dev_find(K_OST), 1);
    CHECK_I(em_cfg_dev_find(0), -1);
}

/* Build 455 left indices only: named at the first start, tag = index, so the
 * stored factors (whose signature holds the index) stay valid. */
static void test_a_record_from_before_is_named(void)
{
    house();
    em_cfg_t old = got();
    memset((char *)&old + EM_CFG_SIZE_V6, 0, sizeof(old) - EM_CFG_SIZE_V6);
    nvs_store_set_em_cfg(&old, EM_CFG_SIZE_V6);
    reboot();
    CHECK_I(got().mkey[0], 0);
    TAGS(1, 2, 3, EM_METER_DEYE);
    CHECK_I(DEVS(-1, NULL, K_NETZ, K_OST, K_WEST, K_SUED), 0);
    CHECK(got().mkey[0] == K_OST && got().mkey[1] == K_WEST && got().mkey[2] == K_SUED);
    PLANES(1, 2, 3, EM_METER_DEYE);
    TAGS(1, 2, 3, EM_METER_DEYE);
}

/* The ENTSO-E key: part of the one save, kept unless it is sent, and a
 * record from before the field (builds 457-459) loads with none. */
static void test_the_entsoe_key(void)
{
    reset();
    char err[100] = "";
    em_cfg_t c = base(), g;
    CHECK_I(em_cfg_set_all2(&c, "tib", "3f2a8c1e-0000-4b1d-9c7e-5a6b7c8d9e0f", err, sizeof(err)), ESP_OK);
    CHECK(em_cfg_has_entsoe() && em_cfg_has_token());
    em_cfg_init();                                       /* from NVS */
    em_cfg_get(&g);
    CHECK(strcmp(g.entsoe_token, "3f2a8c1e-0000-4b1d-9c7e-5a6b7c8d9e0f") == 0);

    /* kept by every save that does not name it */
    snprintf(c.entsoe_token, sizeof(c.entsoe_token), "garbage");
    CHECK_I(em_cfg_set(&c, err, sizeof(err)), ESP_OK);
    CHECK_I(em_cfg_set_all(&c, "tib2", err, sizeof(err)), ESP_OK);
    CHECK_I(em_cfg_set_token("tib3", err, sizeof(err)), ESP_OK);
    em_cfg_get(&g);
    CHECK(strcmp(g.entsoe_token, "3f2a8c1e-0000-4b1d-9c7e-5a6b7c8d9e0f") == 0);

    /* refused: nothing changes, the Tibber token neither */
    CHECK(em_cfg_set_all2(&c, "tib4", "with space", err, sizeof(err)) != ESP_OK);
    CHECK(strstr(err, "ENTSO-E") != NULL);
    CHECK(em_cfg_set_all2(&c, NULL, "0123456789012345678901234567890123456789", err, sizeof(err)) != ESP_OK);
    em_cfg_get(&g);
    CHECK(strcmp(g.tibber_token, "tib3") == 0);
    CHECK(strcmp(g.entsoe_token, "3f2a8c1e-0000-4b1d-9c7e-5a6b7c8d9e0f") == 0);

    /* a record of the build before: no key, everything else as it was */
    em_cfg_t old = g;
    CHECK_I(sizeof(em_cfg_t), EM_CFG_SIZE_V7 + EM_ENTSOE_MAX);
    nvs_store_set_em_cfg(&old, EM_CFG_SIZE_V7);
    memset(&g, 0, sizeof(g));
    em_cfg_init();
    em_cfg_get(&g);
    CHECK(strcmp(g.tibber_token, "tib3") == 0);
    CHECK(g.entsoe_token[0] == '\0' && !em_cfg_has_entsoe());

    /* deleted on purpose */
    CHECK_I(em_cfg_set_all2(&c, NULL, "3f2a8c1e", err, sizeof(err)), ESP_OK);
    CHECK_I(em_cfg_set_all2(&c, NULL, "", err, sizeof(err)), ESP_OK);
    CHECK(!em_cfg_has_entsoe() && em_cfg_has_token());
}

int main(void)
{
    RUN(test_a_good_record_is_stored_and_loaded);
    RUN(test_out_of_range_is_refused_and_changes_nothing);
    RUN(test_names_are_tidied);
    RUN(test_the_token_only_changes_on_purpose);
    RUN(test_settings_and_token_are_one_save);
    RUN(test_the_byd_charge_cap);
    RUN(test_defaults_for_an_old_record);
    RUN(test_a_failed_write_keeps_the_old_settings);
    RUN(test_feed_in_and_byd_efficiency);
    RUN(test_the_six_day_fields);
    RUN(test_the_price_thresholds);
    RUN(test_the_battery_prices);
    RUN(test_the_one_time_reserve);
    RUN(test_ids_tell_devices_apart);
    RUN(test_planes_follow_their_device);
    RUN(test_edited_deleted_and_back);
    RUN(test_another_device_gets_another_tag);
    RUN(test_device_list_write_failures);
    RUN(test_a_record_from_before_is_named);
    RUN(test_the_entsoe_key);
    return t_report("em_cfg");
}
