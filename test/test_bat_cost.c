#include <stdarg.h>
#include "harness.h"

/* What the energy in the batteries cost. Efficiencies are the Deye's measured
 * long-term values of 2026-11-20 (charge 406.7/437.0, discharge 441.3/492.3);
 * 11 ct feed-in as the operator's example. */
#include "bat_cost_calc.h"
#include "bat_cost.h"

/* The glue around the arithmetic (bat_cost.c) with its world faked in this
 * file: the stored record, both batteries' live values, the grid meter and
 * the uptime. The suite links against the harness alone. */
#include <stdint.h>
#include "esp_err.h"
#include "esp_timer.h"
#include "modbus_rtu.h"
#include "modbus_tcp.h"
#include "nvs_store.h"

int64_t fake_now_us;

static uint8_t   f_blob[256];
static size_t    f_blob_len;                   /* 0 = nothing stored */
static int       f_saves;
esp_err_t nvs_store_get_bat_cost(void *buf, size_t len)
{
    if (!f_blob_len) return ESP_ERR_NOT_FOUND;
    memcpy(buf, f_blob, len < f_blob_len ? len : f_blob_len);
    return ESP_OK;
}
esp_err_t nvs_store_set_bat_cost(const void *buf, size_t len)
{
    if (len > sizeof(f_blob)) return ESP_FAIL;
    memcpy(f_blob, buf, len);
    f_blob_len = len;
    f_saves++;
    return ESP_OK;
}

static mb_deye_live_t      f_live;
static modbus_tcp_status_t f_ts;
static float               f_grid_w;
static bool                f_grid_ok;
void modbus_rtu_get_deye_live(mb_deye_live_t *out) { *out = f_live; }
void modbus_tcp_get_status(modbus_tcp_status_t *out) { *out = f_ts; }
bool modbus_tcp_grid_w_fresh(float *w, uint32_t max_age_ms) { (void)max_age_ms; if (w) *w = f_grid_w; return f_grid_ok; }

#include "../main/bat_cost.c"

static char f_ctl[256];
void ctl_log(const char *src, const char *fmt, ...)
{
    (void)src;
    va_list ap; va_start(ap, fmt); vsnprintf(f_ctl, sizeof(f_ctl), fmt, ap); va_end(ap);
}


#define EC 0.9306f
#define ED 0.8964f
#define FEED 11.0

static bc_bat_t bat(float content, float dc_w) { bc_bat_t b = { content, dc_w, EC, ED }; return b; }
static const bc_bat_t NONE = { NAN, NAN, EC, ED };

static void test_start_value_is_feed_in_with_losses(void)
{
    bc_pack_t p;
    bc_pack_init(&p, FEED, EC);
    CHECK_F(bc_out_ct(&p, ED), 11.0 / EC / ED, 1e-5);
    CHECK_F(bc_out_ct(&p, ED), 13.19, 0.01);         /* the number on the display */
    CHECK_F(p.grid, 0.0, 1e-12);
}

static void test_pv_charge_keeps_pv_price(void)
{
    bc_pack_t p, q;
    bc_pack_init(&p, FEED, EC);
    bc_pack_init(&q, FEED, EC);
    bc_bat_t a = bat(20.0f, -5000.0f);
    bc_bat_t b = NONE;
    bc_stats_t s = {0};
    bc_step(&p, &q, &a, &b, -2000.0, 30.0, FEED, 1.0, &s, NULL);   /* exporting: all PV */
    CHECK_F(p.ct, FEED / EC, 1e-5);
    CHECK_F(p.grid, 0.0, 1e-12);
    CHECK_F(s.pv_kwh, 5.0 / EC, 1e-5);
    CHECK_F(s.grid_kwh, 0.0, 1e-12);
    CHECK_F(s.cost_ct, 5.0 / EC * FEED, 1e-4);
}

static void test_grid_into_empty_battery(void)
{
    bc_pack_t p, q;
    bc_pack_init(&p, FEED, EC);
    bc_pack_init(&q, FEED, EC);
    bc_bat_t a = bat(0.0f, -3000.0f), b = NONE;
    bc_step(&p, &q, &a, &b, 8000.0, 30.0, FEED, 1.0, NULL, NULL);
    CHECK_F(bc_out_ct(&p, ED), 30.0 / EC / ED, 1e-9);
    CHECK_F(p.grid, 1.0, 1e-9);
}

