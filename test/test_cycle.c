#include "harness.h"

/* One complete local cycle of the energy manager -- the "most important
 * additional test" of the review (agenten.md).
 *
 * What runs here is the firmware's own code, linked together as on the
 * device: energy_mgr.c (its round), the real reserve planner, em_cfg.c,
 * deye_ctrl.c with its writer pass, deye_force.c, fronius_storage.c,
 * ctl_who.c, ctl_log.c, nvs_store.c and mqtt_fwd.c. Around it stands a
 * simulated plant (test/fakes_cycle): a controlled clock, the flash, an RS485
 * bus with the Deye at id 1 and a second inverter at id 2, a Fronius
 * datalogger with the BYD and a second one beside it. Bus answers take time,
 * and can be lost.
 *
 * A boot is a forked child: its RAM is a pristine copy, whatever the modules
 * keep in statics. The plant, the flash and the wall clock live in a shared
 * mapping and so survive every restart. A power cut is the child leaving in
 * the middle of a bus sequence.
 *
 * For every order three things are compared, as the review asks:
 *   1. the address that was really spoken to (bus/slave id, IP/unit id) --
 *      from the access log of the simulated plant, not from our own status;
 *   2. what the simulated registers hold afterwards;
 *   3. what the status says where web and MQTT read it: deye_ctrl_get_status,
 *      fronius_storage_get, em_mgr_get_status, ctl_who_*, and the two state
 *      messages mqtt_fwd.c really publishes. */

#include <stdlib.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "cyc_world.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_store.h"
#include "em_cfg.h"
#include "energy_mgr.h"
#include "deye_ctrl.h"
#include "deye_force.h"
#include "fronius_storage.h"
#include "modbus_rtu.h"
#include "ctl_who.h"
#include "ctl_log.h"
#include "em_hist.h"

#define T0 1798156800LL                 /* a quarter hour, 2026-12-25 00:00 UTC */

/* A check that documents a FINDING: expected to fail for as long as the
 * finding is open. It is reported, counted apart and does not fail the suite
 * -- the rest of the suite stays meaningful. Once it passes, it says so: the
 * marker can then go. */
#define FINDING(cond, text)                                                    \
    do {                                                                       \
        t_checks++;                                                            \
        if (!(cond)) {                                                         \
            W->findings++;                                                     \
            fprintf(stderr, "  FINDING (expected fail)  %s:%d\n    %s\n    %s\n"   \
                            "    (in %s)\n", __FILE__, __LINE__, #cond, text, t_current); \
        } else {                                                               \
            fprintf(stderr, "  FINDING no longer reproduces  %s:%d\n    %s\n", \
                    __FILE__, __LINE__, text);                                 \
        }                                                                      \
    } while (0)

/* ------------------------------ the boots ------------------------------ */

/* Run `fn` as one life of the display, from reset to power-off. */
static void boot(void (*fn)(void))
{
    W->boot_no++;
    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) { perror("fork"); exit(2); }
    if (pid == 0) {
        t_checks = t_fails = 0;
        fake_now_us = 0;                           /* uptime starts over */
        fn();
        cyc_power_cut();                           /* the end of fn: power off */
    }
    int st = 0;
    waitpid(pid, &st, 0);
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        W->fails++;
        fprintf(stderr, "  FAIL  boot %u crashed (status 0x%x) in %s\n", (unsigned)W->boot_no, st, t_current);
    }
    /* cuts are armed for one boot */
    W->rtu_cut_at = W->rtu_cut_after_write = W->fr_cut_after_write = 0;
}

/* --- inside a boot --- */

static int64_t up_ms(void) { return esp_timer_get_time() / 1000; }
static int64_t s_em_due, s_dy_due;

/* What app_main does, in its order. */
static void sys_boot(void)
{
    nvs_store_init();
    cyc_fs_attach();
    deye_ctrl_start();
    em_cfg_init();
    em_mgr_start();
    cyc_em_task_init();
    cyc_mqtt_boot();
    s_em_due = s_dy_due = up_ms() + 10000;
}

/* The two tasks: each wakes every 10 s or when notified. The writer has the
 * higher priority; an order placed by the manager's round is written right
 * after that round. */
static void sched(void)
{
    if (cyc_task_notified[CYC_TASK_EM] || up_ms() >= s_em_due) {
        cyc_task_notified[CYC_TASK_EM] = false;
        s_em_due = up_ms() + 10000;
        cyc_em_round();
    }
    if (cyc_task_notified[CYC_TASK_DEYE] || up_ms() >= s_dy_due) {
        bool req = cyc_task_notified[CYC_TASK_DEYE];
        cyc_task_notified[CYC_TASK_DEYE] = false;
        s_dy_due = up_ms() + 10000;
        cyc_deye_tick(req);
    }
}

static void run_s(int s)
{
    int64_t end = up_ms() + (int64_t)s * 1000;
    while (up_ms() < end) { cyc_time_pass_ms(1000); sched(); }
}

static void run_until(int64_t unix_t)
{
    while (W->unix_now < unix_t) { cyc_time_pass_ms(1000); sched(); }
}

/* --- what web and MQTT would show right now --- */

static deye_ctrl_status_t       cs;
static fronius_storage_status_t fs;
static em_status_t              es;
static deye_force_t             df;
static ctl_who_t                wd, wb;
static const char              *mq_state, *mq_em;

static void look(void)
{
    deye_ctrl_get_status(&cs);
    fronius_storage_get(&fs);
    em_mgr_get_status(&es);
    deye_force_get(&df);
    ctl_who_deye(&wd);
    ctl_who_byd(&wb);
    cyc_mqtt_publish_all();
    mq_state = cyc_mqtt_last(cyc_mqtt_topic("state"));
    mq_em    = cyc_mqtt_last(cyc_mqtt_topic("em"));
    if (!mq_state) mq_state = "";
    if (!mq_em)    mq_em = "";
    if (getenv("CYC_DEBUG"))
        fprintf(stderr, "[%s @%lld up %llds]\n  deye: mode %d src %d seq %u rev %u state %d conf_w %d soc %u owed %d "
                "moved %d tgt %u/%u fail_reg %u\n  %s | %s\n  byd: force %d forcing %d blocked %d owed %d rst n%d f%d c%d "
                "pend %d err '%s' end '%s'\n  %s | %s\n  em: acting %d paused %d refused %d run %d/%d rsv %d/%d why '%s' "
                "err '%s' prob '%s'\n  %s\n",
                t_current, (long long)(W->unix_now - T0), (long long)(up_ms() / 1000), cs.mode, cs.src, (unsigned)cs.seq,
                (unsigned)cs.rev, cs.state, cs.confirmed_w, cs.confirmed_soc, cs.owed, cs.target_moved, cs.tgt_bus,
                cs.tgt_slave, cs.fail_reg, wd.line, wd.detail, fs.force, fs.forcing, fs.blocked, fs.owed,
                fs.restore_needed, fs.restore_failed, fs.restore_confirmed, fs.dev_pending, fs.err, fs.force_end,
                wb.line, wb.detail, es.acting, es.paused, es.refused, es.deye_run_by, es.byd_run_by, es.rsv_state,
                es.rsv_exec, es.why, es.err, es.problems, mq_state);
}

static bool has(const char *hay, const char *needle) { return hay && strstr(hay, needle) != NULL; }

/* --- the access logs of the plant, from a mark on --- */

static int s_rtu_mark, s_fr_mark;
static void mark(void) { s_rtu_mark = W->rtu_log_n; s_fr_mark = W->fr_log_n; }

/* RTU requests since the mark that went to bus/slave; write: 1 = writes only,
 * 0 = reads only, -1 = both. */
static int rtu_to(int bus, int slave, int write)
{
    int n = 0;
    for (int i = s_rtu_mark; i < W->rtu_log_n && i < CYC_RTU_LOG; i++) {
        const cyc_rtu_acc_t *a = &W->rtu_log[i];
        if (a->bus == bus && a->slave == slave && (write < 0 || a->write == write)) n++;
    }
    return n;
}
/* ... and those that went anywhere else. */
static int rtu_elsewhere(int bus, int slave)
{
    return (W->rtu_log_n - s_rtu_mark) - rtu_to(bus, slave, -1);
}
static int rtu_wrote_reg(uint16_t addr)
{
    int n = 0;
    for (int i = s_rtu_mark; i < W->rtu_log_n && i < CYC_RTU_LOG; i++)
        if (W->rtu_log[i].write && W->rtu_log[i].addr == addr) n++;
    return n;
}
static int rtu_writes(void)
{
    int n = 0;
    for (int i = s_rtu_mark; i < W->rtu_log_n && i < CYC_RTU_LOG; i++) n += W->rtu_log[i].write;
    return n;
}
/* Requests since the mark that went out while the control target was NOT
 * locked -- a configuration change could have moved them to another device. */
static int rtu_unlocked(void)
{
    int n = 0;
    for (int i = s_rtu_mark; i < W->rtu_log_n && i < CYC_RTU_LOG; i++) n += !W->rtu_log[i].locked;
    return n;
}
/* ... whose answer arrived after a change of the bus configuration. */
static int rtu_late(void)
{
    int n = 0;
    for (int i = s_rtu_mark; i < W->rtu_log_n && i < CYC_RTU_LOG; i++)
        n += W->rtu_log[i].rc == MB_DEYE_REQ_ERR_TARGET;
    return n;
}
/* The value of the last write to `addr` since the mark (-1 = none). */
static int rtu_last_val(uint16_t addr)
{
    int v = -1;
    for (int i = s_rtu_mark; i < W->rtu_log_n && i < CYC_RTU_LOG; i++)
        if (W->rtu_log[i].write && W->rtu_log[i].addr == addr) v = W->rtu_log[i].val;
    return v;
}

/* --- the history of a quarter hour (slot k from T0) --- */

static int hist_n(int k, uint8_t src, uint8_t conf) { return W->hist_n[k][src][conf]; }
static int hist_conf_n(int k, uint8_t conf)
{
    int n = 0;
    for (int s = 0; s < 16; s++) n += W->hist_n[k][s][conf];
    return n;
}
/* The pair em_hist would store for the slot: the one seen longest. */
static void hist_top(int k, uint8_t *src, uint8_t *conf)
{
    int best = -1;
    *src = *conf = 0;
    for (int s = 0; s < 16; s++)
        for (int c = 0; c < 4; c++)
            if (W->hist_n[k][s][c] > best) { best = W->hist_n[k][s][c]; *src = (uint8_t)s; *conf = (uint8_t)c; }
}

/* Fronius register writes since the mark to datalogger dev with unit id. */
static int fr_to(int dev, int unit)
{
    int n = 0;
    for (int i = s_fr_mark; i < W->fr_log_n && i < CYC_FR_LOG; i++)
        if (W->fr_log[i].dev == dev && W->fr_log[i].unit == unit) n++;
    return n;
}
static int fr_elsewhere(int dev, int unit) { return (W->fr_log_n - s_fr_mark) - fr_to(dev, unit); }

/* --- the registers of the plant --- */

#define DEYE   (&W->rtu[0])             /* bus 0, id 1: the control target  */
#define OTHER  (&W->rtu[1])             /* bus 0, id 2: never to be touched */
#define FR(f)  (*cyc_fr_reg(0, CYC_FR_P(f)))
#define FR2(f) (*cyc_fr_reg(1, CYC_FR_P(f)))

