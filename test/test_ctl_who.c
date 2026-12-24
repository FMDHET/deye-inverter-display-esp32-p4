#include "harness.h"
#include "fakes.h"

#include <stdint.h>
#include <stdlib.h>
#include <time.h>

/* "Does the battery do what was confirmed?" -- for the BYD as for the Deye
 * (review, line 25), and the line that says the internet fetches are
 * suspended. Both inverters' states are faked here. */
#include "freertos/FreeRTOS.h"
#include "deye_ctrl.h"
#include "deye_force.h"
#include "modbus_rtu.h"
#include "modbus_tcp.h"
#include "fronius_storage.h"
#include "energy_mgr.h"
#include "em_cfg.h"
#include "bat_lock.h"

static deye_ctrl_status_t       f_cs;
static mb_deye_live_t           f_live;
static modbus_tcp_status_t      f_ts;
static fronius_storage_status_t f_fs;
static em_status_t              f_es;
static em_cfg_t                 f_cfg;
static bool                     f_feeds_off;
static int64_t                  f_pause;

void deye_ctrl_get_status(deye_ctrl_status_t *o) { *o = f_cs; }
const char *deye_ctrl_src_name(deye_src_t s) { (void)s; return "Web"; }
void modbus_rtu_get_deye_live(mb_deye_live_t *o) { *o = f_live; }
void modbus_tcp_get_status(modbus_tcp_status_t *o) { *o = f_ts; }
bool modbus_tcp_sls_blind(void) { return false; }
void fronius_storage_get(fronius_storage_status_t *o) { *o = f_fs; }
const char *fronius_storage_src_name(uint8_t s) { (void)s; return "Ladeplan"; }
void em_mgr_get_status(em_status_t *o) { *o = f_es; }
void em_cfg_get(em_cfg_t *o) { *o = f_cfg; }
int64_t em_mgr_pause_until(void) { return f_pause; }
bool em_mgr_feeds_suspended(void) { return f_feeds_off; }
static char f_trouble[96];             /* em_mgr_feeds_trouble(): "" = fine */
bool em_mgr_feeds_trouble(char *out, size_t len)
{
    snprintf(out, len, "%s", f_trouble);
    return f_trouble[0] != '\0';
}

/* for the facts (ctl_who_facts_*) */
static int          f_bus;                 /* control target, -1 = none */
static uint8_t      f_slave;
static bool         f_soc_have;            /* modbus_rtu_deye_soc: a stored value */
static float        f_soc_val;
static uint32_t     f_soc_age_ms;
static bool         f_pc;                  /* deye_ctrl_get_power_confirmed */
static int          f_pc_w;
static uint32_t     f_pc_age_ms;
static mb_dev_cfg_t f_devs[MB_MAX_DEVICES];
static int          f_ndev;
void modbus_rtu_deye_target(int *bus, uint8_t *slave) { if (bus) *bus = f_bus; if (slave) *slave = f_slave; }
bool modbus_rtu_deye_soc(float *soc, uint32_t *age_ms)
{
    if (!f_soc_have) { if (age_ms) *age_ms = UINT32_MAX; return false; }
    if (soc) *soc = f_soc_val;
    if (age_ms) *age_ms = f_soc_age_ms;
    return true;
}
bool deye_ctrl_get_power_confirmed(int *w, uint32_t *age_ms)
{
    if (w) *w = f_pc_w;
    if (age_ms) *age_ms = f_pc_age_ms;
    return f_pc;
}
int modbus_tcp_get_devices(mb_dev_cfg_t *out, int max)
{
    int n = f_ndev < max ? f_ndev : max;
    memcpy(out, f_devs, (size_t)n * sizeof(*out));
    return n;
}

#include "../main/ctl_who.c"

static void fresh(void)
{
    fake_time_set_ms(1000000);
    memset(&f_cs, 0, sizeof(f_cs));
    memset(&f_live, 0, sizeof(f_live));
    memset(&f_ts, 0, sizeof(f_ts));
    memset(&f_fs, 0, sizeof(f_fs));
    memset(&f_es, 0, sizeof(f_es));
    memset(&f_cfg, 0, sizeof(f_cfg));
    f_feeds_off = false; f_pause = 0;
    f_bus = -1; f_slave = 0; f_soc_have = false; f_soc_val = NAN; f_soc_age_ms = UINT32_MAX;
    f_pc = false; f_pc_w = -1; f_pc_age_ms = UINT32_MAX;
    memset(f_devs, 0, sizeof(f_devs)); f_ndev = 0;
    fake_nvs_degraded = false;
    f_cs.tgt_bus = f_cs.tgt_slave = 0xFF; f_cs.nb_bus = f_cs.nb_slave = 0xFF;
    f_ts.dev_count = f_ts.connected = 1;
    f_ts.byd_w = 0; f_ts.byd_soc = 50; f_ts.pv_w = 0;
    f_ts.house_w = f_ts.grid_w = f_ts.deye_w = f_ts.deye_soc = NAN;
    memset(&s_fx, 0, sizeof(s_fx));
    memset(&s_bfx, 0, sizeof(s_bfx));
    ctl_who_effect_tick();
}