static void test_half_grid_half_pv_content(void)
{
    /* 10 kWh of solar in the cells, then 10 kWh more (cell side) from the grid
     * at 30 ct: the pot holds half of each. */
    bc_pack_t p, q;
    bc_pack_init(&p, FEED, EC);
    bc_pack_init(&q, FEED, EC);
    bc_bat_t a = bat(10.0f, -10000.0f), b = NONE;
    bc_step(&p, &q, &a, &b, 12000.0, 30.0, FEED, 1.0, NULL, NULL);
    CHECK_F(p.ct, (11.0 + 30.0) / 2 / EC, 1e-6);
    CHECK_F(p.grid, 0.5, 1e-6);
}

static void test_discharge_keeps_price(void)
{
    bc_pack_t p = { 20.0, 0.4 }, q;
    bc_pack_init(&q, FEED, EC);
    bc_bat_t a = bat(30.0f, 4000.0f), b = NONE;
    bc_step(&p, &q, &a, &b, 1000.0, 45.0, FEED, 1.0, NULL, NULL);
    CHECK_F(p.ct, 20.0, 1e-12);
    CHECK_F(p.grid, 0.4, 1e-12);
}

static void test_house_is_fed_first(void)
{
    /* 3 kW charge (AC), 1 kW import: PV covers the house and 2 kW of the
     * charge, the grid the rest. 5 kW import: all of the charge is grid. */
    bc_src_t a, b;
    bc_split(3000, 0, 0, 0, 1000, &a, &b);
    CHECK_F(a.grid_w, 1000, 1e-9);
    CHECK_F(a.pv_w, 2000, 1e-9);
    bc_split(3000, 0, 0, 0, 5000, &a, &b);
    CHECK_F(a.grid_w, 3000, 1e-9);
    CHECK_F(a.pv_w, 0, 1e-9);
    bc_split(3000, 0, 0, 0, 0, &a, &b);
    CHECK_F(a.pv_w, 3000, 1e-9);
}

static void test_two_batteries_share_import(void)
{
    bc_src_t a, b;
    bc_split(3000, 1000, 0, 0, 2000, &a, &b);
    CHECK_F(a.grid_w, 1500, 1e-9);
    CHECK_F(b.grid_w, 500, 1e-9);
    CHECK_F(a.pv_w, 1500, 1e-9);
    CHECK_F(b.pv_w, 500, 1e-9);
}

static void test_byd_feeds_deye(void)
{
    /* The BYD (b) discharges 2 kW AC while the Deye (a) charges 3 kW AC with
     * 0.5 kW import: 0.5 grid, 2 BYD, 0.5 PV. The BYD's energy arrives at its
     * own output price and brings its grid share along. */
    bc_src_t sa, sb;
    bc_split(3000, 0, 0, 2000, 500, &sa, &sb);
    CHECK_F(sa.grid_w, 500, 1e-9);
    CHECK_F(sa.other_w, 2000, 1e-9);
    CHECK_F(sa.pv_w, 500, 1e-9);

    bc_pack_t deye = { 0.0, 0.0 }, byd = { 20.0, 0.5 };
    bc_bat_t a = bat(0.0f, -3000.0f * EC);           /* 3 kW on the AC side */
    bc_bat_t b = { 5.0f, 2000.0f / 0.95f, 0.95f, 0.95f };   /* delivers 2 kW AC */
    bc_step(&deye, &byd, &a, &b, 500.0, 30.0, FEED, 1.0, NULL, NULL);
    double byd_out = 20.0 / 0.95;
    double cost = 0.5 * 30.0 + 2.0 * byd_out + 0.5 * FEED;
    CHECK_F(deye.ct, cost / (3.0 * EC), 1e-6);
    CHECK_F(deye.grid, (0.5 + 2.0 * 0.5) / 3.0, 1e-6);
    CHECK_F(byd.ct, 20.0, 1e-12);                    /* discharging: unchanged */
}

static void test_idle_and_unknown_change_nothing(void)
{
    bc_pack_t p = { 12.0, 0.1 }, q = { 14.0, 0.2 };
    bc_bat_t a = bat(10.0f, -30.0f), b = bat(3.0f, -45.0f);    /* standby draw */
    bc_step(&p, &q, &a, &b, 3000.0, 40.0, FEED, 10.0, NULL, NULL);
    CHECK_F(p.ct, 12.0, 1e-12);
    CHECK_F(q.ct, 14.0, 1e-12);

    bc_bat_t u = { NAN, -3000.0f, EC, ED };                    /* SoC unknown */
    bc_step(&p, &q, &u, &b, 3000.0, 40.0, FEED, 1.0, NULL, NULL);
    CHECK_F(p.ct, 12.0, 1e-12);
    CHECK_F(p.grid, 0.1, 1e-12);
}