static bool deye_charging(int w, int soc)
{
    const cyc_rtu_dev_t *d = DEYE;
    if (d->reg[142] != 2 || d->reg[126] != w || d->reg[127] != soc || d->reg[128] != w / 50) return false;
    for (int r = 166; r <= 171; r++) if (d->reg[r] != soc) return false;
    for (int r = 172; r <= 177; r++) if (d->reg[r] != 1) return false;
    return true;
}

/* The operator's own values of the datalogger (cyc_world.c: fr_map). */
static bool fr_original(int dev)
{
    return *cyc_fr_reg(dev, CYC_FR_P(CYC_F_STORCTL)) == 3 && *cyc_fr_reg(dev, CYC_FR_P(CYC_F_OUTWRTE)) == 2604 &&
           *cyc_fr_reg(dev, CYC_FR_P(CYC_F_INWRTE)) == 2604 && *cyc_fr_reg(dev, CYC_FR_P(CYC_F_RVRT)) == 65535;
}
static bool fr_blocked(void)   { return (FR(CYC_F_STORCTL) & 2) && FR(CYC_F_OUTWRTE) == 0; }
/* forced charge at w of WChaMax 7680 W: InWRte +pct, OutWRte -pct (x100) */
static int  fr_pct(int w)      { return (int)(100.0f * (float)w / 7680.0f * 100.0f + 0.5f); }
static bool fr_charging(int w)
{
    return FR(CYC_F_STORCTL) == 3 && (int16_t)FR(CYC_F_INWRTE) == fr_pct(w) && (int16_t)FR(CYC_F_OUTWRTE) == -fr_pct(w);
}
static bool fr_discharging(int w)
{
    return FR(CYC_F_STORCTL) == 3 && (int16_t)FR(CYC_F_OUTWRTE) == fr_pct(w) && (int16_t)FR(CYC_F_INWRTE) == -fr_pct(w);
}

/* The flash, read the way a next boot would read it. */
static bool flash_deye_marker(uint8_t mode, uint8_t bus, uint8_t slave)
{
    uint8_t b = 0xFF, s = 0xFF;
    nvs_store_get_deye_target(&b, &s);
    return nvs_store_get_deye_mode() == mode && (mode == DEYE_MODE_NORMAL || (b == bus && s == slave));
}

/* --- settings --- */

static void settings(uint8_t mode, bool rsv, uint8_t rsv_soc, int64_t rsv_until)
{
    em_cfg_t c;
    char err[100] = "";
    em_cfg_get(&c);
    c.mode = mode; c.deye_kwh = 20; c.byd_kwh = 10; c.byd_ctrl = 1; c.byd_grid_w = 2000;
    c.soc_min_pct = 15; c.soc_max_pct = 95; c.charge_kw = 6;
    c.rsv_on = rsv; c.rsv_soc = rsv_soc; c.rsv_until = (uint32_t)rsv_until;
    esp_err_t e = em_cfg_set(&c, err, sizeof(err));
    if (e != ESP_OK) fprintf(stderr, "  settings refused: %s\n", err);
    CHECK(e == ESP_OK);
}

/* The Deye's plan: CHARGE in the first four quarter hours (2 kW, 2 kW, 5 kW,
 * 5 kW; target 80 %), Normal after that. */
static void plan_one_hour_block(void)
{
    memset(W->plan_act, 0, sizeof(W->plan_act));
    for (int i = 0; i < 4; i++) {
        W->plan_act[i] = EM_ACT_CHARGE;
        W->plan_kw[i] = i < 2 ? 2.0f : 5.0f;
        W->plan_soc_end[i] = 80.0f;
    }
}

/* ============================ 1: the plain cycle ========================= */

/* The three comparisons for "the plan's charge of w to 80 % is in force". */
static void check_plan_charge(int w)
{
    look();
    /* 1. the address */
    CHECK(rtu_elsewhere(0, 1) == 0);
    CHECK(cyc_rtu_is_normal(OTHER));
    CHECK_I(cs.tgt_bus, 0); CHECK_I(cs.tgt_slave, 1);
    /* 2. the registers */
    CHECK(deye_charging(w, 80));
    /* 3. the status */
    CHECK_I(cs.mode, DEYE_MODE_FORCE_CHARGE);
    CHECK_I(cs.src, DEYE_SRC_PLAN);
    CHECK_I(cs.state, DEYE_ST_CONFIRMED);
    CHECK(cs.confirmed);
    CHECK_I(cs.power_w, w);
    CHECK_I(cs.confirmed_w, w);
    CHECK_I(cs.confirmed_soc, 80);
    CHECK(!cs.owed);
    CHECK(es.acting);
    CHECK_I(es.deye_run_by, EM_RUN_PLAN);
    CHECK_I(es.deye_run_w, w);
    CHECK_I(es.deye_run_soc, 80);
    CHECK(has(wd.line, "Ladeplan") && has(wd.line, "Laden"));
    CHECK(has(wd.detail, "im Wechselrichter"));
    CHECK(has(mq_state, "\"deye_mode\":\"Laden\""));
    char want[40];
    snprintf(want, sizeof(want), "\"deye_power\":%d", w);
    CHECK(has(mq_state, want));
    CHECK(has(mq_em, "\"act\":\"") && has(mq_em, "\"mode\":\"Automatik\""));
    /* the flash knows what to undo, and where */
    CHECK(flash_deye_marker(DEYE_MODE_FORCE_CHARGE, 0, 1));
    CHECK(modbus_rtu_deye_target_locked());
}

/* ... and for "the BYD is kept from feeding the Deye's charge". */
static void check_byd_blocked(void)
{
    CHECK_I(fr_elsewhere(0, 1), 0);
    CHECK(fr_original(1));
    CHECK(fr_blocked());
    CHECK(fs.blocked && fs.own_active);
    CHECK(strcmp(fs.ip, "192.168.177.33") == 0);
    CHECK(has(wb.line, "Entladen gesperrt"));
    CHECK(has(mq_em, "\"byd_blocked\":1"));
}

/* ... and for "nothing of ours is left in either inverter". */
static void check_all_normal(void)
{
    look();
    CHECK(cyc_rtu_is_normal(DEYE));
    CHECK(cyc_rtu_is_normal(OTHER));
    CHECK_I(cs.mode, DEYE_MODE_NORMAL);
    CHECK_I(cs.state, DEYE_ST_CONFIRMED);
    CHECK(!cs.owed);
    CHECK(!cs.target_moved);
    CHECK(has(wd.line, "Normal"));
    CHECK(has(mq_state, "\"deye_mode\":\"Normal\""));
    CHECK(flash_deye_marker(DEYE_MODE_NORMAL, 0, 0));
    CHECK(!modbus_rtu_deye_target_locked());
    CHECK(fr_original(0));
    CHECK(fr_original(1));
    CHECK(!fs.blocked && !fs.forcing && !fs.own_active);
    CHECK(!fs.owed && !fs.restore_needed && !fs.restore_failed);
    CHECK(!fronius_storage_owed());
    CHECK(has(wb.line, "Normal"));
    CHECK(has(mq_em, "\"byd_blocked\":0"));
    CHECK(!es.alert_undo);
}

static void b1_cycle(void)
{
    sys_boot();
    settings(EM_MODE_AUTO, false, 0, 0);
    mark();

    /* the first round plans and orders; the writer follows at once */
    run_s(10);
    check_plan_charge(2000);
    CHECK(rtu_to(0, 1, 1) > 0);
    CHECK_I(rtu_wrote_reg(142), 0);                /* was 2 already: no EEPROM cycle */
    uint32_t seq = cs.seq, rev = cs.rev;
    run_s(10);                                     /* the Fronius is asked in the manager's next round */
    look();
    check_byd_blocked();
    CHECK(fr_to(0, 1) > 0);
    CHECK_I(cyc_hist_src, EH_SRC_PLAN);      /* history: the plan's order, confirmed */
    CHECK_I(cyc_hist_conf, EH_CONF_OK);

    /* within the block: nothing is written again while nothing changes */
    mark();
    run_until(T0 + 1790);
    CHECK_I(rtu_writes(), 0);
    CHECK_I(fr_elsewhere(0, 1), 0);
    check_plan_charge(2000);

    /* third quarter hour: 5 kW. The same order, only what changed is written */
    mark();
    run_until(T0 + 1800 + 15);
    check_plan_charge(5000);
    CHECK_I(cs.seq, seq);
    CHECK(cs.rev != rev);
    CHECK_I(rtu_writes(), 2);                      /* 126 and 128; the target and the mode stand */
    CHECK_I(rtu_wrote_reg(126), 1);
    CHECK_I(rtu_wrote_reg(128), 1);
    CHECK(rtu_to(0, 1, 1) == 2);
    check_byd_blocked();

    /* the block ends: Normal, confirmed; the BYD's own limits are back */
    mark();
    run_until(T0 + 3600 + 25);
    check_all_normal();
    CHECK(rtu_to(0, 1, 1) > 0);
    CHECK(rtu_elsewhere(0, 1) == 0);
    CHECK(fr_to(0, 1) > 0 && fr_elsewhere(0, 1) == 0);
    CHECK(fs.restore_confirmed);
    CHECK_I(cs.src, DEYE_SRC_PLAN);                /* the plan itself ended its order */
    CHECK(!es.acting || es.act_now == EM_ACT_NORMAL);
    CHECK_I(es.deye_run_by, EM_RUN_NONE);
}

static void test_1_block_charge_retune_and_normal(void)
{
    cyc_world_reset();
    plan_one_hour_block();
    boot(b1_cycle);
}

/* ================== 2: the same, with slow and lost answers ============== */