/* n ticks of 10 s */
static void ticks(int n)
{
    for (int i = 0; i < n; i++) { fake_time_advance_ms(10000); ctl_who_effect_tick(); }
}

static void force(uint8_t mode, uint16_t w, bool confirmed)
{
    f_fs.force = mode; f_fs.force_w = w; f_fs.forcing = confirmed; f_fs.force_soc = 80;
    f_fs.force_seq++;
}

static void test_byd_charge_order_but_it_discharges(void)
{
    fresh();
    uint32_t since = 0; float w = 0;
    CHECK_I(ctl_who_effect_byd(NULL, NULL), CTL_FX_NONE);       /* nothing ordered */

    force(FRONIUS_FORCE_CHARGE, 2000, true);
    f_ts.byd_w = 1500;                                          /* + = discharging */
    ticks(1);
    CHECK_I(ctl_who_effect_byd(NULL, NULL), CTL_FX_SETTLING);   /* just ordered */
    ticks(5);
    CHECK_I(ctl_who_effect_byd(NULL, NULL), CTL_FX_SETTLING);   /* 50 s since the order */
    ticks(1);                                                   /* 60 s: settled, now counted */
    CHECK_I(ctl_who_effect_byd(NULL, NULL), CTL_FX_OK);         /* wrong, but not for long enough */
    ticks(4);
    CHECK_I(ctl_who_effect_byd(NULL, NULL), CTL_FX_OK);         /* 40 s of it */
    ticks(1);                                                   /* 45 s and more */
    CHECK_I(ctl_who_effect_byd(&since, &w), CTL_FX_WRONG);
    CHECK(since >= 45);
    CHECK_F(w, 1500, 0.1);

    /* shown behind the BYD's line, as a warning */
    ctl_who_t o;
    ctl_who_byd(&o);
    CHECK(o.show);
    CHECK_I(o.level, CTL_WHO_WARN);
    CHECK(strstr(o.detail, "ACHTUNG") != NULL);
    CHECK(strstr(o.detail, "der BYD mit 1.5 kW") != NULL);

    /* it turns round: over at once */
    f_ts.byd_w = -1800;
    ticks(1);
    CHECK_I(ctl_who_effect_byd(&since, NULL), CTL_FX_OK);
    CHECK_I(since, 0);
    ctl_who_byd(&o);
    CHECK(strstr(o.detail, "ACHTUNG") == NULL);
    CHECK_I(o.level, CTL_WHO_INFO);
}

static void test_byd_tolerance_settle_and_freshness(void)
{
    fresh();
    force(FRONIUS_FORCE_CHARGE, 2000, true);
    /* charging LESS than asked, or resting within the tolerance: no alert */
    f_ts.byd_w = 120;
    ticks(20);
    CHECK_I(ctl_who_effect_byd(NULL, NULL), CTL_FX_OK);
    /* no fresh measurement: unknown, never "fine" -- and the wrong time
     * starts over when it returns */
    f_ts.byd_w = 900;
    ticks(3);
    f_ts.byd_w = NAN;
    ticks(1);
    CHECK_I(ctl_who_effect_byd(NULL, NULL), CTL_FX_UNKNOWN);
    f_ts.byd_w = 900;
    ticks(5);
    CHECK_I(ctl_who_effect_byd(NULL, NULL), CTL_FX_OK);         /* 40 s since it came back */
    ticks(1);
    CHECK_I(ctl_who_effect_byd(NULL, NULL), CTL_FX_WRONG);
    /* a new order (another number, or another power): the settle time again */
    force(FRONIUS_FORCE_CHARGE, 2000, true);
    ticks(1);
    CHECK_I(ctl_who_effect_byd(NULL, NULL), CTL_FX_SETTLING);
    f_fs.force_w = 3000;
    ticks(6);
    CHECK_I(ctl_who_effect_byd(NULL, NULL), CTL_FX_SETTLING);
    ticks(1);
    CHECK_I(ctl_who_effect_byd(NULL, NULL), CTL_FX_OK);         /* 60 s since the change of power */
    /* requested but not confirmed by the Fronius: nothing to hold it to */
    force(FRONIUS_FORCE_CHARGE, 2000, false);
    ticks(20);
    CHECK_I(ctl_who_effect_byd(NULL, NULL), CTL_FX_NONE);
    /* not connected: unknown */
    force(FRONIUS_FORCE_CHARGE, 2000, true);
    f_ts.connected = 0;
    ticks(20);
    CHECK_I(ctl_who_effect_byd(NULL, NULL), CTL_FX_UNKNOWN);
}