static void test_short_steps_add_up(void)
{
    /* 360 steps of 10 s at 3.6 kW == one step of an hour */
    bc_pack_t p1 = { 15.0, 0.2 }, p2 = { 15.0, 0.2 }, q;
    bc_pack_init(&q, FEED, EC);
    bc_bat_t b = NONE;
    bc_bat_t one = bat(20.0f, -3600.0f);
    bc_step(&p1, &q, &one, &b, 1800.0, 30.0, FEED, 1.0, NULL, NULL);
    for (int i = 0; i < 360; i++) {
        bc_bat_t s = bat(20.0f + 3.6f * i / 360.0f, -3600.0f)   /* the cells fill */;
        bc_step(&p2, &q, &s, &b, 1800.0, 30.0, FEED, 10.0 / 3600.0, NULL, NULL);
    }
    CHECK_F(p2.ct, p1.ct, 0.01);
    CHECK_F(p2.grid, p1.grid, 0.001);
}

/* B5: 5 %, a fresh 0 %, an outage -- three states. The empty battery is a
 * value and is priced like any content; only NAN (or a source that is not
 * connected) is "unknown". bat_cost.c used to ask for "> 0 %". */
static void test_soc_zero_is_a_value(void)
{
    CHECK_F(bat_soc_or_nan(true, 5.0f), 5.0, 1e-6);
    CHECK_F(bat_soc_or_nan(true, 0.0f), 0.0, 1e-6);
    CHECK(isnan(bat_soc_or_nan(true, NAN)));
    CHECK(isnan(bat_soc_or_nan(false, 5.0f)));
    CHECK(isnan(bat_soc_or_nan(false, 0.0f)));

    /* what bat_cost.c builds from it: content 0 kWh at 0 %, unknown at NAN */
    float cap = 10.0f, soc0 = bat_soc_or_nan(true, 0.0f), socx = bat_soc_or_nan(true, NAN);
    bc_pack_t p, q;
    bc_pack_init(&p, FEED, EC);
    bc_pack_init(&q, FEED, EC);
    /* the empty BYD charges from the grid at 30 ct: it takes the grid price */
    bc_bat_t deye = NONE;
    bc_bat_t byd  = isfinite(soc0) ? bat(soc0 / 100.0f * cap, -2000.0f) : NONE;
    bc_step(&p, &q, &deye, &byd, 3000.0, 30.0, FEED, 1.0, NULL, NULL);
    CHECK_F(q.grid, 1.0, 1e-9);
    CHECK_F(bc_out_ct(&q, ED), 30.0 / EC / ED, 1e-6);
    /* unknown: the step leaves its price alone */
    bc_pack_init(&q, FEED, EC);
    byd = isfinite(socx) ? bat(socx / 100.0f * cap, -2000.0f) : NONE;
    bc_step(&p, &q, &deye, &byd, 3000.0, 30.0, FEED, 1.0, NULL, NULL);
    CHECK_F(q.grid, 0.0, 1e-12);
    CHECK_F(q.ct, FEED / EC, 1e-5);
}

/* F04: the same rule for a number that is no percentage. 0 and 100 are
 * values; 101 and the 65535 of a register that reads "not implemented" are
 * unknown -- never clamped to a full battery. */
static void test_soc_outside_0_to_100_is_unknown(void)
{
    CHECK_F(bat_soc_or_nan(true, 0.0f), 0.0, 0);
    CHECK_F(bat_soc_or_nan(true, 100.0f), 100.0, 0);
    CHECK(isnan(bat_soc_or_nan(true, 101.0f)));
    CHECK(isnan(bat_soc_or_nan(true, 65535.0f)));
    CHECK(isnan(bat_soc_or_nan(true, 100.001f)));
    CHECK(isnan(bat_soc_or_nan(true, -0.5f)));
    CHECK(isnan(bat_soc_or_nan(true, INFINITY)));
    CHECK(isnan(bat_soc_or_nan(false, 100.0f)));
    CHECK(em_soc_known(0.0f) && em_soc_known(100.0f));
    CHECK(!em_soc_known(101.0f) && !em_soc_known(65535.0f) && !em_soc_known(NAN));
}

/* ------------------- the glue: bat_cost.c with its world ------------------ */