static void b2_cycle(void)
{
    sys_boot();
    settings(EM_MODE_AUTO, false, 0, 0);
    W->rtu_answer_ms = 400;                        /* every answer takes its time */

    /* step 1, the start: the first write never reaches the inverter */
    mark();
    W->rtu_lose_writes = 1;
    run_s(10);
    look();
    CHECK(!deye_charging(2000, 80));               /* 2. not in force ...             */
    CHECK_I(cs.mode, DEYE_MODE_FORCE_CHARGE);      /* 3. ... and not reported as such */
    CHECK(!cs.confirmed);
    CHECK_I(cs.state, DEYE_ST_FAILED);
    CHECK(cs.fail_reg != 0);
    CHECK_I(cs.confirmed_w, -1);
    CHECK_I(cs.confirmed_soc, 0);
    CHECK(has(wd.detail, "NICHT best"));
    CHECK(rtu_elsewhere(0, 1) == 0);               /* 1. */
    CHECK(flash_deye_marker(DEYE_MODE_FORCE_CHARGE, 0, 1));   /* stored BEFORE the first write */
    run_s(10);
    CHECK_I(cyc_hist_src, EH_SRC_PLAN);      /* history: the plan's order, NOT confirmed */
    CHECK(cyc_hist_conf != EH_CONF_OK);
    run_s(10);                                     /* the writer comes back on its own */
    check_plan_charge(2000);
    look();
    check_byd_blocked();
    uint32_t seq = cs.seq;

    /* step 2, the retune: the write lands, its answer is lost */
    run_until(T0 + 1795);
    mark();
    W->rtu_lose_acks = 1;
    run_until(T0 + 1800 + 12);
    look();
    CHECK_I(cs.seq, seq);
    CHECK_I(cs.power_w, 5000);                     /* asked for ...                   */
    CHECK(!cs.confirmed);                          /* ... and not claimed             */
    CHECK(cs.confirmed_w != 5000);
    CHECK_I(es.deye_run_w, 5000);
    CHECK(rtu_elsewhere(0, 1) == 0);
    run_s(20);
    check_plan_charge(5000);
    CHECK_I(cs.seq, seq);

    /* step 3, the end: the first write of Normal is lost -> Normal is OWED */
    run_until(T0 + 3595);
    mark();
    W->rtu_lose_writes = 1;
    run_until(T0 + 3600 + 12);
    look();
    CHECK(!cyc_rtu_is_normal(DEYE));
    CHECK_I(cs.mode, DEYE_MODE_NORMAL);
    CHECK(cs.owed);
    CHECK_I(cs.owed_mode, DEYE_MODE_FORCE_CHARGE);
    CHECK(!cs.confirmed);
    CHECK(has(wd.line, "cknahme ausstehend"));
    CHECK_I(wd.level, CTL_WHO_ERR);
    CHECK(flash_deye_marker(DEYE_MODE_FORCE_CHARGE, 0, 1));   /* the debt survives a restart */
    CHECK(modbus_rtu_deye_target_locked());
    CHECK(rtu_elsewhere(0, 1) == 0);
    run_s(30);
    check_all_normal();
    CHECK(rtu_elsewhere(0, 1) == 0);
    CHECK(fr_elsewhere(0, 1) == 0);
}

static void test_2_first_write_of_each_step_lost(void)
{
    cyc_world_reset();
    plan_one_hour_block();
    boot(b2_cycle);
}

/* ============== 3: restart in the middle of a forced charge ============== */

/* The plan's charge is in force and confirmed; the retune to 5 kW is cut by
 * a power failure after its first register landed. */
static void b3_until_cut(void)
{
    sys_boot();
    settings(EM_MODE_AUTO, false, 0, 0);
    run_s(20);
    check_plan_charge(2000);
    W->note_i[0] = cs.seq;
    run_until(T0 + 1795);
    W->rtu_cut_after_write = cyc_rtu_wr_boot + 1;
    run_until(T0 + 1800 + 30);
    CHECK(!"the power cut did not happen");
}

/* 3a: the display stays off past the end of the block. */
static void b3a_after(void)
{
    sys_boot();
    look();
    CHECK(cs.owed);                                /* known from the first second */
    CHECK_I(cs.owed_mode, DEYE_MODE_FORCE_CHARGE);
    CHECK_I(cs.mode, DEYE_MODE_NORMAL);
    CHECK_I(cs.tgt_bus, 0); CHECK_I(cs.tgt_slave, 1);
    CHECK(!cs.target_moved);
    CHECK(modbus_rtu_deye_target_locked());
    CHECK(has(wd.line, "cknahme ausstehend"));
    CHECK(has(mq_state, "\"deye_mode\":\"Normal\""));
    CHECK(!cyc_rtu_is_normal(DEYE));               /* the inverter still charges from the grid */
    mark();
    run_s(5);
    CHECK_I(W->rtu_log_n - s_rtu_mark, 0);         /* not before the bus is up */
    run_s(20);
    CHECK(rtu_to(0, 1, 1) > 0);
    CHECK(rtu_elsewhere(0, 1) == 0);
    run_s(20);                                     /* the BYD's block is taken back by the manager */
    check_all_normal();
    CHECK(fr_elsewhere(0, 1) == 0);
    CHECK(fs.restore_confirmed);
}

static void test_3a_restart_mid_charge_normal_is_owed_and_undone(void)
{
    cyc_world_reset();
    plan_one_hour_block();
    boot(b3_until_cut);
    /* the nasty moment: 126 already says 5 kW, the current in 128 is the old one */
    CHECK_I(DEYE->reg[126], 5000);
    CHECK_I(DEYE->reg[128], 40);
    CHECK(fr_blocked());                           /* and the BYD is still blocked */
    cyc_time_pass_ms(3LL * 3600 * 1000);           /* off for three hours */
    boot(b3a_after);
}

/* 3b: while the display was down, the slave id of the control bus changed
 * (a settings import, an older firmware without the target lock). */
static void b3b_after(void)
{
    sys_boot();
    mark();
    run_s(120);
    look();
    /* 1. nothing at all went to the new address -- and nothing to the old */
    CHECK_I(rtu_to(0, 2, -1), 0);
    CHECK_I(W->rtu_log_n - s_rtu_mark, 0);
    CHECK(cyc_rtu_is_normal(OTHER));
    /* 2. the inverter that was forced still is */
    CHECK_I(DEYE->reg[126], 5000);
    CHECK_I(DEYE->reg[172], 1);
    /* 3. and everybody is told */
    CHECK(cs.owed);
    CHECK(cs.target_moved);
    CHECK_I(cs.tgt_bus, 0); CHECK_I(cs.tgt_slave, 1);
    CHECK_I(cs.owed_mode, DEYE_MODE_FORCE_CHARGE);
    CHECK(has(wd.line, "heren Ger"));              /* "Rücknahme am früheren Gerät offen" */
    CHECK_I(wd.level, CTL_WHO_ERR);
    CHECK(has(wd.detail, "Bus 0, Adresse 1"));
    CHECK(es.alert_undo);
    CHECK(has(mq_em, "\"alert_undo\":1"));
    CHECK(has(mq_state, "\"deye_mode\":\"Normal\""));
    CHECK(flash_deye_marker(DEYE_MODE_FORCE_CHARGE, 0, 1));
    /* The plan still wants its charge (the block is not over): refused, not
     * sent to id 2, and recorded as refused. */
    CHECK(es.refused);
    CHECK(!es.acting);
    CHECK_I(cyc_hist_src, EH_SRC_PLAN);
    CHECK_I(cyc_hist_conf, EH_CONF_FAILED);
    CHECK_I(es.deye_run_by, EM_RUN_NONE);
    /* FINDING: the plan offers its charge again with every 10-s round, and
     * every refusal writes its own line into the control log (deye_ctrl.c,
     * apply_clamped: "abgelehnt – Rücknahme am früheren Gerät ..."). The log
     * holds 48 lines: after eight minutes it consists of that one sentence,
     * and the two lines that explain the state -- "Neustart: Zwangsladen war
     * gespeichert" and "Rücknahme gehört zu Bus 0, Adresse 1 – eingestellt
     * ist ..." -- are gone. ctl_log.h: one line per change of STATE, never
     * per poll cycle. */
    {
        static ctl_log_entry_t le[CTL_LOG_N];
        run_s(9 * 60);
        int n = ctl_log_get(le, CTL_LOG_N), refusals = 0;
        bool why = false;
        for (int i = 0; i < n; i++) {
            if (has(le[i].text, "abgelehnt")) refusals++;
            if (has(le[i].text, "cknahme geh")) why = true;
        }
        CHECK(refusals <= 3);   /* was a FINDING, fixed */
        CHECK(why);   /* was a FINDING, fixed */
        look();
        CHECK(cs.owed && cs.target_moved);         /* the state itself has not changed */
        CHECK_I(W->rtu_log_n - s_rtu_mark, 0);
    }
    /* an MQTT order for the new device is refused too, and says so */
    cyc_mqtt_deliver(cyc_mqtt_topic("mode_cmd"), "Laden", false);
    run_s(10);
    look();
    CHECK(has(mq_state, "\"cmd_refused\":1"));
    CHECK_I(W->rtu_log_n - s_rtu_mark, 0);
    CHECK(cyc_rtu_is_normal(OTHER));

    /* The plan's block is over (so that the undo can be seen on its own),
     * then the operator puts the slave id back. */
    memset(W->plan_act, 0, sizeof(W->plan_act));
    em_mgr_request("plan");
    run_s(10);
    W->rtu_tgt_slave = 1;
    run_s(40);
    CHECK(rtu_to(0, 1, 1) > 0);
    CHECK_I(rtu_to(0, 2, -1), 0);
    check_all_normal();
    CHECK(fs.restore_confirmed);
    CHECK(!es.refused);
}

static void test_3b_restart_with_changed_slave_id_sends_nothing_elsewhere(void)
{
    cyc_world_reset();
    plan_one_hour_block();
    boot(b3_until_cut);
    W->rtu_tgt_slave = 2;                          /* changed while the display was down */
    boot(b3b_after);
}

/* 3c: the power goes in the middle of the write sequence of NORMAL, and the
 * Deye does not answer when the display comes back. */
static void b3c_until_cut(void)
{
    sys_boot();
    settings(EM_MODE_AUTO, false, 0, 0);
    run_s(20);
    check_plan_charge(2000);
    run_until(T0 + 3595);
    check_plan_charge(5000);
    W->rtu_cut_after_write = cyc_rtu_wr_boot + 1;
    run_until(T0 + 3600 + 30);
    CHECK(!"the power cut did not happen");
}

static void b3c_after(void)
{
    sys_boot();
    mark();
    run_s(130);
    look();
    /* 1. tried at its own address only (reading first; nothing lands) */
    CHECK(rtu_to(0, 1, 0) > 0);
    CHECK_I(rtu_elsewhere(0, 1), 0);
    CHECK(cyc_rtu_is_normal(OTHER));
    /* 2. the inverter is where the power cut left it */
    CHECK_I(DEYE->reg[166], 13);
    CHECK_I(DEYE->reg[172], 1);
    /* 3. owed, and said so everywhere */
    CHECK(cs.owed);
    CHECK(cs.owed_tries >= 3);
    CHECK_I(cs.owed_mode, DEYE_MODE_FORCE_CHARGE);
    CHECK(!cs.confirmed);
    CHECK(has(wd.line, "cknahme ausstehend"));
    CHECK_I(wd.level, CTL_WHO_ERR);
    CHECK(es.alert_undo);
    CHECK(has(mq_em, "\"alert_undo\":1"));
    CHECK(has(mq_state, "\"deye_mode\":\"Normal\""));
    CHECK_I(cyc_hist_conf, EH_CONF_FAILED);
    CHECK(flash_deye_marker(DEYE_MODE_FORCE_CHARGE, 0, 1));
    CHECK(modbus_rtu_deye_target_locked());

    /* the bus is back: nobody has to press anything */
    DEYE->online = true;
    run_s(75);
    CHECK(rtu_to(0, 1, 1) > 0);
    CHECK_I(rtu_elsewhere(0, 1), 0);
    check_all_normal();
    run_s(40);
    look();
    CHECK(!es.alert_undo);
    CHECK(has(mq_em, "\"alert_undo\":0"));
}

static void test_3c_power_cut_inside_normal_and_a_silent_deye(void)
{
    cyc_world_reset();
    plan_one_hour_block();
    boot(b3c_until_cut);
    /* half of Normal: the first SoC set-point is back, the grid charge is on */
    CHECK_I(DEYE->reg[166], 13);
    CHECK_I(DEYE->reg[167], 80);
    CHECK_I(DEYE->reg[172], 1);
    DEYE->online = false;
    cyc_time_pass_ms(120 * 1000);
    boot(b3c_after);
}