static void test_byd_discharge_order_and_the_inverters_losses(void)
{
    fresh();
    force(FRONIUS_FORCE_DISCHARGE, 2000, true);
    /* byd_w is AC minus solar DC: at 8 kW of sun a resting battery reads as
     * ~300 W of "charging". That is the inverter, not the battery. */
    f_ts.pv_w = 8000; f_ts.byd_w = -300;
    ticks(20);
    CHECK_I(ctl_who_effect_byd(NULL, NULL), CTL_FX_OK);
    /* really charging against a discharge order */
    f_ts.byd_w = -1500;
    ticks(6);
    CHECK_I(ctl_who_effect_byd(NULL, NULL), CTL_FX_WRONG);
    /* at night the plain tolerance counts */
    f_ts.pv_w = 0; f_ts.byd_w = -300;
    ticks(1);
    CHECK_I(ctl_who_effect_byd(NULL, NULL), CTL_FX_WRONG);
}

static void test_byd_discharges_despite_our_block(void)
{
    fresh();
    f_fs.blocked = true;                                        /* our block, confirmed */
    f_ts.byd_w = 0;
    ticks(10);
    CHECK_I(ctl_who_effect_byd(NULL, NULL), CTL_FX_OK);
    f_ts.byd_w = -2000;                                         /* charging under a block is fine */
    ticks(10);
    CHECK_I(ctl_who_effect_byd(NULL, NULL), CTL_FX_OK);
    f_ts.byd_w = 1200;
    ticks(6);
    CHECK_I(ctl_who_effect_byd(NULL, NULL), CTL_FX_WRONG);
    ctl_who_t o;
    ctl_who_byd(&o);
    CHECK_I(o.level, CTL_WHO_WARN);
    CHECK(strstr(o.detail, "trotz Sperre") != NULL);
    /* block lifted: nothing ordered, nothing wrong */
    f_fs.blocked = false;
    ticks(1);
    CHECK_I(ctl_who_effect_byd(NULL, NULL), CTL_FX_NONE);
}

/* The Deye's diagnosis is untouched by the BYD's. */
static void test_deye_effect_is_its_own(void)
{
    fresh();
    f_cs.mode = DEYE_MODE_FORCE_CHARGE; f_cs.confirmed = 1; f_cs.seq = 7;
    f_live.valid = f_live.online = true; f_live.bat_p = 2000;   /* discharging */
    ticks(12);
    CHECK_I(ctl_who_effect(NULL, NULL), CTL_FX_WRONG);
    CHECK_I(ctl_who_effect_byd(NULL, NULL), CTL_FX_NONE);
}

static void test_suspended_feeds_show_on_the_automation_line(void)
{
    fresh();
    f_cfg.mode = EM_MODE_AUTO;
    ctl_who_t o;
    ctl_who_auto(&o);
    CHECK(!o.show);
    CHECK(strcmp(o.line, "Planer: Automatik") == 0);
    f_feeds_off = true;
    ctl_who_auto(&o);
    CHECK(o.show);
    CHECK_I(o.level, CTL_WHO_WARN);
    CHECK(strstr(o.line, "Planer: Automatik") != NULL);
    CHECK(strstr(o.line, "Abrufe ausgesetzt") != NULL);
    CHECK(strstr(o.detail, "lokale") != NULL);
    /* next to a pause as well */
    f_pause = 1798160000;
    ctl_who_auto(&o);
    CHECK(strstr(o.line, "pausiert") != NULL);
    CHECK(strstr(o.line, "Abrufe ausgesetzt") != NULL);
    CHECK_I(o.level, CTL_WHO_WARN);
}

/* ---- Funktionswunsch: the facts per storage, side by side ---------------- */