#define NOW_UNIX 1798156800LL
static em_cfg_t          f_c;
static bat_cost_status_t vw;

/* A restart of the display: everything in RAM is gone, the stored record is
 * read again. */
static void reboot(void)
{
    memset(&s_rec, 0, sizeof(s_rec));
    memset(&s_saved, 0, sizeof(s_saved));
    memset(&s_view, 0, sizeof(s_view));
    s_reset_req = false;
    s_last_us = 0;
    s_saved_ms = 0;
    bat_cost_init();
}

/* 8 ct feed-in, two 10 kWh batteries; the BYD's round trip is 81 % (0.9 each
 * way), the Deye's default 0.95 each way. Nothing stored yet. */
static void world(void)
{
    fake_now_us = 5000000;
    f_blob_len = 0; f_saves = 0;
    memset(&f_c, 0, sizeof(f_c));
    f_c.feedin_ct = 8.0f; f_c.deye_kwh = 10.0f; f_c.byd_kwh = 10.0f; f_c.byd_eff_pct = 81;
    memset(&f_live, 0, sizeof(f_live));
    f_live.valid = f_live.online = true; f_live.blocks = MB_DEYE_BLK_ALL;
    f_live.bat_soc = 50.0f; f_live.bat_p = 0.0f; f_live.bat_soc_ok = true;
    memset(&f_ts, 0, sizeof(f_ts));
    f_ts.dev_count = f_ts.connected = 1;
    f_ts.byd_soc = 0.0f; f_ts.byd_w = 0.0f;
    f_grid_w = 0.0f; f_grid_ok = true;
    reboot();
}

static void step(float price_ct)
{
    fake_now_us += 10 * 1000000LL;
    bat_cost_tick(NOW_UNIX, &f_c, price_ct);
    bat_cost_get(&vw);
}

/* The Prüffall's day: the Deye charges an hour from the grid at 30 ct, then
 * the EMPTY BYD an hour at -5 ct. Leaves a positive Deye price and a negative
 * BYD price, each with counters. */
static void positive_deye_negative_byd(void)
{
    world();
    step(30.0f);                              /* both seen: pots at the feed-in tariff */
    f_live.bat_p = -3000.0f; f_grid_w = 4000.0f;
    for (int i = 0; i < 360; i++) step(30.0f);
    f_live.bat_p = 0.0f;
    f_ts.byd_w = -2000.0f; f_grid_w = 2500.0f;
    for (int i = 0; i < 360; i++) step(-5.0f);
    f_ts.byd_w = 0.0f; f_grid_w = 300.0f;
    step(-5.0f);
}

/* F10, the Prüffall: a negative BYD price next to a positive Deye price,
 * the display restarts, and prices, grid shares and counters are the same. */
static void test_negative_byd_price_survives_a_restart(void)
{
    positive_deye_negative_byd();
    bat_cost_status_t a = vw;
    CHECK(a.active && a.deye.valid && a.byd.valid);
    /* an empty battery, grid only, -5 ct at 90 %: -5.56 ct per stored kWh */
    CHECK_F(s_rec.byd.ct, -5.0 / 0.9, 1e-3);
    CHECK(a.byd.out_ct < -6.0f);
    CHECK_F(a.byd.grid_pct, 100.0, 1e-3);
    CHECK(a.deye.out_ct > 8.0f / 0.95f / 0.95f + 1.0f);      /* dearer than its solar start */
    CHECK(a.deye.grid_pct > 10.0f);
    CHECK(a.byd.st.grid_kwh > 1.9 && a.byd.st.cost_ct < -9.0);
    CHECK(a.deye.st.grid_kwh > 3.0 && a.deye.st.cost_ct > 90.0);
    CHECK(a.since == NOW_UNIX);

    bat_cost_save_now();
    CHECK(memcmp(f_blob, &s_rec, sizeof(s_rec)) == 0);       /* the negative price is what is stored */
    int saves = f_saves;                      /* (the tick saved every 15 min on the way) */
    reboot();
    CHECK_I(s_rec.have_deye, 1);
    CHECK_I(s_rec.have_byd, 1);
    step(-5.0f);                              /* the first tick after it: no time has passed for it */
    CHECK(vw.deye.valid && vw.byd.valid);
    CHECK_F(vw.byd.out_ct, a.byd.out_ct, 1e-5);
    CHECK_F(vw.deye.out_ct, a.deye.out_ct, 1e-5);
    CHECK_F(vw.byd.grid_pct, a.byd.grid_pct, 1e-5);
    CHECK_F(vw.deye.grid_pct, a.deye.grid_pct, 1e-5);
    CHECK(memcmp(&vw.deye.st, &a.deye.st, sizeof(a.deye.st)) == 0);
    CHECK(memcmp(&vw.byd.st, &a.byd.st, sizeof(a.byd.st)) == 0);
    CHECK(vw.since == a.since);
    CHECK_F(vw.grid_ct, -5.0, 1e-6);
    /* nothing was cleaned, so nothing is written back */
    bat_cost_save_now();
    CHECK_I(f_saves, saves);
    /* a second restart, and the other way round (negative Deye, positive BYD) */
    reboot();
    step(NAN);
    CHECK_F(vw.byd.out_ct, a.byd.out_ct, 1e-5);
    CHECK_F(vw.grid_ct, -5.0, 1e-6);          /* the last real price, kept */
    CHECK(!vw.grid_live);
    rec_t r;
    memcpy(&r, f_blob, sizeof(r));
    bc_pack_t t = r.deye; r.deye = r.byd; r.byd = t;
    memcpy(f_blob, &r, sizeof(r));
    reboot();
    CHECK_I(s_rec.have_deye, 1);
    CHECK_I(s_rec.have_byd, 1);
    CHECK_F(s_rec.deye.ct, -5.0 / 0.9, 1e-3);
    CHECK(s_rec.byd.ct > 0.0);
}