/* =========== 4: the BYD's one-off reserve without the Deye ============== */

static void reserve_world(void)
{
    cyc_world_reset();
    W->plan_table = false;                         /* the real optimiser, if it gets to plan */
    DEYE->online = false;                          /* the Deye does not answer */
    for (int i = 0; i < 12; i++) W->prices.total.v[i] = W->prices.energy.v[i] = 10.0f;
}

/* The three comparisons for "the BYD charges for the reserve". */
static void check_reserve_charging(void)
{
    look();
    CHECK(fr_elsewhere(0, 1) == 0);                /* 1. */
    CHECK(fr_original(1));
    CHECK(fr_charging(2000));                      /* 2. */
    CHECK_I(fs.force, FRONIUS_FORCE_CHARGE);       /* 3. */
    CHECK(fs.forcing && fs.own_active);
    CHECK_I(fs.force_src, FRONIUS_SRC_PLAN);
    CHECK_I(fs.force_w, 2000);
    CHECK_F(fs.force_soc, 80, 0.01);
    CHECK(strcmp(fs.ip, "192.168.177.33") == 0);
    CHECK(fs.base_known);
    CHECK_I(fs.base_ctl, 3); CHECK_I(fs.base_out, 2604); CHECK_I(fs.base_in, 2604);
    CHECK_I(es.rsv_state, EM_RSV_OK);
    CHECK_I(es.rsv_exec, EM_RSV_X_CHARGE);
    CHECK_I(es.byd_run_by, EM_RUN_PLAN);
    CHECK(es.rsv_stored);
    CHECK(has(wb.line, "BYD \xc2\xb7 Plan \xc2\xb7 Laden"));
    CHECK(has(wb.detail, "best") && !has(wb.detail, "NICHT"));
    CHECK(has(mq_em, "\"byd_force\":\"Laden\""));
}

static void check_reserve_held(void)
{
    look();
    CHECK(fr_elsewhere(0, 1) == 0);
    CHECK(fr_original(1));
    CHECK(fr_blocked());
    CHECK_I(FR(CYC_F_INWRTE), 2604);               /* the charge limit is the operator's again */
    CHECK_I(fs.force, FRONIUS_FORCE_OFF);
    CHECK(fs.blocked && fs.own_active);
    CHECK_I(es.rsv_exec, EM_RSV_X_HOLD);
    CHECK(es.rsv_stored);
    CHECK(has(wb.line, "Entladen gesperrt"));
    CHECK(has(mq_em, "\"byd_blocked\":1") && has(mq_em, "\"byd_force\":\"Aus\""));
}

static void b4_reserve(void)
{
    sys_boot();
    settings(EM_MODE_AUTO, true, 80, T0 + 6 * 3600);
    mark();
    run_s(30);
    check_reserve_charging();
    CHECK(fr_to(0, 1) > 0);
    CHECK(strcmp(es.err, "Deye antwortet nicht") == 0);
    CHECK(es.byd_plan_alone);
    CHECK(!es.acting);
    /* nothing was ordered from an inverter that does not answer */
    CHECK_I(cs.mode, DEYE_MODE_NORMAL);
    CHECK_I(cs.seq, 0);
    CHECK_I(rtu_writes(), 0);
    CHECK(flash_deye_marker(DEYE_MODE_NORMAL, 0, 0));

    /* the next quarter hour, the Deye still silent: the window goes on */
    uint32_t fseq = fs.force_seq;
    /* the BYD fills as 2 kW fill 10 kWh: about 0.3 % a minute */
    for (float soc = 40.0f; W->unix_now < T0 + 900 + 30; soc += 0.3f) { cyc_fr_set_soc(0, soc); run_s(60); }
    check_reserve_charging();
    CHECK_I(fs.force_seq, fseq);                   /* the same order, not a new one per replan */

    /* the BYD arrives at 80 %: the charge ends, the discharge is held */
    cyc_fr_set_soc(0, 80.0f);
    run_s(60);
    check_reserve_held();
    /* by the manager (no slot left to charge in) or by the Fronius module
     * (target reached), whichever looks first -- but it is THIS order */
    CHECK(fs.force_end[0] != '\0');
    CHECK_I(fs.force_end_seq, fseq);

    /* ... until the deadline, quarter hour after quarter hour */
    for (int h = 1; h < 6; h++) {
        run_until(T0 + h * 3600 + 20);
        look();
        CHECK(fr_blocked());
        CHECK(fs.blocked);
        CHECK_I(es.rsv_exec, EM_RSV_X_HOLD);
    }
    run_until(T0 + 6 * 3600 - 20);
    check_reserve_held();
    CHECK_I(rtu_writes(), 0);

    /* the deadline: the reserve is void, removed from the settings, and the
     * operator's own limits are back -- written and read back */
    mark();
    run_until(T0 + 6 * 3600 + 40);
    look();
    CHECK(fr_to(0, 1) > 0 && fr_elsewhere(0, 1) == 0);
    CHECK(fr_original(0));
    CHECK(fr_original(1));
    CHECK(!fs.blocked && !fs.own_active && !fs.owed && !fs.restore_needed && !fs.restore_failed);
    CHECK(fs.restore_confirmed);
    CHECK(fs.restore_ok_at >= T0 + 6 * 3600);
    CHECK(!fronius_storage_owed());
    CHECK(!es.rsv_stored);
    CHECK_I(es.rsv_exec, EM_RSV_X_NONE);
    CHECK(has(wb.line, "Normal"));
    CHECK(has(mq_em, "\"byd_blocked\":0"));
    em_cfg_t c;
    em_cfg_get(&c);
    CHECK_I(c.rsv_on, 0);
    CHECK_I(rtu_writes(), 0);
}

static void b4_after(void)
{
    sys_boot();
    em_cfg_t c;
    em_cfg_get(&c);
    CHECK_I(c.rsv_on, 0);                          /* removed in the flash as well */
    CHECK_I(c.mode, EM_MODE_AUTO);
    mark();
    run_s(60);
    look();
    CHECK_I(W->fr_log_n - s_fr_mark, 0);           /* nothing left to take back */
    CHECK(fr_original(0));
    CHECK(!fs.owed);
}

static void test_4_byd_reserve_while_the_deye_is_silent(void)
{
    reserve_world();
    boot(b4_reserve);
    boot(b4_after);
}

/* ============ 5: restart while the BYD intervention is open ============= */

/* 5a: power cut in the middle of the write sequence that starts the charge. */
static void b5a_until_cut(void)
{
    sys_boot();
    settings(EM_MODE_AUTO, true, 80, T0 + 6 * 3600);
    W->fr_cut_after_write = 2;                     /* the revert timer and the first of the two rates */
    run_s(60);
    CHECK(!"the power cut did not happen");
}

static void b5a_after(void)
{
    sys_boot();
    look();
    CHECK(fs.owed && fs.restore_needed);           /* from the first second */
    CHECK(!fs.restore_confirmed);
    CHECK(!fronius_storage_rollback_safe() || fronius_storage_owed());
    mark();
    run_s(60);
    look();
    /* 1. at the same device: the one named in the flash, not the first of the list */
    CHECK(fr_to(0, 1) > 0);
    CHECK_I(fr_elsewhere(0, 1), 0);
    CHECK(strcmp(fs.ip, "192.168.177.33") == 0);
    /* 2. the operator's own values, not defaults */
    CHECK(fr_original(0));
    CHECK(fr_original(1));
    /* 3. */
    CHECK(fs.restore_confirmed && !fs.owed && !fs.restore_needed && !fs.restore_failed);
    CHECK(!fs.forcing && !fs.blocked);
    CHECK_I(fs.force, FRONIUS_FORCE_OFF);          /* a forced mode is never resumed */
    CHECK(!fronius_storage_owed());
    CHECK(has(wb.line, "Normal"));
    CHECK(!es.alert_undo);
    CHECK(!es.rsv_stored);                         /* the deadline passed while it was off */
}

static void test_5a_restart_mid_byd_order_restores_at_the_same_device(void)
{
    reserve_world();
    boot(b5a_until_cut);
    /* half a forced charge: the charge rate is in, the discharge rate and
     * the enable bits are still the operator's */
    CHECK_I((int16_t)FR(CYC_F_INWRTE), fr_pct(2000));
    CHECK_I(FR(CYC_F_OUTWRTE), 2604);
    CHECK(!fr_original(0));
    CHECK(fr_original(1));
    /* While it is off: the deadline passes, and a second Fronius is put in
     * FRONT of the first in the device list. */
    cyc_time_pass_ms(7LL * 3600 * 1000);
    W->tcp_list[1] = W->tcp_list[0];
    mb_dev_cfg_t *d = &W->tcp_list[0];
    snprintf(d->ip, sizeof(d->ip), "%s", W->fr[1].ip);
    d->slave = W->fr[1].unit;
    W->tcp_list_n = 2;
    boot(b5a_after);
}

/* 5b: power cut while the discharge block for the reserve stands; the
 * reserve is still wanted after the restart. */
static void b5b_until_cut(void)
{
    sys_boot();
    settings(EM_MODE_AUTO, true, 80, T0 + 6 * 3600);
    run_s(30);
    check_reserve_charging();
    cyc_fr_set_soc(0, 80.0f);
    run_s(60);
    check_reserve_held();
}

static void b5b_after(void)
{
    sys_boot();
    look();
    CHECK(fs.owed);
    mark();
    run_s(60);
    /* wanted again: the block stands at the same device ... */
    check_reserve_held();
    CHECK_I(fr_elsewhere(0, 1), 0);
    /* ... and the values to put back are still the operator's, not our own
     * block read back as "the original" */
    CHECK(fs.base_known);
    CHECK_I(fs.base_ctl, 3); CHECK_I(fs.base_out, 2604);
    run_until(T0 + 6 * 3600 + 40);
    look();
    CHECK(fr_original(0));
    CHECK(fr_original(1));
    CHECK(fs.restore_confirmed && !fs.owed && !fs.blocked);
    CHECK_I(fr_elsewhere(0, 1), 0);
    CHECK(has(wb.line, "Normal"));
}

static void test_5b_restart_under_the_reserve_block_keeps_the_originals(void)
{
    reserve_world();
    boot(b5b_until_cut);
    CHECK(fr_blocked());                           /* this Fronius has no revert timer: it stays */
    cyc_time_pass_ms(600 * 1000);
    boot(b5b_after);
}

/* ========= 6: the BYD's SoC is lost during a forced discharge =========== */