static void test_deye_facts(void)
{
    ctl_who_facts_t f;
    fresh();
    ctl_who_facts_deye(&f);
    CHECK(strstr(f.dev, "kein Steuerbus") != NULL);
    CHECK(isnan(f.soc_pct));
    CHECK(f.soc_age_s == UINT32_MAX);
    CHECK_I(f.req, CTL_REQ_NONE);
    CHECK_I(f.conf_w, -1);
    CHECK_I(f.undo, CTL_UNDO_NONE);
    CHECK(f.undo_txt[0] == '\0');

    /* a confirmed forced discharge at bus 0, address 1, SoC 4 s old */
    f_bus = 0; f_slave = 1;
    f_soc_have = true; f_soc_val = 55.0f; f_soc_age_ms = 4200;
    f_cs.mode = DEYE_MODE_FORCE_DISCHARGE; f_cs.power_w = 3000; f_cs.confirmed = 1;
    f_cs.tgt_bus = 0; f_cs.tgt_slave = 1;
    f_pc = true; f_pc_w = 3000; f_pc_age_ms = 7000;
    ctl_who_facts_deye(&f);
    CHECK(strcmp(f.dev, "Bus 0, Adresse 1") == 0);          /* our intervention is there too: not repeated */
    CHECK_F(f.soc_pct, 55.0, 0);
    CHECK_I(f.soc_age_s, 4);
    CHECK_I(f.req, CTL_REQ_DISCHARGE);
    CHECK_I(f.req_w, 3000);
    CHECK_I(f.conf, CTL_REQ_DISCHARGE);
    CHECK_I(f.conf_w, 3000);
    CHECK_I(f.conf_age_s, 7);
    CHECK(f.confirmed);

    /* a new power asked for, the inverter still at the old one */
    f_cs.power_w = 1500; f_pc = false; f_pc_w = 3000;
    ctl_who_facts_deye(&f);
    CHECK_I(f.req_w, 1500);
    CHECK_I(f.conf_w, 3000);
    CHECK(!f.confirmed);

    /* F04: the last stored "SoC" is no percentage -- no value, no age */
    static const float bad[] = { 101.0f, 65535.0f, -1.0f, NAN };
    for (unsigned k = 0; k < sizeof(bad) / sizeof(bad[0]); k++) {
        f_soc_val = bad[k];
        ctl_who_facts_deye(&f);
        CHECK(isnan(f.soc_pct));
        CHECK(f.soc_age_s == UINT32_MAX);
    }
    f_soc_val = 0.0f;   ctl_who_facts_deye(&f); CHECK_F(f.soc_pct, 0.0, 0);   CHECK_I(f.soc_age_s, 4);
    f_soc_val = 100.0f; ctl_who_facts_deye(&f); CHECK_F(f.soc_pct, 100.0, 0);

    /* Normal owed to a device that is no longer the target */
    f_cs.mode = DEYE_MODE_NORMAL; f_cs.owed = 1; f_cs.target_moved = 1; f_cs.owed_mode = DEYE_MODE_FORCE_DISCHARGE;
    f_bus = 1; f_slave = 2;
    ctl_who_facts_deye(&f);
    CHECK(strstr(f.dev, "Bus 1, Adresse 2") == f.dev);
    CHECK(strstr(f.dev, "unser Eingriff steht an Bus 0, Adresse 1") != NULL);
    CHECK_I(f.undo, CTL_UNDO_DEYE_MOVED);
    CHECK(strstr(f.undo_txt, "Bus 0, Adresse 1") != NULL);
    CHECK_I(f.req, CTL_REQ_NONE);
    /* owed at the target itself */
    f_cs.target_moved = 0; f_bus = 0; f_slave = 1; f_cs.owed_s = 40; f_cs.fail_reg = 142; f_cs.owed_tries = 3;
    ctl_who_facts_deye(&f);
    CHECK_I(f.undo, CTL_UNDO_DEYE_OWED);
    CHECK(strstr(f.undo_txt, "seit 40 s") != NULL && strstr(f.undo_txt, "Register 142") != NULL);
    /* Normal not written */
    f_cs.owed = 0; f_cs.tgt_bus = f_cs.tgt_slave = 0xFF; f_cs.unchecked = DEYE_UNCHK_OTHER;
    ctl_who_facts_deye(&f);
    CHECK_I(f.undo, CTL_UNDO_DEYE_UNCHECKED);
    CHECK(strstr(f.undo_txt, "anderes Ger\xc3\xa4t") != NULL);
    /* settings store unreadable */
    f_cs.unchecked = 0; fake_nvs_degraded = true;
    ctl_who_facts_deye(&f);
    CHECK_I(f.undo, CTL_UNDO_STORE);
    CHECK(strcmp(f.dev, "Bus 0, Adresse 1") == 0);
}