/* F10: the two storages are validated apart. One value that is no price
 * resets THAT battery's pot; the other battery's price, grid share and
 * counters -- and the broken one's own counters -- stay. */
static void test_one_bad_price_does_not_cost_the_other_battery_its_record(void)
{
    positive_deye_negative_byd();
    bat_cost_save_now();
    rec_t good, r;
    memcpy(&good, f_blob, sizeof(good));
    CHECK(good.byd.ct < 0.0 && good.deye.ct > 0.0);

    static const double bad[] = { NAN, INFINITY, -150.5, 1000.5, -1e30 };
    for (unsigned k = 0; k < sizeof(bad) / sizeof(bad[0]); k++) {
        r = good;
        r.byd.ct = bad[k];
        memcpy(f_blob, &r, sizeof(r));
        int saves = f_saves;
        reboot();
        CHECK_I(s_rec.have_deye, 1);                             /* the Deye: untouched */
        CHECK(s_rec.deye.ct == good.deye.ct && s_rec.deye.grid == good.deye.grid);
        CHECK(memcmp(&s_rec.sd, &good.sd, sizeof(good.sd)) == 0);
        CHECK_I(s_rec.have_byd, 0);                              /* the BYD: starts again ...   */
        CHECK(memcmp(&s_rec.sb, &good.sb, sizeof(good.sb)) == 0); /* ... its counters were fine */
        CHECK(s_rec.since == good.since);
        step(30.0f);
        CHECK(vw.deye.valid && vw.byd.valid);
        CHECK_F(s_rec.byd.ct, 8.0 / 0.9, 1e-6);                  /* seen again: the feed-in tariff */
        CHECK_F(s_rec.byd.grid, 0.0, 0);
        CHECK_F(vw.deye.out_ct, good.deye.ct / 0.95, 1e-4);
        CHECK_F(vw.deye.st.grid_kwh, good.sd.grid_kwh, 1e-12);
        CHECK_F(vw.byd.st.grid_kwh, good.sb.grid_kwh, 1e-12);
        /* the cleaned record replaces the broken one */
        bat_cost_save_now();
        CHECK_I(f_saves, saves + 1);
        memcpy(&r, f_blob, sizeof(r));
        CHECK(bc_pack_ok(&r.byd) && bc_pack_ok(&r.deye));
    }

    /* the other way round: a broken Deye leaves the BYD its negative price */
    r = good; r.deye.ct = NAN;
    memcpy(f_blob, &r, sizeof(r));
    reboot();
    CHECK_I(s_rec.have_deye, 0);
    CHECK_I(s_rec.have_byd, 1);
    CHECK(s_rec.byd.ct == good.byd.ct && s_rec.byd.grid == good.byd.grid);
    CHECK(memcmp(&s_rec.sb, &good.sb, sizeof(good.sb)) == 0);
    CHECK(memcmp(&s_rec.sd, &good.sd, sizeof(good.sd)) == 0);

    /* a grid share that is none */
    r = good; r.byd.grid = 1.5;
    memcpy(f_blob, &r, sizeof(r));
    reboot();
    CHECK_I(s_rec.have_byd, 0);
    CHECK_I(s_rec.have_deye, 1);

    /* broken counters of one battery: only those start over */
    r = good; r.sb.cost_ct = NAN; r.sb.pv_kwh = 3.0;
    memcpy(f_blob, &r, sizeof(r));
    reboot();
    CHECK_I(s_rec.have_byd, 1);
    CHECK(s_rec.byd.ct == good.byd.ct);
    CHECK_F(s_rec.sb.pv_kwh, 0.0, 0);
    CHECK_F(s_rec.sb.grid_kwh, 0.0, 0);
    CHECK(memcmp(&s_rec.sd, &good.sd, sizeof(good.sd)) == 0);
    CHECK(s_rec.since == good.since);
    r = good; r.sd.grid_kwh = -1.0;
    memcpy(f_blob, &r, sizeof(r));
    reboot();
    CHECK_F(s_rec.sd.grid_kwh, 0.0, 0);
    CHECK(memcmp(&s_rec.sb, &good.sb, sizeof(good.sb)) == 0);

    /* the band's edges are prices */
    r = good; r.byd.ct = BC_CT_MIN; r.deye.ct = BC_CT_MAX;
    memcpy(f_blob, &r, sizeof(r));
    reboot();
    CHECK_I(s_rec.have_byd, 1);
    CHECK_I(s_rec.have_deye, 1);

    /* a stored grid price that is none: the default until the feed delivers,
     * and neither battery pays for it */
    r = good; r.grid_ct = NAN;
    memcpy(f_blob, &r, sizeof(r));
    reboot();
    CHECK_I(s_rec.have_grid, 0);
    CHECK_I(s_rec.have_deye, 1);
    CHECK_I(s_rec.have_byd, 1);
    step(NAN);
    CHECK_F(vw.grid_ct, DEF_GRID_CT, 1e-6);
    CHECK(!vw.grid_live);

    /* everything broken: a fresh start, dated anew */
    r = good; r.deye.ct = r.byd.ct = NAN; r.sd.cost_ct = r.sb.cost_ct = NAN;
    memcpy(f_blob, &r, sizeof(r));
    reboot();
    CHECK_I(s_rec.have_deye + s_rec.have_byd, 0);
    CHECK(s_rec.since == 0);
    step(30.0f);
    CHECK(vw.since == NOW_UNIX);
    CHECK(vw.deye.valid && vw.byd.valid);
}