static void b6_discharge(void)
{
    sys_boot();
    settings(EM_MODE_AUTO, false, 0, 0);
    memset(W->plan_act, 0, sizeof(W->plan_act));
    run_s(20);
    mark();
    /* the operator, through Home Assistant: 1.5 kW down to 20 % for an hour */
    char t[96];
    snprintf(t, sizeof(t), "%s/byd_force_w/set", cyc_mqtt_topic("em_cmd"));   cyc_mqtt_deliver(t, "1500", false);
    snprintf(t, sizeof(t), "%s/byd_force_soc/set", cyc_mqtt_topic("em_cmd")); cyc_mqtt_deliver(t, "20", false);
    snprintf(t, sizeof(t), "%s/byd_force_min/set", cyc_mqtt_topic("em_cmd")); cyc_mqtt_deliver(t, "60", false);
    snprintf(t, sizeof(t), "%s/byd_force/set", cyc_mqtt_topic("em_cmd"));     cyc_mqtt_deliver(t, "Entladen", false);
    run_s(20);
    look();
    CHECK(fr_to(0, 1) > 0 && fr_elsewhere(0, 1) == 0);         /* 1. */
    CHECK(fr_discharging(1500));                                /* 2. */
    CHECK_I(fs.force, FRONIUS_FORCE_DISCHARGE);                 /* 3. */
    CHECK(fs.forcing);
    CHECK_I(fs.force_src, FRONIUS_SRC_MQTT);
    CHECK(fs.soc_valid && !fs.force_soc_lost);
    CHECK(has(wb.line, "MQTT") && has(wb.line, "Entladen"));
    CHECK(has(mq_em, "\"byd_force\":\"Entladen\""));
    CHECK(has(mq_state, "\"cmd_refused\":0"));
    uint32_t seq = fs.force_seq;

    /* the measurement goes away: the datalogger answers, the SoC is "not implemented" */
    int64_t lost_at = W->unix_now;
    cyc_fr_set_soc(0, NAN);
    mark();
    run_s(60);
    look();
    CHECK_I(fs.force, FRONIUS_FORCE_DISCHARGE);    /* ridden out for now ... */
    CHECK_I(fs.force_seq, seq);
    CHECK(fs.force_soc_lost);
    CHECK(!fs.soc_valid);
    CHECK(fs.force_soc_until > lost_at && fs.force_soc_until <= lost_at + 120 + 30);
    CHECK(has(fs.force_note, "Ladestand nicht messbar"));
    CHECK(fr_discharging(1500));
    CHECK_I(W->fr_log_n - s_fr_mark, 0);           /* ... held untouched, not rewritten */

    /* after the grace period: ended, and the operator's limits are back */
    run_until(lost_at + 120 + 45);
    look();
    CHECK_I(fs.force, FRONIUS_FORCE_OFF);
    CHECK_I(fs.force_end_seq, seq);
    CHECK(has(fs.force_end, "Ladestand nicht messbar"));
    CHECK(fr_original(0));
    CHECK(fr_original(1));
    CHECK(fr_to(0, 1) > 0 && fr_elsewhere(0, 1) == 0);
    CHECK(fs.restore_confirmed && !fs.owed && !fs.restore_needed && !fs.forcing);
    CHECK(!fs.force_soc_lost);
    CHECK(has(wb.line, "Normal"));
    CHECK(has(mq_em, "\"byd_force\":\"Aus\""));
    CHECK(has(mq_em, "Ladestand nicht messbar"));
    CHECK(!fronius_storage_owed());
    /* the Deye had no part in it */
    CHECK_I(rtu_writes(), 0);
}

static void test_6_byd_soc_lost_ends_the_discharge_and_restores(void)
{
    cyc_world_reset();
    boot(b6_discharge);
}

/* ======== 7: an old or retained stop does not end a newer order ========= */

static void b7_stops(void)
{
    sys_boot();
    settings(EM_MODE_AUTO, true, 80, T0 + 6 * 3600);
    for (int i = 0; i < 12; i++) W->prices.total.v[i] = W->prices.energy.v[i] = 10.0f;
    W->price_rev++;
    run_s(30);
    /* the plan charges the Deye AND the BYD (reserve) */
    check_plan_charge(2000);
    look();
    CHECK(fr_charging(2000));
    CHECK_I(fs.force_src, FRONIUS_SRC_PLAN);
    uint32_t dseq = cs.seq, bseq = fs.force_seq;

    /* The broker replays what it has retained, as after every reconnect:
     * three stops from some time ago. */
    char t[96];
    mark();
    cyc_mqtt_deliver(cyc_mqtt_topic("mode_cmd"), "Normal", true);
    snprintf(t, sizeof(t), "%s/deye_force/set", cyc_mqtt_topic("em_cmd")); cyc_mqtt_deliver(t, "Aus", true);
    snprintf(t, sizeof(t), "%s/byd_force/set", cyc_mqtt_topic("em_cmd"));  cyc_mqtt_deliver(t, "Aus", true);
    snprintf(t, sizeof(t), "%s/mode/set", cyc_mqtt_topic("em_cmd"));       cyc_mqtt_deliver(t, "Aus", true);
    run_s(30);
    check_plan_charge(2000);
    CHECK_I(cs.seq, dseq);
    CHECK_I(rtu_writes(), 0);
    CHECK(fr_charging(2000));
    CHECK_I(fs.force_seq, bseq);
    CHECK_I(fs.force, FRONIUS_FORCE_CHARGE);
    CHECK_I(W->fr_log_n - s_fr_mark, 0);
    CHECK_I(es.mode, EM_MODE_AUTO);

    /* An order by its number: a timed MQTT charge (A), replaced at the
     * display by a discharge (B). A's end -- its time running out, a stop by
     * A's number -- must not end B. */
    snprintf(t, sizeof(t), "%s/deye_force_min/set", cyc_mqtt_topic("em_cmd")); cyc_mqtt_deliver(t, "5", false);
    snprintf(t, sizeof(t), "%s/deye_force_w/set", cyc_mqtt_topic("em_cmd"));   cyc_mqtt_deliver(t, "3000", false);
    snprintf(t, sizeof(t), "%s/deye_force_soc/set", cyc_mqtt_topic("em_cmd")); cyc_mqtt_deliver(t, "90", false);
    snprintf(t, sizeof(t), "%s/deye_force/set", cyc_mqtt_topic("em_cmd"));     cyc_mqtt_deliver(t, "Laden", false);
    run_s(20);
    look();
    CHECK_I(cs.src, DEYE_SRC_MQTT);
    CHECK_I(cs.state, DEYE_ST_CONFIRMED);
    CHECK(deye_charging(3000, 90));
    CHECK_I(df.mode, DEYE_FORCE_CHARGE);
    CHECK(es.paused);                              /* the plan keeps its hands off */
    CHECK(has(mq_em, "\"deye_force\":\"Laden\""));
    uint32_t a = cs.seq;
    CHECK(a != dseq);

    CHECK(deye_ctrl_apply(DEYE_MODE_FORCE_DISCHARGE, 3000) == ESP_OK);     /* B, at the display */
    run_s(20);
    look();
    uint32_t b = cs.seq;
    CHECK(b != a);
    CHECK_I(cs.src, DEYE_SRC_DISPLAY);
    CHECK_I(cs.state, DEYE_ST_CONFIRMED);
    CHECK_I(DEYE->reg[142], 3); CHECK_I(DEYE->reg[143], 3000);
    CHECK_I(DEYE->reg[172], 0);                    /* the charge is proven ended */
    CHECK_I(df.mode, DEYE_FORCE_OFF);              /* A's session is over, without a write */
    CHECK(deye_ctrl_release(a, DEYE_SRC_MQTT) == ESP_ERR_INVALID_STATE);
    cyc_mqtt_deliver(cyc_mqtt_topic("mode_cmd"), "Normal", true);          /* retained: not MQTT's order */
    snprintf(t, sizeof(t), "%s/deye_force/set", cyc_mqtt_topic("em_cmd")); cyc_mqtt_deliver(t, "Aus", false);
    mark();
    run_s(6 * 60);                                 /* past A's five minutes */
    look();
    CHECK_I(cs.seq, b);
    CHECK_I(cs.mode, DEYE_MODE_FORCE_DISCHARGE);
    CHECK_I(cs.state, DEYE_ST_CONFIRMED);
    CHECK_I(DEYE->reg[142], 3); CHECK_I(DEYE->reg[143], 3000);
    CHECK_I(rtu_writes(), 0);
    CHECK(rtu_elsewhere(0, 1) == 0);
    CHECK(has(wd.line, "Display") && has(wd.line, "Entladen"));
    CHECK(has(mq_state, "\"deye_mode\":\"Entladen\""));

    /* The BYD the same way: the plan's order (bseq) is replaced by the
     * operator's; a stop by the old number ends nothing. */
    uint32_t nseq = 0;
    CHECK(fronius_storage_force_start(FRONIUS_FORCE_CHARGE, 1000, 30, 90, W->unix_now, FRONIUS_SRC_WEB, &nseq) == ESP_OK);
    CHECK(nseq != bseq);
    CHECK(!fronius_storage_force_release(bseq, "alt"));
    run_s(30);
    look();
    CHECK_I(fs.force_seq, nseq);
    CHECK_I(fs.force_src, FRONIUS_SRC_WEB);
    CHECK(fr_charging(1000));
    CHECK(fs.forcing);
    CHECK(has(wb.line, "Web"));
    CHECK_I(es.byd_run_by, EM_RUN_NONE);           /* the manager does not call it its own */
    CHECK(fr_elsewhere(0, 1) == 0);

    /* and a stop that IS current does end it: a fresh "Normal" from MQTT */
    cyc_mqtt_deliver(cyc_mqtt_topic("mode_cmd"), "Normal", false);
    run_s(20);
    look();
    CHECK_I(cs.mode, DEYE_MODE_NORMAL);
    CHECK_I(cs.src, DEYE_SRC_MQTT);
    CHECK_I(cs.state, DEYE_ST_CONFIRMED);
    CHECK(cyc_rtu_is_normal(DEYE));
    CHECK(cyc_rtu_is_normal(OTHER));
}

static void test_7_old_and_retained_stops_end_nothing_newer(void)
{
    cyc_world_reset();
    plan_one_hour_block();
    boot(b7_stops);
}

/* ================== 8: the settings store is unreadable ================= */

/* A healthy run leaves: mode AUTO, a reserve, the plan's charge in the Deye
 * and the BYD's charge in the Fronius -- then the power goes. */
static void b8_before(void)
{
    sys_boot();
    settings(EM_MODE_AUTO, true, 80, T0 + 6 * 3600);
    for (int i = 0; i < 12; i++) W->prices.total.v[i] = W->prices.energy.v[i] = 10.0f;
    W->price_rev++;
    run_s(30);
    check_plan_charge(2000);
    look();
    CHECK(fr_charging(2000));
}