static void fronius_dev(int i, const char *ip, uint8_t unit)
{
    snprintf(f_devs[i].ip, sizeof(f_devs[i].ip), "%s", ip);
    f_devs[i].port = 0; f_devs[i].slave = unit; f_devs[i].mfr = MB_MFR_FRONIUS;
    f_devs[i].role = MB_ROLE_INVERTER; f_devs[i].enabled = 1;
    if (f_ndev <= i) f_ndev = i + 1;
}

static void test_byd_facts_device_and_soc(void)
{
    ctl_who_facts_t f;
    fresh();
    f_ts.byd_soc = NAN;
    ctl_who_facts_byd(&f);
    CHECK(strcmp(f.dev, "kein Fronius-Speicher gefunden") == 0);

    snprintf(f_fs.ip, sizeof(f_fs.ip), "192.168.1.30");
    fronius_dev(0, "192.168.1.31", 1);                         /* another IP: not it */
    fronius_dev(1, "192.168.1.30", 1);
    ctl_who_facts_byd(&f);
    CHECK(strcmp(f.dev, "Fronius 192.168.1.30, Port 502, Unit 1, Seriennummer nicht gelesen") == 0);
    snprintf(f_fs.dev_sn, sizeof(f_fs.dev_sn), "SN-A");
    ctl_who_facts_byd(&f);
    CHECK(strcmp(f.dev, "Fronius 192.168.1.30, Port 502, Unit 1, Seriennummer SN-A") == 0);
    /* two inverters behind the same datalogger: the unit is not guessed */
    fronius_dev(2, "192.168.1.30", 2);
    ctl_who_facts_byd(&f);
    CHECK(strstr(f.dev, "Unit nicht eindeutig (2 Ger") != NULL);
    CHECK(strstr(f.dev, "Unit 1") == NULL);
    f_ndev = 2;

    /* F07: another inverter answers at the address */
    f_fs.dev_swapped = true; f_fs.dev_pending = true; f_fs.owed = true; f_fs.restore_needed = true;
    snprintf(f_fs.dev_sn, sizeof(f_fs.dev_sn), "SN-B");
    snprintf(f_fs.restore_sn, sizeof(f_fs.restore_sn), "SN-A");
    ctl_who_facts_byd(&f);
    CHECK(strstr(f.dev, "Seriennummer SN-B") != NULL && strstr(f.dev, "ANDERES") != NULL &&
          strstr(f.dev, "SN-A") != NULL);
    CHECK_I(f.undo, CTL_UNDO_BYD_SWAPPED);
    CHECK(strstr(f.undo_txt, "SN-A") != NULL && strstr(f.undo_txt, "SN-B") != NULL);
    /* ... and the display's line says so, short */
    ctl_who_t o;
    ctl_who_byd(&o);
    CHECK_I(o.level, CTL_WHO_ERR);
    CHECK(strstr(o.line, "anderer Fronius") != NULL);
    CHECK(strlen(o.line) < 64);
    CHECK(strstr(o.detail, "SN-B") != NULL);
    /* the old device left the list */
    f_fs.dev_swapped = false; f_fs.restore_tries = 2;
    ctl_who_facts_byd(&f);
    CHECK_I(f.undo, CTL_UNDO_BYD_DEV);
    ctl_who_byd(&o);
    CHECK(strstr(o.line, "Fronius ersetzt") != NULL);
    /* restore failed / due */
    f_fs.dev_pending = false; f_fs.restore_failed = true;
    snprintf(f_fs.restore_err, sizeof(f_fs.restore_err), "Zeit\xc3\xbc" "berschreitung");
    ctl_who_facts_byd(&f);
    CHECK_I(f.undo, CTL_UNDO_BYD_FAILED);
    CHECK(strstr(f.undo_txt, "2 Versuche") != NULL);
    f_fs.restore_failed = false; f_fs.ok = false;
    ctl_who_facts_byd(&f);
    CHECK_I(f.undo, CTL_UNDO_BYD_DUE);
    CHECK(strstr(f.undo_txt, "antwortet nicht") != NULL);
    f_fs.restore_needed = false;
    ctl_who_facts_byd(&f);
    CHECK_I(f.undo, CTL_UNDO_NONE);

    /* the last valid SoC with its age: the poll's now ... */
    f_ts.byd_soc = 47.0f;
    ticks(1);
    ctl_who_facts_byd(&f);
    CHECK_F(f.soc_pct, 47.0, 0);
    CHECK_I(f.soc_age_s, 0);
    /* ... its last one when it goes stale (or reads nonsense) ... */
    f_ts.byd_soc = NAN;
    ticks(3);
    f_ts.byd_soc = 65535.0f;
    ctl_who_facts_byd(&f);
    CHECK_F(f.soc_pct, 47.0, 0);
    CHECK_I(f.soc_age_s, 30);
    ticks(1);                                                   /* 65535 is never remembered */
    ctl_who_facts_byd(&f);
    CHECK_F(f.soc_pct, 47.0, 0);
    CHECK_I(f.soc_age_s, 40);
    /* ... or the storage module's, when that is newer */
    f_fs.soc_last_pct = 52.0f; f_fs.soc_last_at = (int64_t)time(NULL) - 5;
    ctl_who_facts_byd(&f);
    CHECK_F(f.soc_pct, 52.0, 0);
    CHECK(f.soc_age_s <= 6);
    f_fs.soc_last_pct = 101.0f;                                 /* not a percentage: not taken */
    ctl_who_facts_byd(&f);
    CHECK_F(f.soc_pct, 47.0, 0);
    /* 0 % is a value */
    f_ts.byd_soc = 0.0f;
    ctl_who_facts_byd(&f);
    CHECK_F(f.soc_pct, 0.0, 0);
    CHECK_I(f.soc_age_s, 0);
}