/* What the mixing writes, the loader takes: the price never leaves the band,
 * whatever the two batteries do to each other. */
static void test_price_stays_inside_the_band(void)
{
    bc_pack_t p = { 0.0, 0.0 };
    bc_charge(&p, 0.0, 1.0, 0.5f, -5000.0, 1.0);       /* -100 ct/kWh AC at 50 %: -10000 */
    CHECK_F(p.ct, BC_CT_MIN, 0);
    CHECK(bc_pack_ok(&p));
    bc_charge(&p, 0.0, 1.0, 0.5f, 900000.0, 1.0);
    CHECK_F(p.ct, BC_CT_MAX, 0);
    CHECK(bc_pack_ok(&p));
    /* inside the band nothing is touched: the review's example */
    p.ct = 0.0;
    bc_charge(&p, 0.0, 1.0, 0.9f, -5.0, 1.0);
    CHECK_F(p.ct, -5.5556, 1e-4);
    CHECK(bc_pack_ok(&p));
    /* the lowest grid price at the worst efficiency is inside */
    p.ct = 0.0;
    bc_charge(&p, 0.0, 1.0, 0.7f, BC_GRID_CT_MIN, 1.0);
    CHECK(p.ct > BC_CT_MIN && bc_pack_ok(&p));
    bc_pack_t q = { NAN, 0.0 };
    CHECK(!bc_pack_ok(&q));
    q.ct = 10.0; q.grid = NAN;
    CHECK(!bc_pack_ok(&q));
    bc_stats_t s = { 1.0, 2.0, 0.0, -30.0 };           /* a negative cost is one */
    CHECK(bc_stats_ok(&s));
    s.other_kwh = -0.1;
    CHECK(!bc_stats_ok(&s));
}

/* F04, the battery value: 0 and 100 % are contents, 101 and 65535 are not --
 * they used to be multiplied with the capacity as they came. */