static void b8_degraded(void)
{
    sys_boot();
    CHECK(nvs_store_degraded());
    mark();
    run_s(120);
    look();
    /* 1. no request of any kind left the display on its own */
    CHECK_I(W->rtu_log_n - s_rtu_mark, 0);
    CHECK_I(W->fr_log_n - s_fr_mark, 0);
    /* 2. both inverters as they were left */
    CHECK(deye_charging(2000, 80));
    CHECK(fr_charging(2000));
    CHECK(cyc_rtu_is_normal(OTHER));
    CHECK(fr_original(1));
    /* 3. nothing is claimed, and the operator is told why */
    CHECK(!es.acting);
    CHECK_I(es.deye_run_by, EM_RUN_NONE);
    CHECK_I(es.byd_run_by, EM_RUN_NONE);
    CHECK(es.problem);
    CHECK(has(es.problems, "Einstellungsspeicher nicht lesbar"));
    CHECK(has(mq_em, "\"problem\":1") && has(mq_em, "Einstellungsspeicher nicht lesbar"));
    CHECK_I(cs.mode, DEYE_MODE_NORMAL);
    CHECK(!cs.confirmed);                          /* "Normal" is a default here, not a fact */
    /* FINDING: "Wer regelt gerade?" does not know the degraded store. Both
     * batteries read "Normal ... regelt selbst" at info level while a forced
     * charge of ours is still in each inverter and nobody can know or undo
     * it; only the energy manager's problems line says so. (The review
     * marks its NVS point as done with "Offen: Hinweis auf dem
     * Hauptbildschirm" -- this is that gap, seen from the status.) */
    CHECK(wd.level != CTL_WHO_INFO || !has(wd.detail, "regelt selbst"));   /* was a FINDING, fixed */
    CHECK(wb.level != CTL_WHO_INFO || !has(wb.detail, "regelt selbst"));   /* was a FINDING, fixed */

    /* Switching to automatic does not change that: either it is refused, or
     * the manager still gives no order. */
    char err[100] = "";
    esp_err_t e = em_mgr_set_mode(EM_MODE_AUTO, err, sizeof(err));
    run_s(60);
    look();
    CHECK(e != ESP_OK || !es.acting);
    CHECK_I(W->rtu_log_n - s_rtu_mark, 0);
    CHECK_I(W->fr_log_n - s_fr_mark, 0);
    CHECK_I(es.deye_run_by, EM_RUN_NONE);

    /* A forced mode by hand cannot be remembered and is refused ... */
    CHECK(deye_ctrl_apply(DEYE_MODE_FORCE_DISCHARGE, 3000) != ESP_OK);
    cyc_mqtt_deliver(cyc_mqtt_topic("mode_cmd"), "Entladen", false);
    run_s(10);
    look();
    CHECK(has(mq_state, "\"cmd_refused\":1"));
    CHECK_I(rtu_writes(), 0);
    CHECK_I(cs.mode, DEYE_MODE_NORMAL);
    /* ... Normal by hand is the way out, goes to the configured device and is confirmed */
    CHECK(deye_ctrl_apply(DEYE_MODE_NORMAL, 3000) == ESP_OK);
    run_s(10);
    look();
    CHECK(rtu_to(0, 1, 1) > 0);
    CHECK(rtu_elsewhere(0, 1) == 0);
    CHECK(cyc_rtu_is_normal(DEYE));
    CHECK_I(cs.state, DEYE_ST_CONFIRMED);
    CHECK_I(W->fr_log_n - s_fr_mark, 0);
}

/* The store is readable again (the firmware it belongs to is back): what was
 * kept is acted on. */
static void b8_healthy_again(void)
{
    sys_boot();
    CHECK(!nvs_store_degraded());
    look();
    CHECK(fs.owed);                                /* the Fronius record was kept */
    em_cfg_t c;
    em_cfg_get(&c);
    CHECK_I(c.mode, EM_MODE_AUTO);                 /* and so were the settings */
    memset(W->plan_act, 0, sizeof(W->plan_act));   /* nothing to charge any more */
    mark();
    run_s(60);
    check_all_normal();
    CHECK(fr_to(0, 1) > 0 && fr_elsewhere(0, 1) == 0);
    CHECK(rtu_elsewhere(0, 1) == 0);
    CHECK(fs.restore_confirmed);
}

static void test_8_degraded_store_gives_no_automatic_order(void)
{
    cyc_world_reset();
    plan_one_hour_block();
    boot(b8_before);
    W->nvs_init_rc = ESP_ERR_NVS_NEW_VERSION_FOUND;
    cyc_time_pass_ms(60 * 1000);
    boot(b8_degraded);
    W->nvs_init_rc = ESP_OK;
    cyc_time_pass_ms(7LL * 3600 * 1000);           /* past the reserve's deadline */
    boot(b8_healthy_again);
}

/* ===== 9: the control target is changed while a request is on its way ===== */

/* The review's "next test": a device change during a running request. A web
 * order (deye_force -> deye_ctrl_apply_timed) is being written and the answer
 * to its first register write is slow (2.5 s). While it is on its way the
 * operator saves another control target, through the path the firmware has
 * for it (modbus_rtu_set_cfg): another slave id, another bus, the master
 * removed. Then the same while the Normal that ends the order is written.
 * Compared: where each request went (and that the target was locked when it
 * went), what the inverters hold, deye_ctrl's last confirmed state, and what
 * history records for the quarter hour. */

static int                s9_fired;
static esp_err_t          s9_rc[3];
static deye_ctrl_status_t s9_cs;

static bool b9_mid_retarget(const cyc_rtu_acc_t *a)
{
    if (!a->write) return false;                   /* the first WRITE of the round */
    deye_ctrl_get_status(&s9_cs);                  /* what web and MQTT show meanwhile */
    s9_rc[0] = cyc_rtu_set_cfg(0, 2);              /* the slave id of the second inverter */
    s9_rc[1] = cyc_rtu_set_cfg(1, 1);              /* another bus */
    s9_rc[2] = cyc_rtu_set_cfg(-1, 0);             /* no master any more */
    s9_fired++;
    return true;
}

static void b9_retarget_mid_request(void)
{
    sys_boot();
    settings(EM_MODE_AUTO, false, 0, 0);           /* the plan (all Normal) keeps out of a person's order */
    run_s(20);
    look();
    CHECK_I(cs.mode, DEYE_MODE_NORMAL);

    /* the web page: discharge 3 kW for an hour, down to 20 % */
    W->rtu_mid_ms = 2500;
    cyc_rtu_mid = b9_mid_retarget;
    mark();
    CHECK(deye_force_set(DEYE_FORCE_DISCHARGE, 3000, 60, 20, W->unix_now) == ESP_OK);
    uint32_t seq = deye_ctrl_get_seq();
    look();
    CHECK_I(df.seq, seq);                          /* the session took it over in the placing step */
    CHECK_I(df.bus, 0); CHECK_I(df.slave, 1);
    CHECK_I(cs.src, DEYE_SRC_WEB);
    CHECK_I(cs.floor_soc, 20);
    CHECK(cs.pending && !cs.confirmed);
    CHECK(modbus_rtu_deye_target_locked());        /* locked when it was placed, not when written */
    run_s(10);

    /* the three changes came while the answer was on its way -- and were refused */
    CHECK_I(s9_fired, 1);
    CHECK_I(s9_rc[0], ESP_ERR_INVALID_STATE);
    CHECK_I(s9_rc[1], ESP_ERR_INVALID_STATE);
    CHECK_I(s9_rc[2], ESP_ERR_INVALID_STATE);
    CHECK_I(W->rtu_tgt_bus, 0); CHECK_I(W->rtu_tgt_slave, 1);
    /* meanwhile nothing was claimed: on the bus, nothing confirmed yet */
    CHECK_I(s9_cs.seq, seq);
    CHECK_I(s9_cs.state, DEYE_ST_WRITING);
    CHECK(!s9_cs.confirmed);
    CHECK_I(s9_cs.confirmed_w, -1);
    look();
    /* 1. every request at the device of the order, each with the target locked */
    CHECK(rtu_to(0, 1, 1) > 0);
    CHECK_I(rtu_elsewhere(0, 1), 0);
    CHECK_I(rtu_to(0, 2, -1), 0);
    CHECK_I(rtu_unlocked(), 0);
    CHECK_I(rtu_late(), 0);
    /* 2. */
    CHECK_I(DEYE->reg[142], 3); CHECK_I(DEYE->reg[143], 3000);
    CHECK(cyc_rtu_is_normal(OTHER));
    /* 3. */
    CHECK_I(cs.seq, seq);
    CHECK_I(cs.state, DEYE_ST_CONFIRMED);
    CHECK_I(cs.confirmed_w, 3000);
    CHECK_I(cs.tgt_bus, 0); CHECK_I(cs.tgt_slave, 1);
    CHECK_I(cs.floor_soc, 20);
    CHECK(!cs.target_moved && !cs.owed && !cs.unchecked);
    CHECK_I(df.mode, DEYE_FORCE_DISCHARGE);
    CHECK_I(df.seq, seq);
    CHECK(has(wd.line, "Web") && has(wd.line, "Entladen"));
    CHECK(has(mq_state, "\"deye_mode\":\"Entladen\""));
    CHECK(flash_deye_marker(DEYE_MODE_FORCE_DISCHARGE, 0, 1));

    /* the quarter hour is recorded as the web's order, confirmed -- never as
     * failed, although the target "changed" three times in it */
    run_until(T0 + 900 + 5);
    uint8_t hs, hc;
    hist_top(0, &hs, &hc);
    CHECK_I(hs, EH_SRC_WEB);
    CHECK_I(hc, EH_CONF_OK);
    CHECK_I(hist_conf_n(0, EH_CONF_FAILED), 0);
    CHECK(hist_n(1, EH_SRC_WEB, EH_CONF_OK) > 0);

    /* The web page stops it. The answer to the first write of Normal is slow
     * too, and the operator tries again: the Normal round has the target
     * locked for itself (normal_gate) -- refused once more. */
    s9_fired = 0;
    cyc_rtu_mid = b9_mid_retarget;
    mark();
    CHECK(deye_force_set(DEYE_FORCE_OFF, 0, 0, 0, W->unix_now) == ESP_OK);
    run_s(10);
    CHECK_I(s9_fired, 1);
    CHECK_I(s9_rc[0], ESP_ERR_INVALID_STATE);
    CHECK_I(s9_rc[1], ESP_ERR_INVALID_STATE);
    CHECK_I(s9_rc[2], ESP_ERR_INVALID_STATE);
    CHECK(s9_cs.seq != seq);                       /* Normal's own number ... */
    CHECK_I(s9_cs.mode, DEYE_MODE_NORMAL);
    CHECK(!s9_cs.confirmed);                       /* ... not yet confirmed */
    look();
    CHECK(rtu_to(0, 1, 1) > 0);
    CHECK_I(rtu_elsewhere(0, 1), 0);
    CHECK_I(rtu_unlocked(), 0);
    CHECK_I(rtu_late(), 0);
    CHECK(cyc_rtu_is_normal(DEYE));
    CHECK(cyc_rtu_is_normal(OTHER));
    CHECK_I(cs.mode, DEYE_MODE_NORMAL);
    CHECK_I(cs.src, DEYE_SRC_WEB);
    CHECK_I(cs.state, DEYE_ST_CONFIRMED);
    CHECK(!cs.owed && !cs.unchecked && !cs.target_moved);
    CHECK_I(cs.nb_bus, 0); CHECK_I(cs.nb_slave, 1);   /* the Normal was bound to the order's device */
    CHECK_I(df.mode, DEYE_FORCE_OFF);
    CHECK(has(df.end, "von Hand"));
    CHECK(flash_deye_marker(DEYE_MODE_NORMAL, 0, 0));
    CHECK(!modbus_rtu_deye_target_locked());       /* nothing of ours left: free again */

    /* Now the change goes through -- and nothing follows it to the new device:
     * not the order, not its Normal, not a retry. */
    CHECK(cyc_rtu_set_cfg(0, 2) == ESP_OK);
    mark();
    run_s(120);
    look();
    CHECK_I(W->rtu_log_n - s_rtu_mark, 0);
    CHECK(cyc_rtu_is_normal(OTHER));
    CHECK_I(cs.mode, DEYE_MODE_NORMAL);
    CHECK(!cs.owed);
    CHECK_I(cs.unchecked, DEYE_UNCHK_NONE);        /* confirmed before the change: nothing to judge */
    CHECK(!modbus_rtu_deye_target_locked());
}