static void test_byd_facts_requested_and_confirmed(void)
{
    ctl_who_facts_t f;
    fresh();
    snprintf(f_fs.ip, sizeof(f_fs.ip), "192.168.1.30");
    f_fs.read_at = (int64_t)time(NULL) - 12;
    /* F14's case: a discharge confirmed, a charge requested since */
    f_fs.force = FRONIUS_FORCE_CHARGE; f_fs.force_w = 2000; f_fs.force_seq = 5; f_fs.forcing = false;
    f_fs.force_conf_seq = 4; f_fs.force_conf = FRONIUS_FORCE_DISCHARGE; f_fs.force_conf_w = 1500;
    ctl_who_facts_byd(&f);
    CHECK_I(f.req, CTL_REQ_CHARGE);
    CHECK_I(f.req_w, 2000);
    CHECK_I(f.conf, CTL_REQ_DISCHARGE);
    CHECK_I(f.conf_w, 1500);
    CHECK(!f.confirmed);
    CHECK(f.conf_age_s >= 12 && f.conf_age_s <= 13);
    /* confirmed */
    f_fs.forcing = true; f_fs.force_conf_seq = 5; f_fs.force_conf = FRONIUS_FORCE_CHARGE; f_fs.force_conf_w = 2000;
    ctl_who_facts_byd(&f);
    CHECK(f.confirmed);
    CHECK_I(f.conf, CTL_REQ_CHARGE);
    CHECK_I(f.conf_w, 2000);
    /* the operator's lock, not confirmed yet */
    memset(&f_fs, 0, sizeof(f_fs));
    snprintf(f_fs.ip, sizeof(f_fs.ip), "192.168.1.30");
    f_fs.lock_req = true;
    ctl_who_facts_byd(&f);
    CHECK_I(f.req, CTL_REQ_BLOCK);
    CHECK(!f.confirmed);
    CHECK_I(f.conf, CTL_REQ_NONE);
    CHECK_I(f.conf_w, -1);
    f_fs.blocked = true;
    ctl_who_facts_byd(&f);
    CHECK(f.confirmed);
    CHECK_I(f.conf, CTL_REQ_BLOCK);
    /* nothing ordered */
    memset(&f_fs, 0, sizeof(f_fs));
    ctl_who_facts_byd(&f);
    CHECK_I(f.req, CTL_REQ_NONE);
    CHECK_I(f.conf, CTL_REQ_NONE);
    CHECK(!f.confirmed);
}

int main(void)
{
    RUN(test_byd_charge_order_but_it_discharges);
    RUN(test_byd_tolerance_settle_and_freshness);
    RUN(test_byd_discharge_order_and_the_inverters_losses);
    RUN(test_byd_discharges_despite_our_block);
    RUN(test_deye_effect_is_its_own);
    RUN(test_suspended_feeds_show_on_the_automation_line);
    RUN(test_deye_facts);
    RUN(test_byd_facts_device_and_soc);
    RUN(test_byd_facts_requested_and_confirmed);
    return t_report("ctl_who");
}