static void test_battery_value_needs_a_real_soc(void)
{
    static const struct { float soc; bool known; float kwh; } T[] = {
        { 0.0f, true, 0.0f }, { 100.0f, true, 10.0f }, { 101.0f, false, 0.0f },
        { 65535.0f, false, 0.0f }, { -1.0f, false, 0.0f }, { NAN, false, 0.0f },
    };
    for (unsigned k = 0; k < sizeof(T) / sizeof(T[0]); k++) {
        world();
        f_live.bat_soc = T[k].soc;
        f_ts.byd_soc   = T[k].soc;
        step(30.0f);
        if (T[k].known) {
            CHECK(vw.deye.valid && vw.byd.valid);
            CHECK_F(vw.deye.content_kwh, T[k].kwh, 1e-5);
            CHECK_F(vw.byd.content_kwh, T[k].kwh, 1e-5);
            CHECK_F(vw.deye.value_eur, T[k].kwh * 8.0 / 0.95 / 100.0, 1e-5);
            CHECK_F(vw.byd.value_eur, T[k].kwh * 8.0 / 0.9 / 100.0, 1e-5);
        } else {
            /* never seen with a content: no pot is made up for it */
            CHECK(!vw.deye.valid && !vw.byd.valid);
            CHECK(isnan(vw.deye.content_kwh) && isnan(vw.byd.content_kwh));
            CHECK(isnan(vw.deye.value_eur) && isnan(vw.byd.value_eur));
        }
    }

    /* A pot that exists: a step with a broken SoC leaves it alone. At 65535 %
     * of 10 kWh the hour of grid charge was stirred into 6553 kWh of content
     * and the battery was "worth" hundreds of euros. */
    world();
    step(30.0f);
    double ct0 = s_rec.deye.ct;
    f_live.bat_soc = 65535.0f; f_live.bat_p = -3000.0f; f_grid_w = 4000.0f;
    for (int i = 0; i < 360; i++) step(30.0f);
    CHECK(vw.deye.valid);                                  /* the pot and its price stay */
    CHECK(s_rec.deye.ct == ct0);
    CHECK_F(s_rec.sd.grid_kwh, 0.0, 0);
    CHECK(isnan(vw.deye.content_kwh));
    CHECK(isnan(vw.deye.value_eur));
    CHECK(isfinite(vw.deye.out_ct));
    f_live.bat_soc = 101.0f;
    for (int i = 0; i < 10; i++) step(30.0f);
    CHECK(s_rec.deye.ct == ct0);
    CHECK(isnan(vw.deye.value_eur));
    /* the value is back: the charge is priced again */
    f_live.bat_soc = 100.0f;
    for (int i = 0; i < 10; i++) step(30.0f);
    CHECK(s_rec.deye.ct > ct0);
    CHECK_F(vw.deye.content_kwh, 10.0, 1e-5);
    CHECK(vw.deye.value_eur > 0.8f);
    /* the BYD alike */
    f_live.bat_p = 0.0f;
    double bct0 = s_rec.byd.ct;
    f_ts.byd_soc = 65535.0f; f_ts.byd_w = -2000.0f;
    for (int i = 0; i < 30; i++) step(30.0f);
    CHECK(s_rec.byd.ct == bct0);
    CHECK(isnan(vw.byd.content_kwh) && isnan(vw.byd.value_eur));
    f_ts.byd_soc = 0.0f;
    for (int i = 0; i < 3; i++) step(30.0f);
    CHECK(s_rec.byd.ct > bct0);                            /* an empty battery takes the grid price */
    CHECK_F(vw.byd.content_kwh, 0.0, 0);
}

/* F11: a gap in the prices (NAN) is "unknown". The Deye charges from the
 * grid at 30 ct, then the price is missing for a quarter hour while it keeps
 * charging, then 10 ct. The gap is valued at nothing -- not at the 30 ct of
 * the quarter hour before it: no counter moves, the pot keeps its price. */