static void test_9_target_change_while_a_web_order_is_on_the_bus(void)
{
    cyc_world_reset();
    boot(b9_retarget_mid_request);
}

/* ===== 10: web and MQTT order at once, the answer still on its way (F05) ===== */

static uint32_t           s10_web, s10_web2, s10_classic;
static esp_err_t          s10_rel, s10_rc;
static deye_force_t       s10_df;
static deye_ctrl_status_t s10_cs;

static void mqtt_em(const char *key, const char *val, bool retained)
{
    char t[96];
    snprintf(t, sizeof(t), "%s/%s/set", cyc_mqtt_topic("em_cmd"), key);
    cyc_mqtt_deliver(t, val, retained);
}

/* While the answer to the web order's first write is on its way -- before
 * its first read-back -- Home Assistant sends a timed discharge of its own. */
static bool b10_mid_mqtt(const cyc_rtu_acc_t *a)
{
    if (!a->write) return false;
    mqtt_em("deye_force_w", "2000", false);
    mqtt_em("deye_force_soc", "30", false);
    mqtt_em("deye_force_min", "30", false);
    mqtt_em("deye_force", "Entladen", false);
    deye_ctrl_get_status(&s10_cs);
    deye_force_get(&s10_df);
    s10_rel = deye_ctrl_release(s10_web, DEYE_SRC_WEB);   /* the loser's stop, by its number */
    return true;
}

/* While the answer to the classic MQTT select's first write is on its way,
 * the web page places a timed discharge. */
static bool b10_mid_web(const cyc_rtu_acc_t *a)
{
    if (!a->write) return false;
    s10_rc = deye_force_set(DEYE_FORCE_DISCHARGE, 1500, 30, 20, W->unix_now);
    s10_web2 = deye_ctrl_get_seq();
    return true;
}

static void b10_concurrent(void)
{
    sys_boot();
    settings(EM_MODE_AUTO, false, 0, 0);
    run_s(20);
    int k0 = (int)((W->unix_now - T0) / 900);

    /* --- A: web first, MQTT arrives during the slow answer --- */
    W->rtu_mid_ms = 2500;
    cyc_rtu_mid = b10_mid_mqtt;
    mark();
    CHECK(deye_force_set(DEYE_FORCE_DISCHARGE, 3000, 60, 20, W->unix_now) == ESP_OK);
    s10_web = deye_ctrl_get_seq();
    run_s(10);
    /* in the hook: the MQTT order was placed and owns the session at once */
    CHECK(s10_cs.seq != s10_web);
    CHECK_I(s10_cs.src, DEYE_SRC_MQTT);
    CHECK_I(s10_cs.floor_soc, 30);                 /* the owner's floor, not the web's 20 */
    CHECK_I(s10_df.seq, s10_cs.seq);
    CHECK_I(s10_df.src, DEYE_SRC_MQTT);
    CHECK_I(s10_df.soc, 30);
    CHECK_I(s10_rel, ESP_ERR_INVALID_STATE);       /* the web's number ends nothing any more */
    look();
    uint32_t mq = cs.seq;
    CHECK_I(mq, s10_cs.seq);
    /* 1. the bus: one device, locked, and the LAST word on 143 is the owner's */
    CHECK_I(rtu_elsewhere(0, 1), 0);
    CHECK_I(rtu_unlocked(), 0);
    CHECK_I(rtu_last_val(143), 2000);
    CHECK(cyc_rtu_is_normal(OTHER));
    /* 2. */
    CHECK_I(DEYE->reg[142], 3); CHECK_I(DEYE->reg[143], 2000);
    /* 3. confirmed for the owner -- the web round that ended after the
     *    takeover did not book its result on the MQTT order */
    CHECK_I(cs.src, DEYE_SRC_MQTT);
    CHECK_I(cs.state, DEYE_ST_CONFIRMED);
    CHECK_I(cs.confirmed_w, 2000);
    CHECK_I(cs.power_w, 2000);
    CHECK_I(cs.floor_soc, 30);
    CHECK_I(df.seq, mq);
    CHECK_I(df.src, DEYE_SRC_MQTT);
    CHECK_I(df.mode, DEYE_FORCE_DISCHARGE);
    CHECK(df.active);
    CHECK_I(deye_ctrl_end_reason(s10_web), DEYE_END_NONE);   /* replaced, not ended by the writer */
    CHECK(has(wd.line, "MQTT"));
    CHECK(has(mq_em, "\"deye_force\":\"Entladen\""));
    CHECK(has(mq_state, "\"cmd_refused\":0"));
    CHECK(flash_deye_marker(DEYE_MODE_FORCE_DISCHARGE, 0, 1));

    /* stale stops: the loser's number, a retained classic "Normal" and a
     * retained timed "Aus" -- none of them ends the owner */
    mark();
    CHECK(deye_ctrl_release(s10_web, DEYE_SRC_WEB) == ESP_ERR_INVALID_STATE);
    cyc_mqtt_deliver(cyc_mqtt_topic("mode_cmd"), "Normal", true);
    mqtt_em("deye_force", "Aus", true);
    run_s(30);
    look();
    CHECK_I(cs.seq, mq);
    CHECK_I(cs.mode, DEYE_MODE_FORCE_DISCHARGE);
    CHECK_I(df.seq, mq);
    CHECK_I(rtu_writes(), 0);

    /* the floor that is watched is the owner's: 35 % ends nothing (floors 20
     * and 30), 25 % ends the MQTT order (30) -- the web's 20 would not have */
    DEYE->soc = 35.0f;
    run_s(30);
    look();
    CHECK_I(cs.seq, mq);
    CHECK_I(cs.mode, DEYE_MODE_FORCE_DISCHARGE);
    DEYE->soc = 25.0f;
    mark();
    run_s(30);
    look();
    CHECK_I(cs.mode, DEYE_MODE_NORMAL);
    CHECK_I(cs.state, DEYE_ST_CONFIRMED);
    CHECK(cyc_rtu_is_normal(DEYE));
    CHECK(cyc_rtu_is_normal(OTHER));
    CHECK_I(rtu_elsewhere(0, 1), 0);
    CHECK_I(df.mode, DEYE_FORCE_OFF);
    CHECK(has(df.end, "Ziel-SoC erreicht"));
    /* whoever saw it first -- the writer (F03) or the session -- it was the owner's */
    CHECK(deye_ctrl_end_reason(mq) == DEYE_END_FLOOR || cs.src == DEYE_SRC_MQTT);
    CHECK_I(deye_ctrl_end_reason(s10_web), DEYE_END_NONE);
    /* history: the loser was never booked as confirmed */
    int k1 = (int)((W->unix_now - T0) / 900);
    for (int k = k0; k <= k1; k++) CHECK_I(hist_n(k, EH_SRC_WEB, EH_CONF_OK), 0);
    CHECK(hist_n(k0, EH_SRC_MQTT, EH_CONF_OK) > 0);

    /* --- B: the classic select first, the web page during its slow answer --- */
    cyc_rtu_mid = b10_mid_web;
    mark();
    cyc_mqtt_deliver(cyc_mqtt_topic("mode_cmd"), "Entladen", false);
    s10_classic = deye_ctrl_get_seq();
    CHECK_I(deye_ctrl_get_source(), DEYE_SRC_MQTT);
    run_s(10);
    CHECK_I(s10_rc, ESP_OK);
    CHECK(s10_web2 != s10_classic);
    look();
    CHECK_I(cs.seq, s10_web2);
    CHECK_I(cs.src, DEYE_SRC_WEB);
    CHECK_I(cs.state, DEYE_ST_CONFIRMED);
    CHECK_I(cs.confirmed_w, 1500);
    CHECK_I(cs.floor_soc, 20);
    CHECK_I(DEYE->reg[143], 1500);
    CHECK_I(rtu_last_val(143), 1500);
    CHECK_I(rtu_elsewhere(0, 1), 0);
    CHECK_I(rtu_unlocked(), 0);
    CHECK_I(df.seq, s10_web2);
    CHECK_I(df.src, DEYE_SRC_WEB);
    /* F15: the select's retained "Normal" ends only the select's own order --
     * that one is gone, the web's runs on */
    mark();
    cyc_mqtt_deliver(cyc_mqtt_topic("mode_cmd"), "Normal", true);
    run_s(30);
    look();
    CHECK_I(cs.seq, s10_web2);
    CHECK_I(cs.mode, DEYE_MODE_FORCE_DISCHARGE);
    CHECK_I(df.seq, s10_web2);
    CHECK_I(rtu_writes(), 0);
    CHECK(has(mq_state, "\"deye_mode\":\"Entladen\""));
    /* and the web page's own stop does end it */
    CHECK(deye_force_set(DEYE_FORCE_OFF, 0, 0, 0, W->unix_now) == ESP_OK);
    run_s(20);
    look();
    CHECK_I(cs.mode, DEYE_MODE_NORMAL);
    CHECK_I(cs.state, DEYE_ST_CONFIRMED);
    CHECK(cyc_rtu_is_normal(DEYE));
    CHECK(flash_deye_marker(DEYE_MODE_NORMAL, 0, 0));
}

static void test_10_web_and_mqtt_order_during_a_slow_answer(void)
{
    cyc_world_reset();
    boot(b10_concurrent);
}

/* ===== 11: the target changes between the quick look and the lock (F05) ===== */

/* deye_force looks at the SoC (of A), then deye_ctrl picks and locks the
 * target. A change that lands in between must not join A's measurement to an
 * order for B. modbus_rtu forgets the SoC with every change of the bus
 * configuration, and deye_ctrl checks the floor against the SoC of the device
 * it has just locked. */
static esp_err_t s11_rc;
static void b11_retarget(void) { s11_rc = cyc_rtu_set_cfg(0, 2); }

static void b11_between(void)
{
    sys_boot();
    settings(EM_MODE_AUTO, false, 0, 0);
    DEYE->soc = 80.0f;                             /* A: well above the floor */
    OTHER->soc = 40.0f;                            /* B: below it */
    run_s(20);
    mark();
    uint32_t before = deye_ctrl_get_seq();
    cyc_pre_acquire = b11_retarget;
    esp_err_t e = deye_force_set(DEYE_FORCE_DISCHARGE, 3000, 60, 60, W->unix_now);
    CHECK_I(s11_rc, ESP_OK);                       /* nothing was locked yet: the change is legitimate */
    CHECK_I(e, DEYE_ERR_NO_SOC);                   /* B's SoC is not known yet -- A's does not count */
    look();
    CHECK_I(cs.seq, before);
    CHECK_I(cs.mode, DEYE_MODE_NORMAL);
    CHECK_I(df.mode, DEYE_FORCE_OFF);
    CHECK(!modbus_rtu_deye_target_locked());       /* the lock taken for the refused order is given back */
    CHECK(flash_deye_marker(DEYE_MODE_NORMAL, 0, 0));
    run_s(5);                                      /* the poll has read B */
    e = deye_force_set(DEYE_FORCE_DISCHARGE, 3000, 60, 60, W->unix_now);
    CHECK_I(e, DEYE_ERR_SOC_LOW);                  /* B's own 40 % against the floor */
    CHECK_I(W->rtu_log_n - s_rtu_mark, 0);         /* nothing went to either device */
    CHECK(cyc_rtu_is_normal(DEYE));
    CHECK(cyc_rtu_is_normal(OTHER));

    /* an order that does fit B goes to B, with B's binding everywhere */
    CHECK(deye_force_set(DEYE_FORCE_DISCHARGE, 3000, 60, 30, W->unix_now) == ESP_OK);
    run_s(10);
    look();
    CHECK_I(df.bus, 0); CHECK_I(df.slave, 2);
    CHECK_I(cs.tgt_bus, 0); CHECK_I(cs.tgt_slave, 2);
    CHECK_I(cs.state, DEYE_ST_CONFIRMED);
    CHECK(rtu_to(0, 2, 1) > 0);
    CHECK_I(rtu_elsewhere(0, 2), 0);
    CHECK(cyc_rtu_is_normal(DEYE));
    CHECK_I(OTHER->reg[142], 3); CHECK_I(OTHER->reg[143], 3000);
    CHECK(flash_deye_marker(DEYE_MODE_FORCE_DISCHARGE, 0, 2));
    CHECK(deye_force_set(DEYE_FORCE_OFF, 0, 0, 0, W->unix_now) == ESP_OK);
    run_s(20);
    look();
    CHECK(cyc_rtu_is_normal(OTHER));
    CHECK_I(cs.state, DEYE_ST_CONFIRMED);
    CHECK_I(rtu_elsewhere(0, 2), 0);
}

static void test_11_target_change_between_soc_look_and_lock(void)
{
    cyc_world_reset();
    boot(b11_between);
}

/* ===== 12: the target is put back while the writer resumes the undo ====== */

/* After a restart the undo is owed to (0,1), the target says (0,2): nothing
 * is locked, so that the operator can put it back (3b). The writer notices
 * the target is right again (deye_ctrl_tick) and locks it. A second change
 * that lands between its look and its lock -- the operator's next save, or
 * a settings page saving again -- must not leave the lock on (0,2): the undo
 * for (0,1) could then never run, and the id could not be set back. */
static esp_err_t s12_rc;
static void b12_flip(void) { cyc_pre_lock = NULL; cyc_pre_acquire = NULL; s12_rc = cyc_rtu_set_cfg(0, 2); }

static void b12_after(void)
{
    sys_boot();
    look();
    CHECK(cs.owed && cs.target_moved);
    CHECK(!modbus_rtu_deye_target_locked());
    CHECK(cyc_rtu_set_cfg(0, 1) == ESP_OK);        /* put back */
    cyc_pre_lock = b12_flip;                       /* ... and changed again in the */
    cyc_pre_acquire = b12_flip;                    /* writer's next step on the target */
    cyc_time_pass_ms(1000);
    cyc_deye_tick(false);
    CHECK_I(s12_rc, ESP_OK);
    look();
    CHECK_I(W->rtu_tgt_slave, 2);
    CHECK_I(rtu_to(0, 2, -1), 0);                  /* nothing went to (0,2) */
    CHECK(cyc_rtu_is_normal(OTHER));
    /* The way back must stay open: the target must not be locked on (0,2).
     * FINDING, fixed: deye_ctrl_tick read the target (modbus_rtu_deye_target)
     * and locked it afterwards (modbus_rtu_deye_target_lock(true)) in two
     * steps. A change in between locked the wrong device and cleared
     * target_moved; normal_gate then refused every round as OTHER and kept
     * the lock -- the id could not be set back (refused while locked), and a
     * Normal by hand stayed bound to (0,1) as well, until a restart. */
    CHECK(!modbus_rtu_deye_target_locked());       /* was a FINDING, fixed */
    CHECK(cs.target_moved);                        /* still owed to the earlier device */
    CHECK(cyc_rtu_set_cfg(0, 1) == ESP_OK);        /* was a FINDING, fixed */
    mark();
    run_s(60);
    look();
    CHECK(rtu_to(0, 1, 1) > 0);
    CHECK_I(rtu_to(0, 2, -1), 0);
    check_all_normal();
}

static void test_12_target_flips_while_the_undo_resumes(void)
{
    cyc_world_reset();
    plan_one_hour_block();
    boot(b3_until_cut);
    W->rtu_tgt_slave = 2;
    memset(W->plan_act, 0, sizeof(W->plan_act));   /* the undo alone, no new charge */
    boot(b12_after);
}

/* ============ 13: a retained "Normal" and the order number (F15) ============ */

static void b13_f15(void)
{
    sys_boot();
    settings(EM_MODE_OFF, false, 0, 0);
    run_s(30);
    look();
    CHECK_I(cs.mode, DEYE_MODE_NORMAL);

    /* a timed MQTT order */
    mqtt_em("deye_force_min", "30", false);
    mqtt_em("deye_force_w", "3000", false);
    mqtt_em("deye_force_soc", "90", false);
    mqtt_em("deye_force", "Laden", false);
    run_s(20);
    look();
    CHECK_I(cs.src, DEYE_SRC_MQTT);
    CHECK_I(cs.state, DEYE_ST_CONFIRMED);
    CHECK(deye_charging(3000, 90));
    CHECK_I(df.mode, DEYE_FORCE_CHARGE);
    uint32_t timed = cs.seq;

    /* the broker replays the classic select's retained Normal (reconnect) */
    mark();
    cyc_mqtt_deliver(cyc_mqtt_topic("mode_cmd"), "Normal", true);
    run_s(30);
    look();
    CHECK_I(cs.seq, timed);
    CHECK_I(cs.mode, DEYE_MODE_FORCE_CHARGE);
    CHECK(deye_charging(3000, 90));
    CHECK_I(rtu_writes(), 0);
    CHECK_I(df.mode, DEYE_FORCE_CHARGE);
    CHECK(has(mq_state, "\"deye_mode\":\"Laden\""));
    CHECK(has(mq_em, "\"deye_force\":\"Laden\""));

    /* the select's own order replaces the timed one ... */
    cyc_mqtt_deliver(cyc_mqtt_topic("mode_cmd"), "Entladen", false);
    run_s(20);
    look();
    uint32_t own = cs.seq;
    CHECK(own != timed);
    CHECK_I(cs.src, DEYE_SRC_MQTT);
    CHECK_I(cs.mode, DEYE_MODE_FORCE_DISCHARGE);
    CHECK_I(cs.state, DEYE_ST_CONFIRMED);
    CHECK_I(df.mode, DEYE_FORCE_OFF);
    /* ... and ITS retained stop ends it, at the right device */
    mark();
    cyc_mqtt_deliver(cyc_mqtt_topic("mode_cmd"), "Normal", true);
    run_s(20);
    look();
    CHECK_I(cs.mode, DEYE_MODE_NORMAL);
    CHECK_I(cs.src, DEYE_SRC_MQTT);
    CHECK_I(cs.state, DEYE_ST_CONFIRMED);
    CHECK(cyc_rtu_is_normal(DEYE));
    CHECK(cyc_rtu_is_normal(OTHER));
    CHECK(rtu_to(0, 1, 1) > 0);
    CHECK(rtu_elsewhere(0, 1) == 0);
    CHECK(has(mq_state, "Normal (retained) angenommen"));
    uint32_t after = cs.seq;

    /* used up: a second replay does nothing */
    mark();
    cyc_mqtt_deliver(cyc_mqtt_topic("mode_cmd"), "Normal", true);
    run_s(20);
    look();
    CHECK_I(cs.seq, after);
    CHECK_I(rtu_writes(), 0);

    /* an order change in between: classic Laden, then the timed order (same source, same mode) */
    cyc_mqtt_deliver(cyc_mqtt_topic("mode_cmd"), "Laden", false);
    run_s(20);
    look();
    uint32_t own2 = cs.seq;
    CHECK_I(cs.mode, DEYE_MODE_FORCE_CHARGE);
    CHECK_I(cs.src, DEYE_SRC_MQTT);
    mqtt_em("deye_force", "Laden", false);
    run_s(20);
    look();
    uint32_t timed2 = cs.seq;
    CHECK(timed2 != own2);
    CHECK_I(cs.src, DEYE_SRC_MQTT);
    CHECK_I(df.mode, DEYE_FORCE_CHARGE);
    mark();
    cyc_mqtt_deliver(cyc_mqtt_topic("mode_cmd"), "Normal", true);
    run_s(30);
    look();
    CHECK_I(cs.seq, timed2);
    CHECK_I(cs.mode, DEYE_MODE_FORCE_CHARGE);
    CHECK_I(rtu_writes(), 0);
    CHECK_I(df.mode, DEYE_FORCE_CHARGE);
    CHECK(deye_charging(3000, 90));

    /* the display replaces the select's own order: void as well */
    cyc_mqtt_deliver(cyc_mqtt_topic("mode_cmd"), "Laden", false);
    run_s(20);
    CHECK(deye_ctrl_apply(DEYE_MODE_FORCE_DISCHARGE, 3000) == ESP_OK);
    run_s(20);
    look();
    uint32_t disp = cs.seq;
    CHECK_I(cs.src, DEYE_SRC_DISPLAY);
    mark();
    cyc_mqtt_deliver(cyc_mqtt_topic("mode_cmd"), "Normal", true);
    run_s(30);
    look();
    CHECK_I(cs.seq, disp);
    CHECK_I(cs.mode, DEYE_MODE_FORCE_DISCHARGE);
    CHECK_I(rtu_writes(), 0);
}

static void test_13_f15_retained_normal_and_the_order_number(void)
{
    cyc_world_reset();
    boot(b13_f15);
}

/* ------------------------------------------------------------------------ */

int main(void)
{
    setenv("TZ", "UTC0", 1);
    tzset();
    cyc_world_create();

    RUN(test_1_block_charge_retune_and_normal);
    RUN(test_2_first_write_of_each_step_lost);
    RUN(test_3a_restart_mid_charge_normal_is_owed_and_undone);
    RUN(test_3b_restart_with_changed_slave_id_sends_nothing_elsewhere);
    RUN(test_3c_power_cut_inside_normal_and_a_silent_deye);
    RUN(test_4_byd_reserve_while_the_deye_is_silent);
    RUN(test_5a_restart_mid_byd_order_restores_at_the_same_device);
    RUN(test_5b_restart_under_the_reserve_block_keeps_the_originals);
    RUN(test_6_byd_soc_lost_ends_the_discharge_and_restores);
    RUN(test_7_old_and_retained_stops_end_nothing_newer);
    RUN(test_8_degraded_store_gives_no_automatic_order);
    RUN(test_9_target_change_while_a_web_order_is_on_the_bus);
    RUN(test_10_web_and_mqtt_order_during_a_slow_answer);
    RUN(test_11_target_change_between_soc_look_and_lock);
    RUN(test_12_target_flips_while_the_undo_resumes);
    RUN(test_13_f15_retained_normal_and_the_order_number);

    /* the boots counted in the shared world; the parent's own checks on top */
    t_checks += W->checks;
    t_fails  += W->fails;
    if (W->findings)
        fprintf(stderr, "  test_cycle: %d FINDING(s) open (expected fails, see above)\n", W->findings);
    return t_report("test_cycle");
}