static void test_price_gap_is_not_valued(void)
{
    world();
    step(30.0f);
    f_live.bat_p = -3000.0f; f_grid_w = 4000.0f;
    for (int i = 0; i < 90; i++) step(30.0f);
    bat_cost_status_t a = vw;
    double ct0 = s_rec.deye.ct;
    CHECK(a.deye.st.grid_kwh > 0.5 && a.deye.st.cost_ct > 15.0);
    for (int i = 0; i < 90; i++) step(NAN);                   /* 15 min without a price */
    CHECK_F(vw.deye.st.grid_kwh, a.deye.st.grid_kwh, 1e-9);
    CHECK_F(vw.deye.st.cost_ct, a.deye.st.cost_ct, 1e-9);
    CHECK_F(vw.deye.st.pv_kwh, a.deye.st.pv_kwh, 1e-9);
    CHECK_F(s_rec.deye.ct, ct0, 1e-12);
    CHECK(!vw.grid_live);
    CHECK_F(vw.grid_ct, 30.0, 1e-6);                          /* shown as the last known, not used */
    /* the price is back: valued again, at the new price */
    step(10.0f);
    CHECK(vw.grid_live);
    double g0 = vw.deye.st.grid_kwh, c0 = vw.deye.st.cost_ct;
    for (int i = 0; i < 90; i++) step(10.0f);
    double dg = vw.deye.st.grid_kwh - g0, dc = vw.deye.st.cost_ct - c0;
    CHECK(dg > 0.5);
    CHECK_F(dc / dg, 10.0, 1e-3);                              /* every new kWh at 10 ct */
    /* a broken feed value (below -100 ct) is no price either */
    a = vw;
    step(-500.0f);
    CHECK_F(vw.deye.st.grid_kwh, a.deye.st.grid_kwh, 1e-9);
}

/* The operator's correction (2026-12-24): price and cost counter of ONE
 * battery, on the next tick, saved at once; refused for a battery without
 * a price or a value outside the band. */
static void test_fix_by_hand(void)
{
    world();
    step(30.0f);
    f_live.bat_p = -3000.0f; f_grid_w = 4000.0f;
    for (int i = 0; i < 90; i++) step(30.0f);
    double byd0 = s_rec.byd.ct, c0 = vw.deye.st.cost_ct;
    int saves = f_saves;
    CHECK(!bat_cost_fix(2, 20.0f, 0));
    CHECK(!bat_cost_fix(0, 5000.0f, 0));
    CHECK(bat_cost_fix(0, 20.0f, -0.10f));
    CHECK(!bat_cost_fix(1, 20.0f, 0));                       /* the first still waits: refused */
    step(30.0f);                                             /* applied, then this step at 30 ct */
    CHECK(f_saves > saves);
    CHECK(strstr(f_ctl, "Deye") != NULL);
    CHECK_F(s_rec.byd.ct, byd0, 1e-12);                      /* the other battery untouched */
    f_live.bat_p = 0.0f;                                     /* idle: the price stays as set */
    step(30.0f);
    CHECK_F(vw.deye.out_ct, 20.0, 0.5);
    CHECK(vw.deye.st.cost_ct < c0 - 9.0);                    /* -0.10 EUR (+ one step at 30 ct) */
    /* cost only, the price kept */
    double ct1 = s_rec.deye.ct;
    CHECK(bat_cost_fix(0, NAN, 0.5f));
    step(30.0f);
    CHECK_F(s_rec.deye.ct, ct1, 1e-9);
}

/* F04: the RTU reader's flag. bat_soc_ok false: bat_soc is NAN or an OLDER
 * value -- no content from it, even when it looks like a percentage. */
static void test_deye_content_needs_the_soc_flag(void)
{
    world();
    step(30.0f);
    CHECK_F(vw.deye.content_kwh, 5.0, 1e-5);
    f_live.bat_soc_ok = false;                                /* 50 % still in the record */
    step(30.0f);
    CHECK(isnan(vw.deye.content_kwh));
    f_live.bat_soc_ok = true;
    step(30.0f);
    CHECK_F(vw.deye.content_kwh, 5.0, 1e-5);
}

int main(void)
{
    RUN(test_start_value_is_feed_in_with_losses);
    RUN(test_pv_charge_keeps_pv_price);
    RUN(test_grid_into_empty_battery);
    RUN(test_half_grid_half_pv_content);
    RUN(test_discharge_keeps_price);
    RUN(test_house_is_fed_first);
    RUN(test_two_batteries_share_import);
    RUN(test_byd_feeds_deye);
    RUN(test_idle_and_unknown_change_nothing);
    RUN(test_short_steps_add_up);
    RUN(test_soc_zero_is_a_value);
    RUN(test_soc_outside_0_to_100_is_unknown);
    RUN(test_price_stays_inside_the_band);
    RUN(test_negative_byd_price_survives_a_restart);
    RUN(test_one_bad_price_does_not_cost_the_other_battery_its_record);
    RUN(test_battery_value_needs_a_real_soc);
    RUN(test_price_gap_is_not_valued);
    RUN(test_deye_content_needs_the_soc_flag);
    RUN(test_fix_by_hand);
    return t_report("bat_cost");
}
