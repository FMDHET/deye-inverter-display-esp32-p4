#include "harness.h"
#include "fakes.h"
#include "fakes_rtu.h"

/* The unit under test. This is the file that writes into an inverter hanging
 * on the house installation, so "it looked right on the device once" is not
 * good enough -- especially for the parts that only happen after two hours,
 * after a restart, or when exactly ONE register write fails. */
#include "ctl_log.c"
#include "deye_ctrl.c"

static const order_t k_order0 = {
    .mode = DEYE_MODE_NORMAL, .power_w = 5000, .user_power_w = 5000,
    .charge_soc = 99, .limit_s = DEYE_FORCE_MAX_S,
};

/* Our own state as after a boot -- the inverter's registers are a separate
 * matter (fake_rtu_reset / fake_rtu_keep_regs_reset). */
static void reset_ctrl(void)
{
    s_o            = k_order0;
    s_o.mode_ms    = (uint32_t)(fake_now_us / 1000);
    s_checked = s_failed = 0;
    s_fail_reg     = 0;
    s_mode_ok      = false;
    s_confirmed_w  = -1;
    s_owed         = false;
    s_owed_mode    = 0;
    s_owed_tries   = 0;
    s_owed_since_ms = s_owed_next_ms = 0;
    s_conf_rev = s_fail_rev = REV_NONE;
    s_conf_soc     = 0;
    s_busy         = false;
    s_retry_tries  = 0;
    s_retry_next_ms = 0;
    s_tgt_bus = s_tgt_slave = 0xFF;
    s_tgt_moved    = false;
    s_task         = NULL;
    s_task_ok      = false;
    s_writes       = 0;
    s_last_conf_w  = -1;
    s_last_conf_ms = 0;
    s_only_armed   = false;
    /* The own Normal profile: RAM only -- what NVS holds survives a restart. */
    memset(&s_np, 0, sizeof(s_np));
    s_np_stored = s_np_foreign = s_np_loaded = false;
    s_np_last = s_np_last_valid = 0;
    s_np_logged = 0xFF;
    s_np_cand_token = 0;
    /* F02/F03: the device of a Normal, the floor watch, the writer. The suite
     * plays the writer task itself (deye_ctrl_tick), so it counts as alive. */
    s_nb_bus = s_nb_slave = 0xFF;
    s_held   = false;
    s_unchk  = DEYE_UNCHK_NONE;
    s_soc_ok_ms = 0;
    s_end_seq = 0; s_end_why = DEYE_END_NONE;
    writer_beat();
}

/* The SLS guard's way in (F08): for the order and version in force NOW. */
static esp_err_t throttle(int w)
{
    deye_power_snap_t s;
    deye_ctrl_power_snapshot(&s);
    return deye_ctrl_set_throttled(s.seq, s.rev, w);
}

static void reset_all(void)
{
    fake_rtu_reset();
    fake_deye_nvs_reset();
    fake_nvs_fail = false;
    fake_nvs_degraded = false;
    fake_time_set_ms(10000);
    reset_ctrl();
}

/* The inverter in the plant's Normal profile. */
static void inverter_normal(void)
{
    fake_rtu_set_reg(142, 2);
    fake_rtu_set_reg(143, 20000);
    fake_rtu_set_reg(126, 5000);
    fake_rtu_set_reg(127, 10);
    fake_rtu_set_reg(128, 40);
    for (uint16_t r = 166; r <= 171; r++) fake_rtu_set_reg(r, 13);
    for (uint16_t r = 172; r <= 177; r++) fake_rtu_set_reg(r, 0);
}

static bool is_normal(void)
{
    if (fake_rtu_reg(142) != 2 || fake_rtu_reg(143) != 20000) return false;
    if (fake_rtu_reg(126) != 5000 || fake_rtu_reg(127) != 10 || fake_rtu_reg(128) != 40) return false;
    for (uint16_t r = 166; r <= 171; r++) if (fake_rtu_reg(r) != 13) return false;
    for (uint16_t r = 172; r <= 177; r++) if (fake_rtu_reg(r) != 0) return false;
    return true;
}

static deye_ctrl_status_t status(void)
{
    deye_ctrl_status_t st;
    deye_ctrl_get_status(&st);
    return st;
}

/* ------------------------- what gets written --------------------------- */

static void test_normal_writes_the_reset_values(void)
{
    reset_all();
    round_begin();
    CHECK(seq_normal(true));

    CHECK(is_normal());
    CHECK_I(s_failed, 0);
    CHECK_I(s_checked, 17);                 /* EVERY register is read back now */
}

static void test_discharge_writes_mode_and_power(void)
{
    reset_all();
    inverter_normal();
    round_begin();
    CHECK(seq_discharge(3000, true));

    CHECK_I(fake_rtu_reg(142), 3);          /* Selling First */
    CHECK_I(fake_rtu_reg(143), 3000);
    CHECK_I(s_failed, 0);
    CHECK_I(fake_rtu_log_n, 2);             /* nothing else needed a write */
    /* The limit BEFORE the mode: the other way round the inverter sells at
     * the 20 kW that 143 held until the second write lands. */
    CHECK_I(fake_rtu_log[0].addr, 143);
    CHECK_I(fake_rtu_log[1].addr, 142);
}

static void test_charge_converts_watt_to_ampere(void)
{
    reset_all();
    inverter_normal();
    /* The inverter ignores the watt value in 126 and acts on the charge
     * current in 128 -- at roughly 50 V, so amps = watts / 50. */
    round_begin();
    CHECK(seq_charge(5000, 99, true));

    CHECK_I(fake_rtu_reg(126), 5000);
    CHECK_I(fake_rtu_reg(127), 99);
    CHECK_I(fake_rtu_reg(128), 100);        /* 5000 W / 50 V */
    for (uint16_t r = 166; r <= 171; r++) CHECK_I(fake_rtu_reg(r), 99);
    for (uint16_t r = 172; r <= 177; r++) CHECK_I(fake_rtu_reg(r), 1);
    CHECK_I(fake_rtu_reg(142), 2);
    CHECK_I(s_failed, 0);

    reset_all();
    round_begin();
    seq_charge(1000, 99, true);
    CHECK_I(fake_rtu_reg(128), 20);
}

static void test_an_inverter_already_normal_costs_no_write(void)
{
    /* 142/143 and the time-of-use arrays live in EEPROM. A Normal on an
     * inverter that already is normal must read and be done. */
    reset_all();
    inverter_normal();
    round_begin();
    CHECK(seq_normal(true));
    CHECK_I(fake_rtu_log_n, 0);
    CHECK_I(s_writes, 0);
    CHECK_I(s_checked, 17);
}

static void test_a_model_without_block_reads_is_asked_one_by_one(void)
{
    reset_all();
    fake_rtu_no_block = true;
    round_begin();
    CHECK(seq_normal(true));
    CHECK(is_normal());
    CHECK_I(s_failed, 0);
}

/* --------------------- the read-back that was missing ------------------ */

static void test_a_silently_ignored_write_is_caught(void)
{
    /* The inverter answers "ok" and keeps its old value. */
    reset_all();
    inverter_normal();
    fake_rtu_deaf = true;

    round_begin();
    CHECK(!seq_discharge(3000, true));
    CHECK(s_failed > 0);
    CHECK_I(s_fail_reg, 143);
    CHECK_I(fake_rtu_wrote(142), 0);        /* and the mode is NOT attempted */
}

static void test_a_failing_bus_is_caught(void)
{
    reset_all();
    fake_rtu_write_rc = -1;                 /* nothing gets through */
    round_begin();
    CHECK(!seq_discharge(3000, true));
    CHECK(s_failed > 0);

    reset_all();
    fake_rtu_read_rc = -1;                  /* write ok, read-back dead */
    round_begin();
    CHECK(!seq_discharge(3000, true));
    CHECK(s_failed > 0);                    /* unconfirmed counts as failed */
}

/* ---------- 1.2: one failed step must not make things worse ------------ */

static void test_a_failed_mode_write_never_raises_the_sell_limit(void)
{
    /* Selling First at 3 kW is in force. Normal is asked for and exactly the
     * write of 142 fails. The old order of writes went on to set 143 to
     * 20 kW: the attempt to STOP turned a 3-kW discharge into a 20-kW one. */
    reset_all();
    inverter_normal();
    fake_rtu_set_reg(142, 3);
    fake_rtu_set_reg(143, 3000);
    fake_rtu_fail_addr = 142;

    round_begin();
    CHECK(!seq_normal(true));
    CHECK_I(fake_rtu_reg(142), 3);
    CHECK_I(fake_rtu_reg(143), 3000);       /* NOT 20000 */
    CHECK_I(fake_rtu_wrote(143), 0);
    CHECK_I(s_fail_reg, 142);

    /* The same when the inverter takes the write and ignores it. */
    reset_all();
    inverter_normal();
    fake_rtu_set_reg(142, 3);
    fake_rtu_set_reg(143, 3000);
    fake_rtu_deaf_addr = 142;
    round_begin();
    CHECK(!seq_normal(true));
    CHECK_I(fake_rtu_reg(143), 3000);
}

static void test_selling_first_is_not_switched_on_without_its_limit(void)
{
    reset_all();
    inverter_normal();
    fake_rtu_fail_addr = 143;
    round_begin();
    CHECK(!seq_discharge(3000, true));
    CHECK_I(fake_rtu_reg(142), 2);          /* still Zero Export */
    CHECK_I(fake_rtu_wrote(142), 0);
}

static void test_discharge_after_charge_ends_the_grid_charge_first(void)
{
    /* Display, MQTT and web can change direction directly. The grid-charge
     * flags of the charge used to stay set under "Selling First". */
    reset_all();
    inverter_normal();
    round_begin();
    CHECK(seq_charge(4000, 90, true));
    CHECK_I(fake_rtu_reg(172), 1);

    round_begin();
    CHECK(seq_discharge(3000, true));
    for (uint16_t r = 172; r <= 177; r++) CHECK_I(fake_rtu_reg(r), 0);
    for (uint16_t r = 166; r <= 171; r++) CHECK_I(fake_rtu_reg(r), 13);
    CHECK_I(fake_rtu_reg(142), 3);
    CHECK_I(fake_rtu_reg(143), 3000);

    /* ...and if a flag cannot be cleared, selling does not start at all. */
    reset_all();
    inverter_normal();
    round_begin();
    seq_charge(4000, 90, true);
    fake_rtu_keep_regs_reset();
    fake_rtu_fail_addr = 174;
    round_begin();
    CHECK(!seq_discharge(3000, true));
    CHECK_I(fake_rtu_reg(142), 2);
    CHECK_I(fake_rtu_reg(143), 20000);
}

static void test_charge_after_discharge_ends_selling_first(void)
{
    /* The charge registers do not contain the work mode. */
    reset_all();
    inverter_normal();
    round_begin();
    CHECK(seq_discharge(3000, true));
    round_begin();
    CHECK(seq_charge(4000, 90, true));
    CHECK_I(fake_rtu_reg(142), 2);
    CHECK_I(fake_rtu_reg(143), 20000);
    CHECK_I(fake_rtu_reg(172), 1);

    /* 142 does not confirm: no grid charge on top of Selling First. */
    reset_all();
    inverter_normal();
    round_begin();
    seq_discharge(3000, true);
    fake_rtu_keep_regs_reset();
    fake_rtu_fail_addr = 142;
    round_begin();
    CHECK(!seq_charge(4000, 90, true));
    CHECK_I(fake_rtu_reg(172), 0);
    CHECK_I(fake_rtu_reg(128), 40);
}

static void test_every_break_point_of_normal_is_noticed(void)
{
    /* Kill the bus at the n-th access, for every n the sequence has: no
     * variant may report Normal as confirmed while a register is still
     * forced -- and the sell limit never goes up under Selling First. */
    reset_all();
    inverter_normal();
    round_begin();
    seq_normal(true);
    int total = fake_rtu_accesses;          /* an all-reads round */
    CHECK(total >= 4);

    for (int n = 1; n <= 40; n++) {
        reset_all();
        inverter_normal();
        fake_rtu_set_reg(142, 3);           /* forced discharge ... */
        fake_rtu_set_reg(143, 3000);
        fake_rtu_set_reg(174, 1);           /* ... and a stray charge flag */
        fake_rtu_fail_from = n;
        round_begin();
        bool ok = seq_normal(true);
        if (ok) { CHECK(is_normal()); }
        else    { CHECK(s_failed > 0); CHECK(s_fail_reg != 0); }
        if (fake_rtu_reg(142) == 3) CHECK_I(fake_rtu_reg(143), 3000);
    }
}

/* ------------------------------- apply --------------------------------- */

static void test_apply_clamps_and_remembers(void)
{
    reset_all();
    CHECK_I(deye_ctrl_apply(DEYE_MODE_FORCE_DISCHARGE, 999999), ESP_OK);
    CHECK_I(deye_ctrl_get_power(), DEYE_POWER_MAX);
    CHECK_I(deye_ctrl_get_user_power(), DEYE_POWER_MAX);

    deye_ctrl_apply(DEYE_MODE_FORCE_CHARGE, 1);
    CHECK_I(deye_ctrl_get_power(), DEYE_POWER_MIN);

    /* An unknown mode must not be applied as something else -- it becomes
     * Normal, the only safe answer. */
    deye_ctrl_apply((deye_mode_t)99, 3000);
    CHECK_I(deye_ctrl_get_mode(), DEYE_MODE_NORMAL);
}

static void test_the_marker_goes_only_when_normal_is_confirmed(void)
{
    reset_all();
    inverter_normal();
    deye_ctrl_apply(DEYE_MODE_FORCE_CHARGE, 4000);
    CHECK_I(nvs_store_get_deye_mode(), DEYE_MODE_FORCE_CHARGE);
    CHECK_I(nvs_store_get_deye_power(), 4000);
    deye_ctrl_tick(true);
    CHECK(status().confirmed);

    /* "Normal" pressed: the marker STAYS until the inverter has confirmed.
     * A power cut right here is undone at the next start (1.1). */
    deye_ctrl_apply(DEYE_MODE_NORMAL, 4000);
    CHECK_I(nvs_store_get_deye_mode(), DEYE_MODE_FORCE_CHARGE);
    CHECK(status().pending);

    deye_ctrl_tick(true);
    CHECK(is_normal());
    CHECK_I(nvs_store_get_deye_mode(), DEYE_MODE_NORMAL);
    CHECK(status().confirmed);
    CHECK(!status().owed);
}

static void test_a_restart_before_the_first_write_still_undoes(void)
{
    /* Forced charge in the inverter, Normal pressed, restart before the
     * writer ran. The old code had stored Normal already and never came back. */
    reset_all();
    inverter_normal();
    deye_ctrl_apply(DEYE_MODE_FORCE_CHARGE, 4000);
    deye_ctrl_tick(true);
    deye_ctrl_apply(DEYE_MODE_NORMAL, 4000);

    fake_rtu_keep_regs_reset();             /* the inverter keeps its registers */
    reset_ctrl();                           /* we do not keep ours              */
    deye_ctrl_start();
    CHECK(status().owed);
    CHECK_I(status().owed_mode, DEYE_MODE_FORCE_CHARGE);
    CHECK_I(deye_ctrl_get_mode(), DEYE_MODE_NORMAL);
    CHECK_I(fake_rtu_log_n, 0);             /* not yet: the bus is coming up */

    fake_time_advance_ms(10000);
    deye_ctrl_tick(false);                  /* the first 10-s tick */
    CHECK(is_normal());
    CHECK(!status().owed);
    CHECK_I(nvs_store_get_deye_mode(), DEYE_MODE_NORMAL);
}

static void test_a_forced_mode_whose_marker_cannot_be_stored_is_refused(void)
{
    reset_all();
    fake_nvs_fail = true;
    CHECK_I(deye_ctrl_apply(DEYE_MODE_FORCE_CHARGE, 4000), ESP_FAIL);
    CHECK_I(deye_ctrl_get_mode(), DEYE_MODE_NORMAL);
    deye_ctrl_tick(false);
    CHECK_I(fake_rtu_log_n, 0);
    /* Normal is never refused. */
    CHECK_I(deye_ctrl_apply(DEYE_MODE_NORMAL, 4000), ESP_OK);
}

static void test_one_failed_flag_keeps_normal_owed(void)
{
    /* 1.1: only 142/143 used to count. A single "grid charge off" that did
     * not land (register 174) was reported as "Normal confirmed". */
    reset_all();
    inverter_normal();
    deye_ctrl_apply(DEYE_MODE_FORCE_CHARGE, 4000);
    deye_ctrl_tick(true);
    fake_rtu_keep_regs_reset();
    fake_rtu_fail_addr = 174;

    deye_ctrl_apply(DEYE_MODE_NORMAL, 4000);
    deye_ctrl_tick(true);
    CHECK_I(fake_rtu_reg(174), 1);
    deye_ctrl_status_t st = status();
    CHECK(st.owed);
    CHECK(!st.confirmed);
    CHECK_I(st.fail_reg, 174);
    CHECK_I(nvs_store_get_deye_mode(), DEYE_MODE_FORCE_CHARGE);   /* kept! */

    /* The retry writes ONLY what is missing: the block stopped at 174, so
     * 174..177 are still to do -- and nothing of what already holds. */
    fake_rtu_keep_regs_reset();
    fake_time_advance_ms(10000);
    deye_ctrl_tick(false);
    CHECK_I(fake_rtu_log_n, 4);
    CHECK_I(fake_rtu_log[0].addr, 174);
    CHECK_I(fake_rtu_wrote(142), 0);
    CHECK_I(fake_rtu_wrote(166), 0);
    CHECK(is_normal());
    CHECK(!status().owed);
    CHECK(status().confirmed);
    CHECK_I(nvs_store_get_deye_mode(), DEYE_MODE_NORMAL);
}

static void test_the_time_limit_with_a_dead_bus_is_retried_when_it_returns(void)
{
    /* 1.1: after the time limit the retries used to exist at start only. */
    reset_all();
    inverter_normal();
    deye_ctrl_apply(DEYE_MODE_FORCE_DISCHARGE, 3000);
    deye_ctrl_tick(true);
    CHECK_I(fake_rtu_reg(142), 3);

    fake_rtu_keep_regs_reset();
    fake_rtu_write_rc = -1;                 /* the bus is gone ... */
    fake_rtu_read_rc  = -1;
    fake_time_advance_ms((int64_t)DEYE_FORCE_MAX_S * 1000 + 1000);
    deye_ctrl_tick(false);                  /* ... when the time is up */
    CHECK_I(deye_ctrl_get_mode(), DEYE_MODE_NORMAL);
    CHECK_I(deye_ctrl_get_source(), DEYE_SRC_SYSTEM);
    CHECK(status().owed);
    CHECK_I(status().owed_mode, DEYE_MODE_FORCE_DISCHARGE);
    CHECK_I(fake_rtu_reg(142), 3);

    /* Hours of a dead bus: it keeps trying, and writes NOTHING blind after
     * the one early attempt (a retry reads first). */
    for (int i = 0; i < 200; i++) { fake_time_advance_ms(60000); deye_ctrl_tick(false); }
    CHECK(status().owed);
    CHECK(status().owed_tries > DEYE_UNDO_TRIES);
    int writes_dead = fake_rtu_log_n;
    CHECK(writes_dead <= 6);                /* the two blind rounds: three first steps each */

    fake_rtu_write_rc = 0;                  /* the bus is back */
    fake_rtu_read_rc  = 0;
    fake_time_advance_ms(60000);
    deye_ctrl_tick(false);
    CHECK(is_normal());
    CHECK(!status().owed);
    CHECK_I(nvs_store_get_deye_mode(), DEYE_MODE_NORMAL);
}

static void test_a_new_forced_mode_replaces_what_is_owed(void)
{
    reset_all();
    fake_deye_nvs_set(DEYE_MODE_FORCE_DISCHARGE, 3000);
    fake_rtu_set_reg(142, 3);
    deye_ctrl_start();
    CHECK(status().owed);
    deye_ctrl_apply(DEYE_MODE_FORCE_CHARGE, 2000);
    CHECK(!status().owed);
    deye_ctrl_tick(true);
    CHECK_I(fake_rtu_reg(142), 2);          /* the charge's own sequence ended it */
    CHECK_I(nvs_store_get_deye_mode(), DEYE_MODE_FORCE_CHARGE);
}

static void test_the_guard_never_touches_the_user_setpoint(void)
{
    reset_all();
    deye_ctrl_apply(DEYE_MODE_FORCE_DISCHARGE, 12000);
    throttle(6000);

    CHECK_I(deye_ctrl_get_power(), 6000);
    CHECK_I(deye_ctrl_get_user_power(), 12000);

    /* F08: never above the user's wish of the moment (it used to go up to
     * DEYE_POWER_MAX here). */
    throttle(999999);
    CHECK_I(deye_ctrl_get_power(), 12000);
    CHECK_I(deye_ctrl_get_user_power(), 12000);

    /* Outside a discharge there is nothing to throttle. */
    deye_ctrl_apply(DEYE_MODE_NORMAL, 12000);
    CHECK_I(throttle(3000), ESP_ERR_INVALID_STATE);
    CHECK_I(deye_ctrl_get_power(), 12000);
}

/* ------------------------- the two-hour limit -------------------------- */

static void test_status_counts_down_and_stops(void)
{
    reset_all();
    deye_ctrl_apply(DEYE_MODE_FORCE_DISCHARGE, 3000);

    deye_ctrl_status_t st = status();
    CHECK_I(st.mode, DEYE_MODE_FORCE_DISCHARGE);
    CHECK_I(st.age_s, 0);
    CHECK_I(st.left_s, DEYE_FORCE_MAX_S);

    fake_time_advance_ms(30 * 60 * 1000);
    st = status();
    CHECK_I(st.age_s, 30 * 60);
    CHECK_I(st.left_s, DEYE_FORCE_MAX_S - 30 * 60);

    /* Past the limit it reports zero left, never a negative or wrapped value. */
    fake_time_advance_ms(DEYE_FORCE_MAX_S * 1000);
    st = status();
    CHECK_I(st.left_s, 0);

    deye_ctrl_apply(DEYE_MODE_NORMAL, 3000);
    st = status();
    CHECK_I(st.left_s, 0);
    CHECK_I(st.age_s, 0);                   /* the clock restarted */
}

/* --------------------- restart: undo, do not resume -------------------- */

static void test_start_owes_normal_for_a_stored_forced_mode(void)
{
    reset_all();
    fake_deye_nvs_set(DEYE_MODE_FORCE_CHARGE, 4000);

    deye_ctrl_start();

    /* It does NOT write yet: the RS485 master needs a moment after boot. */
    CHECK(s_owed);
    CHECK_I(s_owed_mode, DEYE_MODE_FORCE_CHARGE);
    CHECK_I(fake_rtu_log_n, 0);
    CHECK_I(fake_rtu_accesses, 0);
    /* We ARE in Normal -- with Normal owed, which the UI shows. */
    CHECK_I(deye_ctrl_get_mode(), DEYE_MODE_NORMAL);
    CHECK_I(deye_ctrl_get_user_power(), 4000);
    CHECK(deye_ctrl_started());
    /* Nothing happens before the first tick is due. */
    fake_time_advance_ms(2000);
    deye_ctrl_tick(false);
    CHECK_I(fake_rtu_accesses, 0);
}

static void test_start_is_quiet_when_nothing_was_forced(void)
{
    reset_all();
    fake_deye_nvs_set(DEYE_MODE_NORMAL, 0);
    deye_ctrl_start();
    CHECK(!s_owed);
    fake_time_advance_ms(60000);
    deye_ctrl_tick(false);
    CHECK_I(fake_rtu_accesses, 0);
    CHECK_I(deye_ctrl_get_mode(), DEYE_MODE_NORMAL);
}

/* ------------------- the SLS throttle's write path --------------------- */

static void test_a_throttle_writes_only_the_sell_power(void)
{
    reset_all();
    inverter_normal();
    deye_ctrl_apply(DEYE_MODE_FORCE_DISCHARGE, 12000);
    deye_ctrl_tick(true);
    fake_rtu_keep_regs_reset();

    throttle(8500);
    deye_ctrl_tick(true);

    CHECK_I(fake_rtu_wrote(143), 1);
    CHECK_I(fake_rtu_wrote(142), 0);        /* the work mode is untouched */
    CHECK_I(fake_rtu_log_n, 1);
    CHECK_I(fake_rtu_reg(143), 8500);
    CHECK_I(status().confirmed_w, 8500);
    CHECK(status().confirmed);
}

static void test_an_unconfirmed_throttle_is_retried(void)
{
    /* 1.3: the guard asks for its lower bound, the write fails. It then
     * computes the same target again, sees no change and never asks twice. */
    reset_all();
    inverter_normal();
    deye_ctrl_apply(DEYE_MODE_FORCE_DISCHARGE, 12000);
    deye_ctrl_tick(true);
    fake_rtu_keep_regs_reset();

    fake_rtu_fail_addr = 143;
    throttle(1000);
    deye_ctrl_tick(true);
    CHECK_I(fake_rtu_reg(143), 12000);      /* the inverter still sells 12 kW */
    CHECK_I(deye_ctrl_get_power(), 1000);   /* what was asked for */
    CHECK_I(status().confirmed_w, -1);      /* ... and NOT what holds */
    CHECK(!status().confirmed);

    fake_rtu_fail_addr = 0;
    fake_time_advance_ms(10000);
    deye_ctrl_tick(false);                  /* nobody asked again */
    CHECK_I(fake_rtu_reg(143), 1000);
    CHECK_I(status().confirmed_w, 1000);
    CHECK(status().confirmed);

    /* Confirmed means quiet: no bus traffic on the following ticks. */
    int acc = fake_rtu_accesses;
    fake_time_advance_ms(10000);
    deye_ctrl_tick(false);
    CHECK_I(fake_rtu_accesses, acc);
}

static void test_a_pending_mode_change_outranks_a_throttle(void)
{
    reset_all();
    inverter_normal();
    deye_ctrl_apply(DEYE_MODE_FORCE_DISCHARGE, 12000);
    throttle(8500);                         /* before the writer ran */
    deye_ctrl_tick(true);

    /* Both registers: writing only the power would leave the inverter in
     * whatever work mode it had before. */
    CHECK_I(fake_rtu_reg(142), 3);
    CHECK_I(fake_rtu_reg(143), 8500);
    CHECK(!s_o.full);                       /* and the flag is consumed */
}

static void test_apply_asks_for_a_full_write(void)
{
    reset_all();
    CHECK(!s_o.full);
    deye_ctrl_apply(DEYE_MODE_FORCE_DISCHARGE, 6000);
    CHECK(s_o.full);
    CHECK(status().pending);
}

static void test_the_wear_counter_sees_every_register(void)
{
    reset_all();                            /* registers all 0: everything differs */
    round_begin();
    seq_normal(true);
    CHECK_I(s_writes, 5 + 6);               /* 172-177 are 0 already */
    CHECK_I(status().writes, 11);

    fake_rtu_reset();
    s_writes = 0;
    for (uint16_t r = 172; r <= 177; r++) fake_rtu_set_reg(r, 1);
    round_begin();
    seq_normal(true);
    CHECK_I(s_writes, 17);
}

/* ---------------------- sources and order numbers ---------------------- */

static void test_every_order_has_a_source_and_a_number(void)
{
    reset_all();
    uint32_t a = 0, b = 0;
    CHECK_I(deye_ctrl_apply_from(DEYE_SRC_MQTT, DEYE_MODE_FORCE_CHARGE, 3000, &a), ESP_OK);
    CHECK_I(deye_ctrl_get_source(), DEYE_SRC_MQTT);
    CHECK_I(deye_ctrl_get_seq(), a);
    /* The plan asks for the SAME mode and power: a different order all the
     * same -- mode and watts alone could not tell them apart. */
    CHECK_I(deye_ctrl_apply_auto_from(DEYE_SRC_PLAN, DEYE_MODE_FORCE_CHARGE, 3000, 80, 3600, &b), ESP_OK);
    CHECK(b != a);
    CHECK_I(deye_ctrl_get_source(), DEYE_SRC_PLAN);
    CHECK(deye_src_is_manual(DEYE_SRC_DISPLAY));
    CHECK(deye_src_is_manual(DEYE_SRC_WEB));
    CHECK(!deye_src_is_manual(DEYE_SRC_PLAN));
    CHECK(!deye_src_is_manual(DEYE_SRC_THRESHOLD));
}

static void test_a_session_can_only_end_itself(void)
{
    reset_all();
    uint32_t mine = 0, theirs = 0;
    deye_ctrl_apply_auto_from(DEYE_SRC_PLAN, DEYE_MODE_FORCE_CHARGE, 3000, 80, 3600, &mine);
    deye_ctrl_apply_from(DEYE_SRC_DISPLAY, DEYE_MODE_FORCE_CHARGE, 3000, &theirs);

    /* The plan's block ends: its order is no longer the one in force. */
    CHECK_I(deye_ctrl_release(mine, DEYE_SRC_PLAN), ESP_ERR_INVALID_STATE);
    CHECK_I(deye_ctrl_get_mode(), DEYE_MODE_FORCE_CHARGE);
    CHECK_I(deye_ctrl_get_source(), DEYE_SRC_DISPLAY);

    CHECK_I(deye_ctrl_release(theirs, DEYE_SRC_DISPLAY), ESP_OK);
    CHECK_I(deye_ctrl_get_mode(), DEYE_MODE_NORMAL);
    CHECK_I(deye_ctrl_get_user_power(), 3000);
    /* Nothing left to release. */
    CHECK_I(deye_ctrl_release(deye_ctrl_get_seq(), DEYE_SRC_DISPLAY), ESP_ERR_INVALID_STATE);
}

/* ------------------------------ retune --------------------------------- */

static void test_a_discharge_retune_writes_only_the_sell_power(void)
{
    reset_all();
    inverter_normal();
    deye_ctrl_apply(DEYE_MODE_FORCE_DISCHARGE, 2000);
    deye_ctrl_tick(true);
    fake_rtu_keep_regs_reset();
    uint32_t seq = deye_ctrl_get_seq();

    CHECK_I(deye_ctrl_retune(4000), ESP_OK);
    CHECK_I(deye_ctrl_get_user_power(), 4000);   /* it is the user's setpoint now */
    CHECK_I(deye_ctrl_get_power(), 4000);
    CHECK_I(deye_ctrl_get_seq(), seq);           /* the same order */
    deye_ctrl_tick(true);
    CHECK_I(fake_rtu_wrote(143), 1);
    CHECK_I(fake_rtu_wrote(142), 0);
    CHECK_I(fake_rtu_reg(143), 4000);
}

static void test_a_charge_retune_writes_only_the_charge_current(void)
{
    reset_all();
    inverter_normal();
    deye_ctrl_apply(DEYE_MODE_FORCE_CHARGE, 2000);
    deye_ctrl_tick(true);
    fake_rtu_keep_regs_reset();

    CHECK_I(deye_ctrl_retune(6000), ESP_OK);
    deye_ctrl_tick(true);
    CHECK_I(fake_rtu_reg(128), 120);        /* 6000 W / 50 V */
    CHECK_I(fake_rtu_reg(126), 6000);
    CHECK_I(fake_rtu_wrote(127), 0);        /* SoC target untouched */
    CHECK_I(fake_rtu_wrote(166), 0);        /* time-of-use arrays untouched */
    CHECK_I(fake_rtu_wrote(172), 0);
    CHECK_I(fake_rtu_log_n, 2);
    CHECK_I(s_failed, 0);
    CHECK(status().confirmed);
}

static void test_the_plan_changes_power_and_target_inside_a_block(void)
{
    /* 3.1: 2 kW, then 5 kW, then 5 kW again within one block. One start, one
     * power change, and no further write until the end. */
    reset_all();
    inverter_normal();
    uint32_t seq = 0;
    deye_ctrl_apply_auto_from(DEYE_SRC_PLAN, DEYE_MODE_FORCE_CHARGE, 2000, 80, 1800, &seq);
    deye_ctrl_tick(true);
    uint32_t t0 = s_o.mode_ms;
    fake_rtu_keep_regs_reset();

    fake_time_advance_ms(15 * 60 * 1000);
    CHECK_I(deye_ctrl_retune_charge(5000, 80), ESP_OK);
    deye_ctrl_tick(true);
    CHECK_I(fake_rtu_reg(128), 100);
    CHECK_I(fake_rtu_log_n, 2);             /* 126 and 128 */
    CHECK_I(s_o.mode_ms, t0);               /* the window does not start over */
    CHECK_I(deye_ctrl_get_seq(), seq);      /* and it is still the plan's order */

    fake_rtu_keep_regs_reset();
    CHECK_I(deye_ctrl_retune_charge(5000, 80), ESP_OK);
    deye_ctrl_tick(true);
    CHECK_I(fake_rtu_log_n, 0);

    /* The target changes at the same power: 127 and the six set-points. */
    CHECK_I(deye_ctrl_retune_charge(5000, 60), ESP_OK);
    deye_ctrl_tick(true);
    CHECK_I(fake_rtu_log_n, 7);
    CHECK_I(fake_rtu_reg(127), 60);
    for (uint16_t r = 166; r <= 171; r++) CHECK_I(fake_rtu_reg(r), 60);
    CHECK_I(fake_rtu_wrote(172), 0);
    CHECK_I(status().charge_soc, 60);

    deye_ctrl_apply(DEYE_MODE_NORMAL, 0);
    CHECK_I(deye_ctrl_retune_charge(5000, 60), ESP_ERR_INVALID_STATE);
}

static void test_a_retune_in_normal_is_refused(void)
{
    reset_all();
    CHECK_I(deye_ctrl_retune(4000), ESP_ERR_INVALID_STATE);
    CHECK_I(deye_ctrl_get_user_power(), 5000);
    CHECK_I(fake_rtu_log_n, 0);
}

static void test_a_preset_in_normal_writes_nothing(void)
{
    /* 1.5: a power command in Normal used to rewrite all 17 registers. */
    reset_all();
    uint32_t seq = deye_ctrl_get_seq();
    CHECK_I(deye_ctrl_set_preset(7000), ESP_OK);
    CHECK_I(deye_ctrl_get_user_power(), 7000);
    CHECK_I(deye_ctrl_get_seq(), seq);
    CHECK(!s_o.full);
    deye_ctrl_tick(false);
    CHECK_I(fake_rtu_accesses, 0);
    CHECK_I(deye_ctrl_set_preset(5), ESP_OK);
    CHECK_I(deye_ctrl_get_user_power(), DEYE_POWER_MIN);

    deye_ctrl_apply(DEYE_MODE_FORCE_CHARGE, 2000);
    CHECK_I(deye_ctrl_set_preset(7000), ESP_ERR_INVALID_STATE);
}

static void test_a_retune_does_not_restart_the_clock(void)
{
    reset_all();
    deye_ctrl_apply(DEYE_MODE_FORCE_DISCHARGE, 2000);
    deye_ctrl_tick(true);                   /* the apply's full write */
    uint32_t t0 = s_o.mode_ms;
    fake_time_advance_ms(60 * 60 * 1000);
    deye_ctrl_retune(3000);
    CHECK_I(s_o.mode_ms, t0);               /* the 2-hour limit still counts from the apply */
    CHECK(!s_o.full);                       /* and it is a power-only write */
}

static void test_the_sweep_may_go_under_the_slider_range(void)
{
    reset_all();
    deye_ctrl_apply_sweep(DEYE_MODE_FORCE_DISCHARGE, 500);
    CHECK_I(deye_ctrl_get_user_power(), 500);
    CHECK_I(deye_ctrl_get_source(), DEYE_SRC_SWEEP);
    deye_ctrl_retune(100);
    CHECK_I(deye_ctrl_get_user_power(), DEYE_POWER_FLOOR);
    /* ...but the ordinary apply keeps its range: a Normal with 0 W from the
     * display must not leave a 250 W setpoint behind. */
    deye_ctrl_apply(DEYE_MODE_NORMAL, 0);
    CHECK_I(deye_ctrl_get_user_power(), DEYE_POWER_MIN);
}

/* --------------------------- energy manager --------------------------- */

static void test_an_auto_charge_stops_at_its_target_soc(void)
{
    reset_all();
    deye_ctrl_apply_auto_from(DEYE_SRC_PLAN, DEYE_MODE_FORCE_CHARGE, 3000, 80, 5 * 3600, NULL);
    deye_ctrl_tick(true);
    CHECK_I(fake_rtu_reg(127), 80);
    for (uint16_t r = 166; r <= 171; r++) CHECK_I(fake_rtu_reg(r), 80);
    CHECK_I(fake_rtu_reg(128), 60);         /* 3000 W / 50 V */
    deye_ctrl_status_t st = status();
    CHECK_I(st.charge_soc, 80);
    CHECK_I(st.left_s, 5 * 3600);           /* its own window, not 2 h */

    /* A manual charge afterwards is the user's: 99 % and 2 h again. */
    deye_ctrl_apply(DEYE_MODE_FORCE_CHARGE, 3000);
    deye_ctrl_tick(true);
    CHECK_I(fake_rtu_reg(127), 99);
    CHECK_I(status().left_s, DEYE_FORCE_MAX_S);
}

static void test_an_auto_window_is_bounded(void)
{
    reset_all();
    deye_ctrl_apply_auto_from(DEYE_SRC_PLAN, DEYE_MODE_FORCE_CHARGE, 3000, 150, 48 * 3600, NULL);
    deye_ctrl_status_t st = status();
    CHECK_I(st.charge_soc, 100);
    CHECK_I(st.left_s, DEYE_AUTO_MAX_S);
    deye_ctrl_apply_auto_from(DEYE_SRC_PLAN, DEYE_MODE_FORCE_CHARGE, 100, 5, 1, NULL);
    st = status();
    CHECK_I(st.charge_soc, 10);
    CHECK_I(st.left_s, 60);
    CHECK_I(st.user_power_w, DEYE_POWER_FLOOR);
}

static void test_a_retune_is_clamped_and_persisted(void)
{
    reset_all();
    deye_ctrl_apply(DEYE_MODE_FORCE_CHARGE, 2000);
    deye_ctrl_retune(50000);
    CHECK_I(deye_ctrl_get_user_power(), DEYE_POWER_MAX);
    CHECK_I(nvs_store_get_deye_power(), DEYE_POWER_MAX);
}

static void test_the_decision_log_keeps_the_newest_first(void)
{
    reset_all();
    for (int i = 0; i < CTL_LOG_N + 5; i++) ctl_log("Test", "Eintrag %d", i);
    static ctl_log_entry_t e[CTL_LOG_N + 8];
    int n = ctl_log_get(e, CTL_LOG_N + 8);
    CHECK_I(n, CTL_LOG_N);
    CHECK(strcmp(e[0].text, "Eintrag 52") == 0);
    CHECK(e[0].no == e[1].no + 1);
    CHECK(strcmp(e[0].src, "Test") == 0);
    CHECK_I(ctl_log_get(e, 3), 3);
}

/* ------------------- review of build 433: orders and devices ------------- */

static void hook_charge_during_normal(int n, uint16_t addr, bool write)
{
    (void)n;
    /* The read-back of the LAST block of Normal (126..128): order B arrives
     * while order A still waits for its last answer. */
    if (!write && addr == 126 && fake_rtu_wrote(128) > 0) {
        fake_rtu_on_access = NULL;
        deye_ctrl_apply_from(DEYE_SRC_DISPLAY, DEYE_MODE_FORCE_CHARGE, 3000, NULL);
    }
}

static void test_an_older_stop_never_clears_a_newer_marker(void)
{
    /* 1.1: A returns to Normal; while its last answer is outstanding B
     * starts a forced charge; A's confirmation must not clear B's marker. */
    reset_all();
    inverter_normal();
    deye_ctrl_apply(DEYE_MODE_FORCE_CHARGE, 4000);
    deye_ctrl_tick(true);
    deye_ctrl_apply(DEYE_MODE_NORMAL, 4000);               /* order A */
    fake_rtu_on_access = hook_charge_during_normal;
    deye_ctrl_tick(true);                                  /* A finishes, B was placed inside */
    CHECK(fake_rtu_on_access == NULL);                     /* the hook did fire */
    CHECK_I(nvs_store_get_deye_mode(), DEYE_MODE_FORCE_CHARGE);
    CHECK(!status().owed);
    deye_ctrl_tick(true);                                  /* B is written */
    CHECK_I(fake_rtu_reg(128), 60);
    CHECK_I(fake_rtu_reg(172), 1);
    CHECK_I(nvs_store_get_deye_mode(), DEYE_MODE_FORCE_CHARGE);

    /* Restart with NVS and registers as they are: the charge is undone. */
    fake_rtu_keep_regs_reset();
    reset_ctrl();
    deye_ctrl_start();
    CHECK(status().owed);
    fake_time_advance_ms(10000);
    deye_ctrl_tick(false);
    CHECK(is_normal());
    CHECK_I(nvs_store_get_deye_mode(), DEYE_MODE_NORMAL);
}

static void test_a_broken_change_of_direction_blocks_power_only_writes(void)
{
    /* 1.2: discharging, charge asked for, register 142 does not take the 2.
     * A change of power must not jump to the charge values. */
    reset_all();
    inverter_normal();
    deye_ctrl_apply(DEYE_MODE_FORCE_DISCHARGE, 3000);
    deye_ctrl_tick(true);
    CHECK_I(fake_rtu_reg(142), 3);

    fake_rtu_fail_addr = 142;
    uint32_t seq = 0;
    deye_ctrl_apply_auto_from(DEYE_SRC_PLAN, DEYE_MODE_FORCE_CHARGE, 2000, 80, 3600, &seq);
    deye_ctrl_tick(true);
    CHECK(!status().confirmed);
    CHECK_I(status().state, DEYE_ST_FAILED);
    CHECK_I(fake_rtu_reg(142), 3);
    CHECK_I(fake_rtu_reg(172), 0);

    /* A new power from the plan: still nothing but the attempt at 142. */
    CHECK_I(deye_ctrl_retune_charge(5000, 80), ESP_OK);
    deye_ctrl_tick(true);
    CHECK_I(fake_rtu_reg(142), 3);
    CHECK_I(fake_rtu_reg(172), 0);          /* no grid charge on "Selling First" */
    CHECK_I(fake_rtu_wrote(128), 0);
    CHECK(!status().confirmed);

    /* A quiet 10-s cycle retries the WHOLE change, and with the register
     * working again it completes with the newest values. */
    fake_rtu_keep_regs_reset();
    fake_time_advance_ms(10000);
    deye_ctrl_tick(false);
    CHECK_I(fake_rtu_reg(142), 2);
    CHECK_I(fake_rtu_reg(128), 100);
    CHECK_I(fake_rtu_reg(172), 1);
    CHECK(status().confirmed);
    CHECK_I(status().state, DEYE_ST_CONFIRMED);
    CHECK_I(deye_ctrl_get_seq(), seq);
}

static void test_a_failed_discharge_start_is_completed_not_just_throttled(void)
{
    /* 1.2, the other way: the start of a discharge broke at 142. The retry
     * must finish the mode change, not only re-send 143. */
    reset_all();
    inverter_normal();
    fake_rtu_fail_addr = 142;
    deye_ctrl_apply(DEYE_MODE_FORCE_DISCHARGE, 3000);
    deye_ctrl_tick(true);
    CHECK_I(fake_rtu_reg(142), 2);
    CHECK(!status().confirmed);
    fake_rtu_keep_regs_reset();
    fake_time_advance_ms(10000);
    deye_ctrl_tick(false);
    CHECK_I(fake_rtu_reg(142), 3);
    CHECK_I(fake_rtu_reg(143), 3000);
    CHECK(status().confirmed);
    /* and a dead bus on a retry costs no blind write */
    reset_all();
    inverter_normal();
    fake_rtu_fail_addr = 142;
    deye_ctrl_apply(DEYE_MODE_FORCE_DISCHARGE, 3000);
    deye_ctrl_tick(true);
    fake_rtu_keep_regs_reset();
    fake_rtu_read_rc = -1;
    fake_time_advance_ms(10000);
    deye_ctrl_tick(false);
    CHECK_I(fake_rtu_log_n, 0);
}

static void test_a_new_target_is_not_confirmed_by_the_old_success(void)
{
    /* 2.5: 3 kW to 60 % confirmed; the target goes to 80 %. Until the write
     * has happened the status must not say "confirmed". */
    reset_all();
    inverter_normal();
    deye_ctrl_apply_auto_from(DEYE_SRC_PLAN, DEYE_MODE_FORCE_CHARGE, 3000, 60, 3600, NULL);
    CHECK_I(status().state, DEYE_ST_WAITING);
    deye_ctrl_tick(true);
    CHECK(status().confirmed);
    CHECK_I(status().confirmed_soc, 60);
    uint32_t rev = status().rev;

    CHECK_I(deye_ctrl_retune_charge(3000, 80), ESP_OK);
    CHECK(!status().confirmed);
    CHECK_I(status().state, DEYE_ST_WAITING);
    CHECK(status().pending);
    CHECK(status().rev != rev);
    deye_ctrl_tick(true);
    CHECK(status().confirmed);
    CHECK_I(status().confirmed_soc, 80);
    CHECK(!status().pending);

    /* the same values again are no new version */
    rev = status().rev;
    CHECK_I(deye_ctrl_retune_charge(3000, 80), ESP_OK);
    CHECK_I(status().rev, rev);
    CHECK(status().confirmed);
}

static void test_the_undo_stays_with_its_device(void)
{
    /* 1.3: forced on bus 1 / id 1; after the restart the control target is
     * bus 0. Normal must not be written there on our own. */
    reset_all();
    inverter_normal();
    fake_rtu_bus = 1; fake_rtu_slave = 1;
    deye_ctrl_apply(DEYE_MODE_FORCE_CHARGE, 4000);
    CHECK(fake_rtu_locked);                 /* the target may not move now */
    deye_ctrl_tick(true);

    fake_rtu_keep_regs_reset();
    reset_ctrl();
    fake_rtu_locked = false;
    fake_rtu_bus = 0;                       /* someone enabled a master on bus A */
    deye_ctrl_start();
    CHECK(status().owed);
    CHECK(status().target_moved);
    CHECK_I(status().tgt_bus, 1);
    CHECK(!fake_rtu_locked);                /* so that it CAN be put back */
    fake_time_advance_ms(10000);
    deye_ctrl_tick(false);
    fake_time_advance_ms(60000);
    deye_ctrl_tick(false);
    CHECK_I(fake_rtu_accesses, 0);          /* nothing sent to the wrong device */
    CHECK_I(nvs_store_get_deye_mode(), DEYE_MODE_FORCE_CHARGE);
    /* no new forced mode on top of an undo that belongs elsewhere */
    CHECK_I(deye_ctrl_apply(DEYE_MODE_FORCE_DISCHARGE, 3000), DEYE_ERR_UNDO_OWED);   /* F16: its own code */

    /* The setting is put back: the undo starts by itself. */
    fake_rtu_bus = 1;
    fake_time_advance_ms(10000);
    deye_ctrl_tick(false);
    fake_time_advance_ms(10000);
    deye_ctrl_tick(false);
    CHECK(is_normal());
    CHECK(!status().owed);
    CHECK(!status().target_moved);
    CHECK(!fake_rtu_locked);
    CHECK_I(nvs_store_get_deye_mode(), DEYE_MODE_NORMAL);
}

static void test_normal_by_hand_is_the_way_out_of_a_moved_target(void)
{
    reset_all();
    inverter_normal();
    deye_ctrl_apply(DEYE_MODE_FORCE_CHARGE, 4000);
    deye_ctrl_tick(true);
    fake_rtu_keep_regs_reset();
    reset_ctrl();
    fake_rtu_slave = 7;                     /* the slave id was changed */
    deye_ctrl_start();
    CHECK(status().target_moved);
    /* the automation's Normal is not "a person" */
    deye_ctrl_apply_from(DEYE_SRC_PLAN, DEYE_MODE_NORMAL, 4000, NULL);
    deye_ctrl_tick(true);
    CHECK_I(fake_rtu_accesses, 0);
    CHECK(status().owed);
    deye_ctrl_apply_from(DEYE_SRC_DISPLAY, DEYE_MODE_NORMAL, 4000, NULL);
    deye_ctrl_tick(true);
    CHECK(is_normal());
    CHECK(!status().owed);
}

static void test_the_lock_is_released_only_with_confirmed_normal(void)
{
    reset_all();
    inverter_normal();
    deye_ctrl_apply(DEYE_MODE_FORCE_DISCHARGE, 3000);
    deye_ctrl_tick(true);
    CHECK(fake_rtu_locked);
    fake_rtu_fail_addr = 142;
    deye_ctrl_apply(DEYE_MODE_NORMAL, 3000);
    deye_ctrl_tick(true);
    CHECK(status().owed);
    CHECK(fake_rtu_locked);
    fake_rtu_fail_addr = 0;
    fake_time_advance_ms(10000);
    deye_ctrl_tick(false);
    CHECK(!status().owed);
    CHECK(!fake_rtu_locked);
}

/* ------------------- A2: no order without a device --------------------- */

static const char *fake_ctl_last(void)
{
    static ctl_log_entry_t e[1];
    return ctl_log_get(e, 1) == 1 ? e[0].text : "";
}

static void test_a_forced_order_without_a_control_bus_is_refused(void)
{
    /* Both buses off; a charge command arrives (MQTT). It used to be stored
     * with bus 0xFF and retried by the writer -- and started at whichever
     * inverter was set up during its lifetime. */
    reset_all();
    inverter_normal();
    fake_rtu_bus = -1;
    uint32_t seq0 = deye_ctrl_get_seq(), seq = 77;
    CHECK_I(deye_ctrl_apply_from(DEYE_SRC_MQTT, DEYE_MODE_FORCE_CHARGE, 4000, &seq), ESP_ERR_NOT_FOUND);
    CHECK_I(deye_ctrl_apply_auto_from(DEYE_SRC_PLAN, DEYE_MODE_FORCE_DISCHARGE, 3000, 100, 3600, &seq),
            ESP_ERR_NOT_FOUND);
    CHECK_I(deye_ctrl_apply_sweep_seq(DEYE_MODE_FORCE_DISCHARGE, 500, &seq), ESP_ERR_NOT_FOUND);
    CHECK_I(seq, 77);                               /* no number handed out   */
    CHECK_I(deye_ctrl_get_seq(), seq0);             /* no order placed        */
    CHECK_I(deye_ctrl_get_mode(), DEYE_MODE_NORMAL);
    CHECK_I(nvs_store_get_deye_mode(), DEYE_MODE_NORMAL);   /* nothing stored */
    uint8_t tb = 1, ts = 1;
    nvs_store_get_deye_target(&tb, &ts);
    CHECK_I(tb, 0xFF);
    CHECK_I(s_tgt_bus, 0xFF);
    CHECK(!fake_rtu_locked);                        /* nothing locked         */
    CHECK_I(status().state, DEYE_ST_NONE);
    CHECK(strstr(fake_ctl_last(), "kein Steuerbus") != NULL);

    /* A master is set up while the command "would still run": nothing of it
     * may ever reach that inverter -- not on the quiet ticks, not on a wake. */
    fake_rtu_bus = 0; fake_rtu_slave = 5;
    for (int i = 0; i < 40; i++) {
        fake_time_advance_ms(10000);
        deye_ctrl_tick(false);
    }
    CHECK_I(fake_rtu_accesses, 0);
    deye_ctrl_tick(true);
    CHECK_I(fake_rtu_log_n, 0);
    CHECK(is_normal());

    /* Normal stays possible without a bus ... */
    fake_rtu_bus = -1;
    CHECK_I(deye_ctrl_apply_from(DEYE_SRC_DISPLAY, DEYE_MODE_NORMAL, 4000, NULL), ESP_OK);
    /* ... and with one, a forced mode is bound to it and locked in one step. */
    fake_rtu_bus = 0;
    CHECK_I(deye_ctrl_apply_from(DEYE_SRC_MQTT, DEYE_MODE_FORCE_CHARGE, 4000, &seq), ESP_OK);
    CHECK(fake_rtu_locked);
    CHECK_I(s_tgt_bus, 0);
    CHECK_I(s_tgt_slave, 5);
}

static void test_a_refused_order_gives_back_only_its_own_lock(void)
{
    /* The marker cannot be stored: the lock taken for this order goes ... */
    reset_all();
    inverter_normal();
    fake_nvs_fail = true;
    CHECK_I(deye_ctrl_apply(DEYE_MODE_FORCE_CHARGE, 3000), ESP_FAIL);
    CHECK(!fake_rtu_locked);
    /* ... but not one that belongs to a forced mode still in the inverter. */
    fake_nvs_fail = false;
    CHECK_I(deye_ctrl_apply(DEYE_MODE_FORCE_CHARGE, 3000), ESP_OK);
    deye_ctrl_tick(true);
    fake_nvs_fail = true;
    CHECK_I(deye_ctrl_apply(DEYE_MODE_FORCE_DISCHARGE, 3000), ESP_FAIL);
    CHECK(fake_rtu_locked);
    CHECK_I(deye_ctrl_get_mode(), DEYE_MODE_FORCE_CHARGE);
}

/* ------------- A3: changed charge values are not forgotten ------------- */

static void test_a_failed_charge_retune_is_retried(void)
{
    /* 6 kW to 90 % confirmed; the plan lowers the same block to 3 kW / 60 %.
     * The first write of the new values fails, then the bus is back and
     * nobody sends anything any more. The registers used to stay at 6 kW /
     * 90 % for the rest of the block. */
    reset_all();
    inverter_normal();
    uint32_t seq = 0;
    CHECK_I(deye_ctrl_apply_auto_from(DEYE_SRC_PLAN, DEYE_MODE_FORCE_CHARGE, 6000, 90, 3600, &seq), ESP_OK);
    deye_ctrl_tick(true);
    CHECK(status().confirmed);
    CHECK_I(fake_rtu_reg(128), 120);
    CHECK_I(fake_rtu_reg(166), 90);

    CHECK_I(deye_ctrl_retune_charge_seq(seq, 3000, 60), ESP_OK);
    fake_rtu_keep_regs_reset();
    fake_rtu_write_rc = -1;
    deye_ctrl_tick(true);
    CHECK(!status().confirmed);
    CHECK_I(status().state, DEYE_ST_FAILED);
    CHECK_I(fake_rtu_reg(128), 120);                /* still the old values */
    CHECK_I(fake_rtu_reg(127), 90);

    /* a dead bus on the retry costs reads, no blind write */
    fake_rtu_keep_regs_reset();
    fake_rtu_read_rc = -1;
    fake_time_advance_ms(10000);
    deye_ctrl_tick(false);
    CHECK_I(fake_rtu_log_n, 0);
    CHECK(!status().confirmed);

    /* the bus is back; a quiet tick is all it takes */
    fake_rtu_keep_regs_reset();
    fake_time_advance_ms(10000);
    deye_ctrl_tick(false);
    CHECK_I(fake_rtu_reg(126), 3000);
    CHECK_I(fake_rtu_reg(127), 60);
    CHECK_I(fake_rtu_reg(128), 60);
    for (uint16_t r = 166; r <= 171; r++) CHECK_I(fake_rtu_reg(r), 60);
    for (uint16_t r = 172; r <= 177; r++) CHECK_I(fake_rtu_reg(r), 1);
    CHECK(status().confirmed);
    CHECK_I(status().confirmed_soc, 60);
    CHECK_I(status().confirmed_w, 3000);
    CHECK_I(deye_ctrl_get_seq(), seq);
    /* only what was missing: three charge registers, six SoC set-points */
    CHECK_I(fake_rtu_log_n, 9);
    CHECK_I(fake_rtu_wrote(142), 0);
    CHECK_I(fake_rtu_wrote(172), 0);

    /* and then it is quiet: no bus traffic on the following ticks */
    fake_rtu_keep_regs_reset();
    fake_time_advance_ms(10000);
    deye_ctrl_tick(false);
    CHECK_I(fake_rtu_accesses, 0);
}

static void newer_charge_order_hook(int n, uint16_t addr, bool write)
{
    (void)n; (void)addr; (void)write;
    fake_rtu_on_access = NULL;
    deye_ctrl_apply_auto_from(DEYE_SRC_WEB, DEYE_MODE_FORCE_CHARGE, 5000, 80, 3600, NULL);
}

static void test_a_charge_retry_never_touches_a_newer_order(void)
{
    reset_all();
    inverter_normal();
    uint32_t a = 0;
    deye_ctrl_apply_auto_from(DEYE_SRC_PLAN, DEYE_MODE_FORCE_CHARGE, 6000, 90, 3600, &a);
    deye_ctrl_tick(true);
    CHECK_I(deye_ctrl_retune_charge_seq(a, 3000, 60), ESP_OK);
    fake_rtu_keep_regs_reset();
    fake_rtu_write_rc = -1;
    deye_ctrl_tick(true);

    /* The retry has just read the registers when a person orders another
     * charge. Not one of the plan's old 3 kW / 60 % may be written now. */
    fake_rtu_keep_regs_reset();
    fake_rtu_on_access = newer_charge_order_hook;
    fake_time_advance_ms(10000);
    deye_ctrl_tick(false);
    uint32_t b = deye_ctrl_get_seq();
    CHECK(b != a);
    CHECK_I(fake_rtu_log_n, 0);
    CHECK_I(fake_rtu_reg(128), 120);
    CHECK(!status().confirmed);                     /* the new order is not confirmed by it */

    /* The plan's next retune is for order a: refused, nothing changed. */
    uint32_t rev = status().rev;
    CHECK_I(deye_ctrl_retune_charge_seq(a, 2000, 50), ESP_ERR_INVALID_STATE);
    CHECK_I(deye_ctrl_get_power(), 5000);
    CHECK_I(status().charge_soc, 80);
    CHECK_I(status().rev, rev);

    deye_ctrl_tick(true);                           /* the new order, in full */
    CHECK_I(fake_rtu_reg(128), 100);
    CHECK_I(fake_rtu_reg(127), 80);
    CHECK(status().confirmed);
    CHECK_I(deye_ctrl_retune_charge_seq(b, 2000, 50), ESP_OK);
    CHECK_I(deye_ctrl_get_power(), 2000);
    /* not in a discharge, not in Normal */
    deye_ctrl_apply(DEYE_MODE_FORCE_DISCHARGE, 3000);
    CHECK_I(deye_ctrl_retune_charge_seq(deye_ctrl_get_seq(), 2000, 50), ESP_ERR_INVALID_STATE);
}

/* ------- D4: requested, read back, and when the meter looked ----------- */

#include "sls_guard.h"
#define D4_MAX  (35.0f * 3.0f * 230.0f * 0.9f)
static sls_guard_state_t g_st;

/* The guard as modbus_tcp.c runs it, against this suite's register file. */
static sls_decision_t guard_tick(float export_w, uint32_t sample_ms)
{
    uint32_t now = (uint32_t)(fake_now_us / 1000);
    /* One snapshot, as modbus_tcp.c takes it (F08). */
    deye_power_snap_t s;
    deye_ctrl_power_snapshot(&s);
    sls_feedback_t fb = { .confirmed = s.confirmed, .confirmed_w = s.confirmed_w, .conf_age_ms = s.conf_age_ms };
    fb.sample_age_ms = now - sample_ms;
    sls_guard_bind(&g_st, s.seq);
    sls_decision_t d = sls_guard_decide_fb(export_w, D4_MAX, s.power_w, s.user_power_w, now, DEYE_POWER_MIN,
                                           &g_st, &fb);
    if (d.write) deye_ctrl_set_throttled(s.seq, s.rev, d.target_w);
    return d;
}

static void d4_discharge_8k(void)
{
    reset_all();
    inverter_normal();
    memset(&g_st, 0, sizeof(g_st));
    deye_ctrl_apply(DEYE_MODE_FORCE_DISCHARGE, 8000);
    deye_ctrl_tick(true);
    fake_time_advance_ms(5000);
}

static void test_requested_and_confirmed_power_are_told_apart(void)
{
    int w = 0; uint32_t age = 0;
    reset_all();
    inverter_normal();
    CHECK(!deye_ctrl_get_power_confirmed(&w, &age));        /* Normal */
    CHECK_I(w, -1);
    CHECK(age == UINT32_MAX);
    deye_ctrl_apply(DEYE_MODE_FORCE_DISCHARGE, 8000);
    CHECK(!deye_ctrl_get_power_confirmed(&w, &age));        /* queued */
    CHECK_I(w, -1);
    deye_ctrl_tick(true);
    fake_time_advance_ms(5000);
    CHECK(deye_ctrl_get_power_confirmed(&w, &age));
    CHECK_I(w, 8000);
    CHECK_I(age, 5000);

    throttle(6000);
    CHECK(!deye_ctrl_get_power_confirmed(&w, &age));        /* asked, not written */
    CHECK_I(w, 8000);                                       /* the inverter still has this */
    CHECK_I(deye_ctrl_get_power(), 6000);
    fake_rtu_write_rc = -1;
    deye_ctrl_tick(true);
    CHECK(!deye_ctrl_get_power_confirmed(&w, &age));        /* refused: still 8000 */
    CHECK_I(w, 8000);
    fake_rtu_write_rc = 0;
    fake_time_advance_ms(10000);
    deye_ctrl_tick(false);
    fake_time_advance_ms(300);
    CHECK(deye_ctrl_get_power_confirmed(&w, &age));
    CHECK_I(w, 6000);
    CHECK_I(age, 300);
    CHECK(deye_ctrl_get_power_confirmed(NULL, NULL));
}

static void test_the_same_excess_is_not_corrected_twice(void)
{
    /* 8 kW confirmed, the meter shows 2.5 kW over the fuse. The guard asks
     * for 5.5 kW -- and the write is slow. The same meter value is put in
     * front of it again and again: it used to go on to 3 kW and further. */
    d4_discharge_8k();
    uint32_t sample = (uint32_t)(fake_now_us / 1000);
    sls_decision_t d = guard_tick(D4_MAX + 2500.0f, sample);
    CHECK(d.write);
    CHECK_I(deye_ctrl_get_power(), 5500);
    CHECK_I(fake_rtu_reg(143), 8000);               /* not in the inverter yet */
    for (int i = 0; i < 6; i++) {
        fake_time_advance_ms(800);
        d = guard_tick(D4_MAX + 2500.0f, sample);
        CHECK(!d.write);
        CHECK(d.waiting);
    }
    CHECK_I(deye_ctrl_get_power(), 5500);

    /* The write lands. The meter value is still the one from BEFORE it: it
     * says nothing about 5.5 kW. */
    deye_ctrl_tick(true);
    CHECK_I(fake_rtu_reg(143), 5500);
    fake_time_advance_ms(800);
    d = guard_tick(D4_MAX + 2500.0f, sample);
    CHECK(!d.write);
    CHECK(d.old_sample);
    CHECK_I(deye_ctrl_get_power(), 5500);

    /* A sample taken after the confirmation counts: still 2.1 kW over. */
    sample = (uint32_t)(fake_now_us / 1000);
    fake_time_advance_ms(200);
    d = guard_tick(D4_MAX + 2100.0f, sample);
    CHECK(d.write);
    CHECK_I(deye_ctrl_get_power(), 3000);           /* 5500 - 2100, to the step */
    CHECK_I(deye_ctrl_get_user_power(), 8000);
}

static void test_an_unconfirmed_throttle_is_waited_for_but_not_forever(void)
{
    d4_discharge_8k();
    uint32_t t0 = (uint32_t)(fake_now_us / 1000);
    guard_tick(D4_MAX + 2500.0f, t0);
    CHECK_I(deye_ctrl_get_power(), 5500);
    fake_rtu_write_rc = -1;                         /* the inverter takes nothing */
    deye_ctrl_tick(true);
    CHECK_I(fake_rtu_reg(143), 8000);

    /* fresh samples, the same excess: it belongs to the 8 kW still in force */
    for (int i = 0; i < 5; i++) {
        fake_time_advance_ms(800);
        sls_decision_t d = guard_tick(D4_MAX + 2500.0f, (uint32_t)(fake_now_us / 1000));
        CHECK(!d.write);
    }
    CHECK_I(deye_ctrl_get_power(), 5500);

    /* The excess GROWS past what the pending step covers: answered at once,
     * from the power the inverter last confirmed (8000 - 4200 -> 3500) --
     * and once only. */
    fake_time_advance_ms(800);
    sls_decision_t d = guard_tick(D4_MAX + 4200.0f, (uint32_t)(fake_now_us / 1000));
    CHECK(d.write);
    CHECK_I(deye_ctrl_get_power(), 3500);
    fake_time_advance_ms(800);
    d = guard_tick(D4_MAX + 4200.0f, (uint32_t)(fake_now_us / 1000));
    CHECK(!d.write);
    CHECK_I(deye_ctrl_get_power(), 3500);

    /* Still unconfirmed after SLS_CONFIRM_WAIT_MS: the wait ends and the
     * guard reduces from the request again, as it did before -- the lower,
     * protective value. */
    while ((uint32_t)(fake_now_us / 1000) - t0 < SLS_CONFIRM_WAIT_MS) fake_time_advance_ms(800);
    d = guard_tick(D4_MAX + 4200.0f, (uint32_t)(fake_now_us / 1000));
    CHECK(d.write);
    CHECK(d.gave_up);
    CHECK_I(deye_ctrl_get_power(), DEYE_POWER_MIN);
    CHECK_I(deye_ctrl_get_user_power(), 8000);
}

static void test_the_normal_preview_reads_and_writes_nothing(void)
{
    /* 4.1: what would "Normal" change? */
    reset_all();
    inverter_normal();
    fake_rtu_set_reg(168, 35);              /* the owner's own window 3 */
    deye_normal_row_t rows[DEYE_NORMAL_ROWS];
    CHECK_I(deye_ctrl_normal_preview(rows, DEYE_NORMAL_ROWS), DEYE_NORMAL_ROWS);
    int diff = 0;
    for (int i = 0; i < DEYE_NORMAL_ROWS; i++) {
        CHECK(rows[i].known);
        if (rows[i].have != rows[i].normal) { diff++; CHECK_I(rows[i].reg, 168); CHECK_I(rows[i].have, 35); CHECK_I(rows[i].normal, 13); }
    }
    CHECK_I(diff, 1);
    CHECK_I(fake_rtu_log_n, 0);
    fake_rtu_read_rc = -1;
    CHECK_I(deye_ctrl_normal_preview(rows, DEYE_NORMAL_ROWS), -1);
}

/* --------------------- the operator's own Normal profile ------------------- */

/* The serial number as the inverter holds it: ten characters in 3..7. */
static void inverter_serial(const char *sn)
{
    for (int i = 0; i < 5; i++)
        fake_rtu_set_reg((uint16_t)(3 + i), (uint16_t)(((uint8_t)sn[2 * i] << 8) | (uint8_t)sn[2 * i + 1]));
}

/* The inverter with the operator's own settings: 35 % in window 3, a lower
 * sell limit. */
static void inverter_own(void)
{
    inverter_normal();
    fake_rtu_set_reg(168, 35);
    fake_rtu_set_reg(143, 8000);
}

static bool is_own(void)
{
    if (fake_rtu_reg(142) != 2 || fake_rtu_reg(143) != 8000) return false;
    if (fake_rtu_reg(126) != 5000 || fake_rtu_reg(127) != 10 || fake_rtu_reg(128) != 40) return false;
    for (uint16_t r = 166; r <= 171; r++) if (fake_rtu_reg(r) != (r == 168 ? 35 : 13)) return false;
    for (uint16_t r = 172; r <= 177; r++) if (fake_rtu_reg(r) != 0) return false;
    return true;
}

/* Read from the device and confirm that very read. */
static int take_over(void)
{
    static deye_nprof_read_t rd;
    int e = deye_ctrl_nprof_read(&rd);
    if (e) return e;
    return deye_ctrl_nprof_save(rd.token);
}

static deye_nprof_status_t np_status(void)
{
    deye_nprof_status_t st;
    deye_ctrl_nprof_status(&st);
    return st;
}

static void test_a_profile_is_taken_only_from_a_complete_read(void)
{
    reset_all();
    inverter_own();
    static deye_nprof_read_t rd;
    /* one register of the 17 does not answer (block reads refused, then the
     * single read of the 9th access dies with everything after it) */
    fake_rtu_no_block = true;
    fake_rtu_fail_from = 9;
    CHECK_I(deye_ctrl_nprof_read(&rd), DEYE_NPE_READ);
    CHECK_I(rd.token, 0);
    CHECK_I(rd.n, DEYE_NORMAL_ROWS);
    CHECK(rd.row[0].known);                         /* 142 was read ...             */
    CHECK_I(rd.row[5].verdict, DEYE_NPV_UNREAD);    /* ... the windows were not     */
    CHECK_I(deye_ctrl_nprof_save(rd.token), DEYE_NPE_TOKEN);
    CHECK_I(deye_ctrl_nprof_save(12345), DEYE_NPE_TOKEN);
    CHECK_I(fake_nprof_len, 0);
    CHECK(!np_status().stored);
    CHECK_I(fake_rtu_log_n, 0);                     /* and nothing was written      */

    /* the complete read is shown first and stored only on confirmation */
    fake_rtu_keep_regs_reset();
    CHECK_I(deye_ctrl_nprof_read(&rd), DEYE_NPE_OK);
    CHECK(rd.token != 0);
    CHECK_I(fake_nprof_len, 0);
    CHECK(!np_status().stored);
    CHECK_I(rd.row[7].reg, 168);
    CHECK_I(rd.row[7].have, 35);
    CHECK_I(rd.row[7].fixed, 13);
    CHECK_I(rd.row[7].store, 35);
    CHECK_I(rd.sn[0], 0);                           /* this inverter answers no serial */
    CHECK_I(deye_ctrl_nprof_save(rd.token), DEYE_NPE_OK);
    CHECK_I(fake_nprof_len, 48);
    CHECK_I(fake_nprof_blob[0], 1);                 /* the version byte             */
    CHECK(np_status().stored);
    CHECK_I(np_status().why, DEYE_NP_PERSONAL);
    CHECK_I(np_status().prof.val[7], 35);
    CHECK_I(fake_rtu_log_n, 0);
    /* one confirmation, one save */
    CHECK_I(deye_ctrl_nprof_save(rd.token), DEYE_NPE_TOKEN);
}

static void test_a_value_outside_its_range_refuses_the_whole_profile(void)
{
    static deye_nprof_read_t rd;
    static const struct { uint16_t reg, val; int row; } BAD[] = {
        { 142, 3, 0 },      /* Selling First: a forcing mode                    */
        { 142, 1, 0 },      /* a mode this firmware does not know as normal     */
        { 143, 20001, 1 },
        { 128, 401, 4 },
        { 127, 101, 3 },
        { 168, 4, 7 },      /* SoC limits 5..100                                */
        { 171, 101, 10 },
        { 174, 2, 13 },     /* a grid-charge flag is 0 or 1                     */
    };
    for (size_t i = 0; i < sizeof(BAD) / sizeof(BAD[0]); i++) {
        reset_all();
        inverter_own();
        fake_rtu_set_reg(BAD[i].reg, BAD[i].val);
        CHECK_I(deye_ctrl_nprof_read(&rd), DEYE_NPE_RANGE);
        CHECK_I(rd.row[BAD[i].row].verdict, DEYE_NPV_RANGE);
        CHECK_I(rd.token, 0);
        CHECK_I(deye_ctrl_nprof_save(rd.token), DEYE_NPE_TOKEN);
        CHECK_I(fake_nprof_len, 0);
    }
    /* Grid charge found ON is not copied: shown, and stored as off. */
    reset_all();
    inverter_own();
    fake_rtu_set_reg(173, 1);
    CHECK_I(deye_ctrl_nprof_read(&rd), DEYE_NPE_OK);
    CHECK_I(rd.row[12].verdict, DEYE_NPV_FORCED_OFF);
    CHECK_I(rd.row[12].have, 1);
    CHECK_I(rd.row[12].store, 0);
    CHECK_I(deye_ctrl_nprof_save(rd.token), DEYE_NPE_OK);
    for (int i = NP_GRID_FIRST; i < DEYE_NORMAL_ROWS; i++) CHECK_I(np_status().prof.val[i], 0);
}

static void test_no_profile_is_taken_while_anything_of_ours_is_in_the_inverter(void)
{
    static deye_nprof_read_t rd;
    /* a forced mode is in force */
    reset_all();
    inverter_own();
    deye_ctrl_apply(DEYE_MODE_FORCE_CHARGE, 4000);
    deye_ctrl_tick(true);
    fake_rtu_keep_regs_reset();
    CHECK_I(deye_ctrl_nprof_read(&rd), DEYE_NPE_FORCED);
    CHECK_I(fake_rtu_accesses, 0);
    /* Normal ordered, not yet written: the marker says a forced mode may
     * still be in the inverter */
    deye_ctrl_apply(DEYE_MODE_NORMAL, 4000);
    CHECK_I(deye_ctrl_nprof_read(&rd), DEYE_NPE_OWED);
    /* Normal owed: the write failed */
    fake_rtu_write_rc = -1;
    deye_ctrl_tick(true);
    CHECK(status().owed);
    fake_rtu_keep_regs_reset();
    CHECK_I(deye_ctrl_nprof_read(&rd), DEYE_NPE_OWED);
    CHECK_I(fake_rtu_accesses, 0);
    /* a restart that found the marker: owed as well */
    reset_ctrl();
    deye_ctrl_start();
    CHECK_I(deye_ctrl_nprof_read(&rd), DEYE_NPE_OWED);
    /* ... to a device that is no longer the target */
    reset_ctrl();
    fake_rtu_slave = 7;
    deye_ctrl_start();
    CHECK_I(deye_ctrl_nprof_read(&rd), DEYE_NPE_MOVED);
    CHECK_I(fake_nprof_len, 0);

    /* Normal ordered after a boot without a marker, not yet written */
    reset_all();
    inverter_own();
    deye_ctrl_apply(DEYE_MODE_NORMAL, 4000);
    CHECK_I(deye_ctrl_nprof_read(&rd), DEYE_NPE_PENDING);
    CHECK_I(fake_rtu_accesses, 0);
    deye_ctrl_tick(true);
    CHECK_I(deye_ctrl_nprof_read(&rd), DEYE_NPE_OK);

    /* no control bus at all */
    reset_all();
    fake_rtu_bus = -1;
    CHECK_I(deye_ctrl_nprof_read(&rd), DEYE_NPE_NO_BUS);
    /* the store in its recovery state: whether Normal is owed is unknown */
    reset_all();
    inverter_own();
    fake_nvs_degraded = true;
    CHECK_I(deye_ctrl_nprof_read(&rd), DEYE_NPE_DEGRADED);
    fake_nvs_degraded = false;

    /* a forced order arriving WHILE the registers are read */
    reset_all();
    inverter_own();
    fake_rtu_on_access = NULL;
    deye_ctrl_nprof_read(&rd);
    uint32_t tok = rd.token;
    CHECK(tok != 0);
    /* ... or between the read and its confirmation: the read is void */
    deye_ctrl_apply(DEYE_MODE_FORCE_DISCHARGE, 3000);
    CHECK_I(deye_ctrl_nprof_save(tok), DEYE_NPE_FORCED);
    deye_ctrl_tick(true);
    deye_ctrl_apply(DEYE_MODE_NORMAL, 3000);
    deye_ctrl_tick(true);
    CHECK(status().confirmed);
    CHECK_I(deye_ctrl_nprof_save(tok), DEYE_NPE_CHANGED);   /* Normal again, but not the state that was read */
    CHECK_I(fake_nprof_len, 0);
}

static void order_during_read(int n, uint16_t addr, bool write)
{
    (void)addr; (void)write;
    if (n != 2) return;
    fake_rtu_on_access = NULL;
    deye_ctrl_apply(DEYE_MODE_FORCE_CHARGE, 3000);
}

static void test_an_order_placed_during_the_read_voids_it(void)
{
    reset_all();
    inverter_own();
    static deye_nprof_read_t rd;
    fake_rtu_on_access = order_during_read;
    CHECK_I(deye_ctrl_nprof_read(&rd), DEYE_NPE_FORCED);
    CHECK_I(rd.token, 0);
    CHECK_I(fake_nprof_len, 0);
}

static void test_a_save_needs_the_token_of_the_read_just_shown(void)
{
    reset_all();
    inverter_own();
    static deye_nprof_read_t r1, r2;
    CHECK_I(deye_ctrl_nprof_read(&r1), DEYE_NPE_OK);
    CHECK_I(deye_ctrl_nprof_save(0), DEYE_NPE_TOKEN);
    CHECK_I(deye_ctrl_nprof_save(r1.token ^ 1u), DEYE_NPE_TOKEN);
    CHECK_I(fake_nprof_len, 0);
    /* a second read -- other values -- makes the first one stale */
    fake_rtu_set_reg(169, 50);
    CHECK_I(deye_ctrl_nprof_read(&r2), DEYE_NPE_OK);
    CHECK(r2.token != r1.token);
    CHECK_I(deye_ctrl_nprof_save(r1.token), DEYE_NPE_TOKEN);
    CHECK_I(fake_nprof_len, 0);
    /* even the SAME values read again carry another token */
    CHECK_I(deye_ctrl_nprof_read(&r1), DEYE_NPE_OK);
    CHECK(r2.token != r1.token);
    /* a failed read leaves nothing to confirm */
    fake_rtu_read_rc = -1;
    CHECK_I(deye_ctrl_nprof_read(&r2), DEYE_NPE_READ);
    fake_rtu_read_rc = 0;
    CHECK_I(deye_ctrl_nprof_save(r1.token), DEYE_NPE_TOKEN);
    /* too old */
    CHECK_I(deye_ctrl_nprof_read(&r1), DEYE_NPE_OK);
    fake_time_advance_ms(DEYE_NPROF_TOKEN_MAX_S * 1000u + 1000u);
    CHECK_I(deye_ctrl_nprof_save(r1.token), DEYE_NPE_STALE);
    /* the target moved between read and confirmation */
    CHECK_I(deye_ctrl_nprof_read(&r1), DEYE_NPE_OK);
    fake_rtu_slave = 9;
    CHECK_I(deye_ctrl_nprof_save(r1.token), DEYE_NPE_CHANGED);
    fake_rtu_slave = 1;
    /* NVS refuses: reported, the fixed profile stays */
    CHECK_I(deye_ctrl_nprof_read(&r1), DEYE_NPE_OK);
    fake_nvs_fail = true;
    CHECK_I(deye_ctrl_nprof_save(r1.token), DEYE_NPE_STORE);
    fake_nvs_fail = false;
    CHECK(!np_status().stored);
    CHECK_I(fake_nprof_len, 0);
    CHECK_I(deye_ctrl_nprof_save(r1.token), DEYE_NPE_OK);
    CHECK_I(np_status().prof.val[8], 50);
}

static void test_normal_with_the_own_profile_confirms_exactly_those_registers(void)
{
    /* 4.1 Prüffall: 35 % stored for this Deye; forced charge, then Normal. */
    reset_all();
    inverter_own();
    CHECK_I(take_over(), DEYE_NPE_OK);
    deye_ctrl_apply(DEYE_MODE_FORCE_CHARGE, 4000);
    deye_ctrl_tick(true);
    CHECK_I(fake_rtu_reg(168), 99);
    CHECK_I(fake_rtu_reg(172), 1);
    /* a discharge in between writes ITS values (windows back to 13 %) */
    deye_ctrl_apply(DEYE_MODE_FORCE_DISCHARGE, 3000);
    deye_ctrl_tick(true);
    CHECK_I(fake_rtu_reg(142), 3);
    CHECK_I(fake_rtu_reg(168), 13);
    fake_rtu_keep_regs_reset();

    deye_ctrl_apply(DEYE_MODE_NORMAL, 4000);
    deye_ctrl_tick(true);
    CHECK(is_own());
    CHECK(!is_normal());
    deye_ctrl_status_t st = status();
    CHECK(st.confirmed);
    CHECK_I(st.checked, 17);
    CHECK_I(st.failed, 0);
    CHECK(!st.owed);
    CHECK_I(nvs_store_get_deye_mode(), DEYE_MODE_NORMAL);
    CHECK(!fake_rtu_locked);
    /* 142 before 143, as with the fixed profile */
    CHECK_I(fake_rtu_log[0].addr, 142);
    CHECK_I(fake_rtu_log[1].addr, 143);
    CHECK_I(fake_rtu_log[1].val, 8000);
    CHECK_I(np_status().last_why, DEYE_NP_PERSONAL);

    /* the preview shows the same profile, and an inverter that holds it
     * costs no write */
    fake_rtu_keep_regs_reset();
    deye_normal_row_t rows[DEYE_NORMAL_ROWS];
    uint8_t why = 0xFF;
    CHECK_I(deye_ctrl_normal_preview_why(rows, DEYE_NORMAL_ROWS, &why), DEYE_NORMAL_ROWS);
    CHECK_I(why, DEYE_NP_PERSONAL);
    for (int i = 0; i < DEYE_NORMAL_ROWS; i++) CHECK_I(rows[i].have, rows[i].normal);
    deye_ctrl_apply(DEYE_MODE_NORMAL, 4000);
    deye_ctrl_tick(true);
    CHECK_I(fake_rtu_log_n, 0);
    CHECK(status().confirmed);
}

static void test_a_failed_own_normal_stays_owed_and_is_retried(void)
{
    reset_all();
    inverter_own();
    CHECK_I(take_over(), DEYE_NPE_OK);
    deye_ctrl_apply(DEYE_MODE_FORCE_CHARGE, 4000);
    deye_ctrl_tick(true);
    fake_rtu_keep_regs_reset();
    fake_rtu_deaf_addr = 168;               /* the one register that differs from the fixed profile */
    deye_ctrl_apply(DEYE_MODE_NORMAL, 4000);
    deye_ctrl_tick(true);
    CHECK(status().owed);
    CHECK_I(status().fail_reg, 168);
    CHECK(nvs_store_get_deye_mode() != DEYE_MODE_NORMAL);
    fake_rtu_deaf_addr = 0;
    fake_time_advance_ms(DEYE_OWED_FAST_MS + 100);
    deye_ctrl_tick(false);
    CHECK(!status().owed);
    CHECK(is_own());
}

static void test_another_target_gets_the_fixed_profile(void)
{
    reset_all();
    inverter_own();
    CHECK_I(take_over(), DEYE_NPE_OK);
    CHECK_I(np_status().prof.bus, 0);
    CHECK_I(np_status().prof.slave, 1);

    /* the control target becomes another slave id: inverter B */
    fake_rtu_slave = 7;
    CHECK_I(np_status().why, DEYE_NP_BINDING);
    CHECK(np_status().stored);              /* kept, for when the target is back */
    deye_ctrl_apply(DEYE_MODE_FORCE_CHARGE, 4000);
    deye_ctrl_tick(true);
    deye_ctrl_apply(DEYE_MODE_NORMAL, 4000);
    deye_ctrl_tick(true);
    CHECK(is_normal());
    CHECK(status().confirmed);
    CHECK_I(np_status().last_why, DEYE_NP_BINDING);

    /* another bus */
    fake_rtu_slave = 1;
    fake_rtu_bus = 1;
    CHECK_I(np_status().why, DEYE_NP_BINDING);
    /* back at the device it was taken from */
    fake_rtu_bus = 0;
    CHECK_I(np_status().why, DEYE_NP_PERSONAL);
    deye_ctrl_apply(DEYE_MODE_NORMAL, 4000);
    deye_ctrl_tick(true);
    CHECK(is_own());
}

static void test_the_serial_number_binds_the_profile_to_one_inverter(void)
{
    reset_all();
    inverter_own();
    inverter_serial("2301234567");
    static deye_nprof_read_t rd;
    CHECK_I(deye_ctrl_nprof_read(&rd), DEYE_NPE_OK);
    CHECK(strcmp(rd.sn, "2301234567") == 0);
    CHECK_I(deye_ctrl_nprof_save(rd.token), DEYE_NPE_OK);
    CHECK(strcmp(np_status().prof.sn, "2301234567") == 0);

    /* same bus, same address, ANOTHER inverter behind it */
    inverter_serial("2309999999");
    deye_ctrl_apply(DEYE_MODE_FORCE_CHARGE, 4000);
    deye_ctrl_tick(true);
    deye_ctrl_apply(DEYE_MODE_NORMAL, 4000);
    deye_ctrl_tick(true);
    CHECK(is_normal());
    CHECK(status().confirmed);
    CHECK_I(np_status().last_why, DEYE_NP_SERIAL);
    deye_normal_row_t rows[DEYE_NORMAL_ROWS];
    uint8_t why = 0;
    deye_ctrl_normal_preview_why(rows, DEYE_NORMAL_ROWS, &why);
    CHECK_I(why, DEYE_NP_SERIAL);
    CHECK_I(rows[7].normal, 13);

    /* the right one again */
    inverter_serial("2301234567");
    deye_ctrl_apply(DEYE_MODE_NORMAL, 4000);
    deye_ctrl_tick(true);
    CHECK(is_own());
    CHECK_I(np_status().last_why, DEYE_NP_PERSONAL);

    /* a serial that no longer answers plain characters: not confirmed -> fixed */
    fake_rtu_set_reg(5, 0);
    deye_ctrl_apply(DEYE_MODE_NORMAL, 4000);
    deye_ctrl_tick(true);
    CHECK(is_normal());
    CHECK_I(np_status().last_why, DEYE_NP_SERIAL_UNREAD);
}

static void test_the_profile_can_be_deleted_at_any_time(void)
{
    reset_all();
    inverter_own();
    CHECK_I(take_over(), DEYE_NPE_OK);
    deye_ctrl_apply(DEYE_MODE_FORCE_CHARGE, 4000);
    deye_ctrl_tick(true);
    /* during the forced mode */
    int before = fake_rtu_accesses;
    CHECK_I(deye_ctrl_nprof_delete(), DEYE_NPE_OK);
    CHECK_I(fake_rtu_accesses, before);     /* no bus access */
    CHECK_I(fake_nprof_len, 0);
    CHECK(!np_status().stored);
    CHECK_I(np_status().why, DEYE_NP_NONE);
    CHECK_I(deye_ctrl_get_mode(), DEYE_MODE_FORCE_CHARGE);
    deye_ctrl_apply(DEYE_MODE_NORMAL, 4000);
    deye_ctrl_tick(true);
    CHECK(is_normal());
    CHECK(status().confirmed);
    /* deleting nothing is no error; a failed erase keeps the profile */
    CHECK_I(deye_ctrl_nprof_delete(), DEYE_NPE_OK);
    inverter_own();
    CHECK_I(take_over(), DEYE_NPE_OK);
    fake_nvs_fail = true;
    CHECK_I(deye_ctrl_nprof_delete(), DEYE_NPE_STORE);
    fake_nvs_fail = false;
    CHECK(np_status().stored);
}

static void test_a_restart_with_normal_owed_uses_the_right_profile(void)
{
    /* 4.1 Prüffall: forced charge, restart, confirmed return -> 35 % again. */
    reset_all();
    inverter_own();
    CHECK_I(take_over(), DEYE_NPE_OK);
    deye_ctrl_apply(DEYE_MODE_FORCE_CHARGE, 4000);
    deye_ctrl_tick(true);
    CHECK_I(fake_rtu_reg(168), 99);
    fake_rtu_keep_regs_reset();
    reset_ctrl();                           /* the display restarts, NVS and inverter stay */
    deye_ctrl_start();
    CHECK(status().owed);
    CHECK(np_status().stored);
    fake_time_advance_ms(9000);
    deye_ctrl_tick(false);
    CHECK(is_own());
    CHECK(!status().owed);
    CHECK_I(nvs_store_get_deye_mode(), DEYE_MODE_NORMAL);

    /* The same restart with the target changed: nothing is sent on our own,
     * and Normal by hand to the device configured NOW is the fixed profile. */
    deye_ctrl_apply(DEYE_MODE_FORCE_CHARGE, 4000);
    deye_ctrl_tick(true);
    fake_rtu_keep_regs_reset();
    reset_ctrl();
    fake_rtu_slave = 7;
    deye_ctrl_start();
    fake_time_advance_ms(9000);
    deye_ctrl_tick(false);
    CHECK_I(fake_rtu_accesses, 0);
    deye_ctrl_apply_from(DEYE_SRC_WEB, DEYE_MODE_NORMAL, 4000, NULL);
    deye_ctrl_tick(true);
    CHECK(is_normal());
    CHECK_I(np_status().last_why, DEYE_NP_BINDING);

    /* The same restart with the store in its recovery state: fixed profile
     * (here by hand -- nothing is known to be owed then). */
    reset_all();
    inverter_own();
    CHECK_I(take_over(), DEYE_NPE_OK);
    deye_ctrl_apply(DEYE_MODE_FORCE_CHARGE, 4000);
    deye_ctrl_tick(true);
    reset_ctrl();
    fake_nvs_degraded = true;
    fake_deye_nvs_set(0, 0);                /* a degraded store answers its defaults */
    deye_ctrl_start();
    CHECK_I(np_status().why, DEYE_NP_DEGRADED);
    deye_ctrl_apply(DEYE_MODE_NORMAL, 4000);
    deye_ctrl_tick(true);
    CHECK(is_normal());
    CHECK_I(deye_ctrl_nprof_delete(), DEYE_NPE_DEGRADED);
    fake_nvs_degraded = false;
}

static void test_a_stored_record_this_firmware_does_not_know_is_ignored(void)
{
    reset_all();
    inverter_own();
    CHECK_I(take_over(), DEYE_NPE_OK);
    /* a newer firmware's layout */
    fake_nprof_blob[0] = 2;
    reset_ctrl();
    deye_ctrl_start();
    CHECK(!np_status().stored);
    CHECK_I(np_status().why, DEYE_NP_UNKNOWN);
    CHECK_I(fake_nprof_len, 48);            /* left in NVS for the firmware that knows it */
    deye_ctrl_apply(DEYE_MODE_NORMAL, 4000);
    deye_ctrl_tick(true);
    CHECK(is_normal());
    /* our version, but a value that could force the inverter: never written */
    fake_nprof_blob[0] = 1;
    nprof_blob_t b;
    memcpy(&b, fake_nprof_blob, sizeof(b));
    b.val[0] = 3;                           /* Selling First */
    b.val[12] = 1;                          /* grid charge   */
    memcpy(fake_nprof_blob, &b, sizeof(b));
    reset_ctrl();
    deye_ctrl_start();
    CHECK_I(np_status().why, DEYE_NP_UNKNOWN);
    inverter_own();
    deye_ctrl_apply(DEYE_MODE_NORMAL, 4000);
    deye_ctrl_tick(true);
    CHECK(is_normal());
}

/* Field by field: the struct has a padding byte. */
static bool np_same(const deye_nprof_t *a, const deye_nprof_t *b)
{
    return a->bus == b->bus && a->slave == b->slave &&
           strncmp(a->sn, b->sn, sizeof(a->sn)) == 0 &&
           memcmp(a->val, b->val, sizeof(a->val)) == 0;
}

static void test_a_backup_brings_the_profile_back_only_to_its_own_target(void)
{
    reset_all();
    inverter_own();
    deye_nprof_t p;
    CHECK(!deye_ctrl_nprof_export(&p));
    CHECK_I(take_over(), DEYE_NPE_OK);
    CHECK(deye_ctrl_nprof_export(&p));
    CHECK_I(p.bus, 0);
    CHECK_I(p.slave, 1);
    CHECK_I(p.val[7], 35);
    CHECK_I(deye_ctrl_nprof_delete(), DEYE_NPE_OK);

    /* another device: slave id 7 is its control target, or another bus, or
     * it has no control bus at all */
    CHECK_I(deye_ctrl_nprof_import(&p, 0, 7, true), DEYE_NPE_BINDING);
    CHECK_I(deye_ctrl_nprof_import(&p, 0, 7, false), DEYE_NPE_BINDING);
    CHECK_I(deye_ctrl_nprof_import(&p, 1, 1, false), DEYE_NPE_BINDING);
    CHECK_I(deye_ctrl_nprof_import(&p, -1, 0, false), DEYE_NPE_BINDING);
    CHECK_I(fake_nprof_len, 0);
    /* a hand-edited file */
    deye_nprof_t bad = p;
    bad.val[0] = 3;
    CHECK_I(deye_ctrl_nprof_import(&bad, 0, 1, false), DEYE_NPE_RANGE);
    bad = p; bad.val[13] = 1;
    CHECK_I(deye_ctrl_nprof_import(&bad, 0, 1, false), DEYE_NPE_RANGE);
    bad = p; bad.val[6] = 200;
    CHECK_I(deye_ctrl_nprof_import(&bad, 0, 1, false), DEYE_NPE_RANGE);
    bad = p; memcpy(bad.sn, "23\"1234567", DEYE_NPROF_SN_LEN);     /* a serial is ten plain characters */
    CHECK_I(deye_ctrl_nprof_import(&bad, 0, 1, false), DEYE_NPE_RANGE);
    CHECK_I(fake_nprof_len, 0);
    /* the check alone stores nothing */
    CHECK_I(deye_ctrl_nprof_import(&p, 0, 1, true), DEYE_NPE_OK);
    CHECK_I(fake_nprof_len, 0);
    CHECK_I(deye_ctrl_nprof_import(&p, 0, 1, false), DEYE_NPE_OK);
    CHECK(np_status().stored);
    CHECK_I(np_status().why, DEYE_NP_PERSONAL);

    /* A profile the import skips leaves the stored one exactly as it is ... */
    deye_nprof_t other = p, now;
    other.slave = 9; other.val[7] = 60;
    CHECK_I(deye_ctrl_nprof_import(&other, 0, 1, false), DEYE_NPE_BINDING);
    bad = p; bad.val[7] = 4;
    CHECK_I(deye_ctrl_nprof_import(&bad, 0, 1, false), DEYE_NPE_RANGE);
    CHECK(deye_ctrl_nprof_export(&now));
    CHECK(np_same(&now, &p));
    /* ... one it takes replaces it (there is one profile, not one per device) */
    other = p; other.val[7] = 60;
    CHECK_I(deye_ctrl_nprof_import(&other, 0, 1, false), DEYE_NPE_OK);
    CHECK(deye_ctrl_nprof_export(&now));
    CHECK_I(now.val[7], 60);
    /* ... and a failed write keeps the old one */
    fake_nvs_fail = true;
    CHECK_I(deye_ctrl_nprof_import(&p, 0, 1, false), DEYE_NPE_STORE);
    fake_nvs_fail = false;
    CHECK(deye_ctrl_nprof_export(&now));
    CHECK_I(now.val[7], 60);
}

/* The RTU configuration as NVS holds it: one enabled master (-1 = none). */
static void stored_rtu(int master_bus, uint8_t slave_id)
{
    mb_rtu_cfg_t c;
    memset(&c, 0, sizeof(c));
    c.bus[0].role = MB_RTU_SLAVE;
    c.bus[1].role = MB_RTU_SLAVE;
    if (master_bus >= 0) {
        c.bus[master_bus].enabled  = 1;
        c.bus[master_bus].role     = MB_RTU_MASTER;
        c.bus[master_bus].slave_id = slave_id;
        c.bus[master_bus].baud     = 9600;
    }
    CHECK_I(nvs_store_set_mb_rtu(&c, sizeof(c)), ESP_OK);
}

static void test_a_restored_profile_is_judged_against_the_stored_rtu_target(void)
{
    /* F17: the settings import stores the RTU record for the restart; the
     * target a profile from the same file belongs to is THAT one. */
    reset_all();
    fake_nvs_reset();                       /* no RTU record stored */
    int bus = 5; uint8_t slave = 5; bool pending = false;
    /* nothing stored: the defaults enable no master -- and that is not what runs */
    deye_ctrl_nprof_import_target(&bus, &slave, &pending);
    CHECK_I(bus, -1);
    CHECK_I(slave, 0);
    CHECK(pending);
    fake_rtu_bus = -1;                      /* nothing runs either */
    deye_ctrl_nprof_import_target(&bus, &slave, &pending);
    CHECK_I(bus, -1);
    CHECK(!pending);
    fake_rtu_bus = 0;

    /* stored = running */
    stored_rtu(0, 1);
    deye_ctrl_nprof_import_target(&bus, &slave, &pending);
    CHECK_I(bus, 0);
    CHECK_I(slave, 1);
    CHECK(!pending);
    /* another slave id waits for the restart */
    stored_rtu(0, 7);
    deye_ctrl_nprof_import_target(&bus, &slave, &pending);
    CHECK_I(bus, 0);
    CHECK_I(slave, 7);
    CHECK(pending);
    deye_ctrl_nprof_import_target(NULL, NULL, NULL);       /* every pointer is optional */
    /* another bus */
    stored_rtu(1, 1);
    deye_ctrl_nprof_import_target(&bus, &slave, &pending);
    CHECK_I(bus, 1);
    CHECK_I(slave, 1);
    CHECK(pending);
    /* no enabled master in the record */
    stored_rtu(-1, 0);
    deye_ctrl_nprof_import_target(&bus, &slave, &pending);
    CHECK_I(bus, -1);
    CHECK(pending);

    /* As modbus_rtu.c reads the record at the next start: the enabled master
     * with the lowest index, slave id 0 as 1, an unknown role as master. */
    mb_rtu_cfg_t c;
    memset(&c, 0, sizeof(c));
    c.bus[0].enabled = 1; c.bus[0].role = MB_RTU_SLAVE;  c.bus[0].slave_id = 2;
    c.bus[1].enabled = 1; c.bus[1].role = MB_RTU_MASTER; c.bus[1].slave_id = 3;
    CHECK_I(nvs_store_set_mb_rtu(&c, sizeof(c)), ESP_OK);
    deye_ctrl_nprof_import_target(&bus, &slave, NULL);
    CHECK_I(bus, 1);
    CHECK_I(slave, 3);
    c.bus[0].role = MB_RTU_MASTER;          /* two masters: the lower one is the Deye */
    CHECK_I(nvs_store_set_mb_rtu(&c, sizeof(c)), ESP_OK);
    deye_ctrl_nprof_import_target(&bus, &slave, NULL);
    CHECK_I(bus, 0);
    CHECK_I(slave, 2);
    c.bus[0].slave_id = 0;
    CHECK_I(nvs_store_set_mb_rtu(&c, sizeof(c)), ESP_OK);
    deye_ctrl_nprof_import_target(&bus, &slave, &pending);
    CHECK_I(bus, 0);
    CHECK_I(slave, 1);
    CHECK(!pending);                        /* bus 0, id 1: what runs */
    c.bus[0].role = 9; c.bus[0].slave_id = 4;
    CHECK_I(nvs_store_set_mb_rtu(&c, sizeof(c)), ESP_OK);
    deye_ctrl_nprof_import_target(&bus, &slave, NULL);
    CHECK_I(bus, 0);
    CHECK_I(slave, 4);
    c.bus[0].enabled = 0; c.bus[1].enabled = 0;
    CHECK_I(nvs_store_set_mb_rtu(&c, sizeof(c)), ESP_OK);
    deye_ctrl_nprof_import_target(&bus, &slave, NULL);
    CHECK_I(bus, -1);
    fake_nvs_reset();
}

static void test_a_backup_for_another_inverter_brings_its_profile_along(void)
{
    /* F17 Prüffall. Inverter B (bus 0, slave id 7) with the owner's values;
     * its display made a backup: RTU record for B and the profile bound to B. */
    reset_all();
    fake_nvs_reset();
    fake_rtu_slave = 7;
    stored_rtu(0, 7);
    inverter_own();
    CHECK_I(take_over(), DEYE_NPE_OK);
    deye_nprof_t pb;
    CHECK(deye_ctrl_nprof_export(&pb));
    CHECK_I(pb.slave, 7);
    CHECK_I(pb.val[7], 35);

    /* Display A: bus 0, slave id 1, no own profile, its inverter in the
     * fixed profile. */
    reset_all();
    fake_nvs_reset();
    stored_rtu(0, 1);
    inverter_normal();
    int bus = -1; uint8_t slave = 0; bool pending = true;
    deye_ctrl_nprof_import_target(&bus, &slave, &pending);
    CHECK_I(slave, 1);
    CHECK(!pending);
    /* What the import used to do: judge B's profile against what runs on A. */
    CHECK_I(deye_ctrl_nprof_import(&pb, bus, slave, false), DEYE_NPE_BINDING);
    CHECK_I(fake_nprof_len, 0);

    /* The restore on A: first the RTU record of the backup (stored for the
     * restart, the running target stays A), then the profile -- judged against
     * the target that record names. */
    stored_rtu(0, 7);
    deye_ctrl_nprof_import_target(&bus, &slave, &pending);
    CHECK_I(bus, 0);
    CHECK_I(slave, 7);
    CHECK(pending);
    CHECK_I(deye_ctrl_nprof_import(&pb, bus, slave, false), DEYE_NPE_OK);
    CHECK_I(fake_nprof_len, 48);
    CHECK(np_status().stored);
    CHECK_I(np_status().prof.slave, 7);

    /* Until the restart A is still the target: B's profile is stored, not
     * applied -- Normal on A writes the fixed profile. */
    CHECK_I(np_status().why, DEYE_NP_BINDING);
    fake_rtu_set_reg(168, 20);              /* something for Normal to do on A */
    deye_ctrl_apply(DEYE_MODE_NORMAL, 4000);
    deye_ctrl_tick(true);
    CHECK(is_normal());
    CHECK_I(np_status().last_why, DEYE_NP_BINDING);

    /* The restart: the stored RTU record is in force, the bus leads to B
     * (left in a forced charge, say). B's profile applies. */
    reset_ctrl();
    fake_rtu_keep_regs_reset();
    fake_rtu_slave = 7;
    deye_ctrl_start();
    deye_ctrl_nprof_import_target(&bus, &slave, &pending);
    CHECK_I(slave, 7);
    CHECK(!pending);
    CHECK(np_status().stored);
    CHECK_I(np_status().why, DEYE_NP_PERSONAL);
    deye_ctrl_apply(DEYE_MODE_FORCE_CHARGE, 4000);
    deye_ctrl_tick(true);
    CHECK_I(fake_rtu_reg(168), 99);
    deye_ctrl_apply(DEYE_MODE_NORMAL, 4000);
    deye_ctrl_tick(true);
    CHECK(is_own());
    CHECK(status().confirmed);
    CHECK_I(np_status().last_why, DEYE_NP_PERSONAL);
    deye_normal_row_t rows[DEYE_NORMAL_ROWS];
    uint8_t why = 0;
    CHECK_I(deye_ctrl_normal_preview_why(rows, DEYE_NORMAL_ROWS, &why), DEYE_NORMAL_ROWS);
    CHECK_I(why, DEYE_NP_PERSONAL);
    CHECK_I(rows[7].normal, 35);
    fake_nvs_reset();
}

/* ------------- F02: a Normal stays with the device it was given for ------------- */

static void test_f02_normal_without_a_bus_never_reaches_a_later_device(void)
{
    /* No master: "Normal" at the display. It only ends the local request. */
    reset_all();
    inverter_normal();
    fake_rtu_set_reg(142, 3);               /* whatever the inverter holds: unknown to us */
    fake_rtu_bus = -1;
    CHECK_I(deye_ctrl_apply_from(DEYE_SRC_DISPLAY, DEYE_MODE_NORMAL, 4000, NULL), ESP_OK);
    deye_ctrl_tick(true);
    CHECK_I(fake_rtu_accesses, 0);
    CHECK_I(status().state, DEYE_ST_UNCHECKED);
    CHECK_I(status().unchecked, DEYE_UNCHK_NO_BUS);
    CHECK(!status().confirmed);
    CHECK(!status().owed);
    CHECK(!fake_rtu_locked);
    CHECK(strstr(deye_ctrl_unchecked_de(status().unchecked), "ungepr") != NULL);

    /* A master is set up later: not one register of that Normal reaches it. */
    fake_rtu_bus = 0; fake_rtu_slave = 5;
    for (int i = 0; i < 40; i++) {
        fake_time_advance_ms(10000);
        deye_ctrl_tick(false);
    }
    deye_ctrl_tick(true);
    CHECK_I(fake_rtu_accesses, 0);
    CHECK_I(fake_rtu_log_n, 0);
    CHECK_I(fake_rtu_reg(142), 3);
    CHECK_I(status().unchecked, DEYE_UNCHK_NO_BUS);

    /* A NEW Normal by hand belongs to the device configured now. */
    CHECK_I(deye_ctrl_apply_from(DEYE_SRC_DISPLAY, DEYE_MODE_NORMAL, 4000, NULL), ESP_OK);
    deye_ctrl_tick(true);
    CHECK(is_normal());
    CHECK(status().confirmed);
    CHECK_I(status().unchecked, DEYE_UNCHK_NONE);
    CHECK_I(status().nb_slave, 5);
}

static void test_f02_a_failed_normal_is_retried_only_at_its_device(void)
{
    /* Normal with master A (slave 1), the bus is dead: the round times out
     * and Normal stays owed. The operator then corrects the slave id to 7. */
    reset_all();
    inverter_normal();
    fake_rtu_set_reg(142, 3);
    fake_rtu_read_rc = -1; fake_rtu_write_rc = -1;
    deye_ctrl_apply_from(DEYE_SRC_DISPLAY, DEYE_MODE_NORMAL, 4000, NULL);
    deye_ctrl_tick(true);
    CHECK(status().owed);
    CHECK(!fake_rtu_locked);                /* an isolated Normal does not block the correction */
    CHECK_I(status().nb_bus, 0);
    CHECK_I(status().nb_slave, 1);

    fake_rtu_keep_regs_reset();             /* the bus works again ... */
    fake_rtu_slave = 7;                     /* ... but leads to another device now */
    for (int i = 0; i < 12; i++) {
        fake_time_advance_ms(10000);
        deye_ctrl_tick(false);
    }
    CHECK_I(fake_rtu_accesses, 0);          /* zero accesses at the new device */
    CHECK_I(status().state, DEYE_ST_UNCHECKED);
    CHECK_I(status().unchecked, DEYE_UNCHK_OTHER);
    CHECK(!fake_rtu_locked);
    CHECK(strstr(fake_ctl_last(), "NICHT geschrieben") != NULL);

    fake_rtu_bus = -1;                      /* no master at all */
    fake_time_advance_ms(10000);
    deye_ctrl_tick(false);
    CHECK_I(fake_rtu_accesses, 0);
    CHECK_I(status().unchecked, DEYE_UNCHK_GONE);

    /* Back to A: the owed Normal is written there and confirmed. */
    fake_rtu_bus = 0; fake_rtu_slave = 1;
    fake_time_advance_ms(10000);
    deye_ctrl_tick(false);
    CHECK(is_normal());
    CHECK(!status().owed);
    CHECK_I(status().unchecked, DEYE_UNCHK_NONE);
    CHECK(!fake_rtu_locked);
}

static void test_f02_a_release_never_retargets_an_owed_normal(void)
{
    /* The undo of a KNOWN earlier forced order (A2/1.3) keeps working: a
     * charge on bus 0 / slave 1, restart, the slave id is now 7. */
    reset_all();
    inverter_normal();
    deye_ctrl_apply(DEYE_MODE_FORCE_CHARGE, 4000);
    deye_ctrl_tick(true);
    fake_rtu_keep_regs_reset();
    reset_ctrl();
    fake_rtu_slave = 7;
    deye_ctrl_start();
    CHECK(status().target_moved);
    CHECK_I(status().nb_slave, 1);          /* the owed Normal belongs to slave 1 */
    /* A release -- whatever its source, MQTT's retained "Normal" included --
     * is no person saying Normal: target_moved stays, nothing is sent. */
    CHECK_I(deye_ctrl_release(deye_ctrl_get_seq(), DEYE_SRC_MQTT), ESP_ERR_INVALID_STATE);
    deye_ctrl_apply_from(DEYE_SRC_THRESHOLD, DEYE_MODE_NORMAL, 4000, NULL);
    deye_ctrl_tick(true);
    CHECK(status().target_moved);
    CHECK_I(status().unchecked, DEYE_UNCHK_MOVED);
    CHECK_I(status().nb_slave, 1);
    CHECK_I(fake_rtu_accesses, 0);
    /* The setting goes back to slave 1: the undo runs there by itself. */
    fake_rtu_slave = 1;
    fake_time_advance_ms(10000);
    deye_ctrl_tick(false);
    fake_time_advance_ms(10000);
    deye_ctrl_tick(false);
    CHECK(is_normal());
    CHECK(!status().owed);
    CHECK_I(nvs_store_get_deye_mode(), DEYE_MODE_NORMAL);
}

static void test_f02_a_release_of_a_running_order_stays_at_its_device(void)
{
    /* MQTT's classic select ends its OWN discharge (deye_ctrl_release). The
     * Normal that follows belongs to the device of that discharge. */
    reset_all();
    inverter_normal();
    uint32_t seq = 0;
    CHECK_I(deye_ctrl_apply_from(DEYE_SRC_MQTT, DEYE_MODE_FORCE_DISCHARGE, 3000, &seq), ESP_OK);
    deye_ctrl_tick(true);
    fake_rtu_write_rc = -1;                 /* the undo fails ... */
    CHECK_I(deye_ctrl_release(seq, DEYE_SRC_MQTT), ESP_OK);
    deye_ctrl_tick(true);
    CHECK(status().owed);
    CHECK(fake_rtu_locked);                 /* ... so the device stays bound */
    CHECK_I(status().nb_bus, 0);
    CHECK_I(status().nb_slave, 1);
    fake_rtu_write_rc = 0;
    fake_time_advance_ms(10000);
    deye_ctrl_tick(false);
    CHECK(is_normal());
    CHECK(!fake_rtu_locked);
}

/* ---------------- F03: no order without the tasks it needs ---------------- */

static void test_f03_no_forced_order_without_a_running_writer(void)
{
    /* The writer task was never created. */
    reset_all();
    inverter_normal();
    s_beat_ok = false;
    uint32_t seq0 = deye_ctrl_get_seq(), seq = 77;
    CHECK_I(deye_ctrl_apply_from(DEYE_SRC_MQTT, DEYE_MODE_FORCE_CHARGE, 3000, &seq), DEYE_ERR_NO_WRITER);
    CHECK_I(deye_ctrl_apply_auto_from(DEYE_SRC_PLAN, DEYE_MODE_FORCE_CHARGE, 3000, 80, 3600, &seq),
            DEYE_ERR_NO_WRITER);
    CHECK_I(seq, 77);
    CHECK_I(deye_ctrl_get_seq(), seq0);
    CHECK(!fake_rtu_locked);
    CHECK_I(nvs_store_get_deye_mode(), DEYE_MODE_NORMAL);
    CHECK(!status().writer_ok);
    CHECK(strstr(deye_ctrl_refusal_de(DEYE_ERR_NO_WRITER), "Schreibaufgabe") != NULL);
    /* Stopping stays possible. */
    CHECK_I(deye_ctrl_apply(DEYE_MODE_NORMAL, 3000), ESP_OK);

    /* It runs ... */
    writer_beat();
    CHECK(status().writer_ok);
    CHECK_I(deye_ctrl_apply_from(DEYE_SRC_MQTT, DEYE_MODE_FORCE_DISCHARGE, 3000, &seq), ESP_OK);
    deye_ctrl_tick(true);
    /* ... and stands still for longer than DEYE_WRITER_STALE_MS. */
    fake_time_advance_ms(DEYE_WRITER_STALE_MS + 1000);
    CHECK(!status().writer_ok);
    CHECK_I(deye_ctrl_apply_from(DEYE_SRC_DISPLAY, DEYE_MODE_FORCE_CHARGE, 3000, NULL), DEYE_ERR_NO_WRITER);
    CHECK_I(deye_ctrl_get_mode(), DEYE_MODE_FORCE_DISCHARGE);
    /* The release of the running order is still taken. */
    CHECK_I(deye_ctrl_release(seq, DEYE_SRC_MQTT), ESP_OK);
    CHECK_I(deye_ctrl_get_mode(), DEYE_MODE_NORMAL);
    deye_ctrl_tick(true);                   /* the writer comes back: alive again */
    CHECK(status().writer_ok);
    CHECK(is_normal());
}

static void test_f03_after_ota_with_a_marker_and_no_writer(void)
{
    /* A forced discharge was stored before the update; the new image's
     * writer task did not come up. */
    reset_all();
    inverter_normal();
    fake_rtu_set_reg(142, 3);
    fake_deye_nvs_set(DEYE_MODE_FORCE_DISCHARGE, 3000);
    deye_ctrl_start();
    CHECK(status().owed);
    s_task_ok = false; s_beat_ok = false;   /* as if xTaskCreate had failed */
    CHECK_I(deye_ctrl_apply(DEYE_MODE_FORCE_CHARGE, 3000), DEYE_ERR_NO_WRITER);
    CHECK(status().owed);                   /* the undo is still owed */
    CHECK_I(nvs_store_get_deye_mode(), DEYE_MODE_FORCE_DISCHARGE);
    CHECK_I(deye_ctrl_apply(DEYE_MODE_NORMAL, 3000), ESP_OK);
}

static uint32_t s_placed_seq;
static deye_placed_t s_placed;
static void placed_cb(const deye_placed_t *p, void *arg)
{
    (void)arg;
    s_placed = *p;
    s_placed_seq = deye_ctrl_get_seq();     /* the order is in force when the hook runs */
}

static void test_f03_the_writer_ends_a_discharge_at_its_floor(void)
{
    reset_all();
    inverter_normal();
    fake_rtu_set_soc(60.0f);
    uint32_t seq = 0;
    memset(&s_placed, 0, sizeof(s_placed));
    CHECK_I(deye_ctrl_apply_timed(DEYE_SRC_WEB, DEYE_MODE_FORCE_DISCHARGE, 3000, 100, 40, 3600,
                                  placed_cb, NULL, &seq), ESP_OK);
    CHECK_I(s_placed.seq, seq);
    CHECK_I(s_placed_seq, seq);
    CHECK(s_placed.soc_checked);
    CHECK_I((int)s_placed.soc, 60);
    CHECK_I(s_placed.bus, 0);
    CHECK_I(s_placed.slave, 1);
    CHECK_I(status().floor_soc, 40);
    deye_ctrl_tick(true);
    CHECK_I(fake_rtu_reg(142), 3);

    fake_rtu_set_soc(41.0f);
    fake_time_advance_ms(10000);
    deye_ctrl_tick(false);
    CHECK_I(deye_ctrl_get_mode(), DEYE_MODE_FORCE_DISCHARGE);
    /* The energy manager's task is dead: nobody runs deye_force_tick(). The
     * writer itself ends the discharge at the floor. */
    fake_rtu_set_soc(40.0f);
    fake_time_advance_ms(10000);
    deye_ctrl_tick(false);
    CHECK_I(deye_ctrl_get_mode(), DEYE_MODE_NORMAL);
    CHECK_I(deye_ctrl_get_source(), DEYE_SRC_SYSTEM);
    CHECK_I(deye_ctrl_end_reason(seq), DEYE_END_FLOOR);
    CHECK_I(deye_ctrl_end_reason(seq + 1), DEYE_END_NONE);
    CHECK(is_normal());
    CHECK(strstr(fake_ctl_last(), "Untergrenze") != NULL || status().confirmed);
}

static void test_f03_no_valid_soc_ends_a_discharge_after_the_deadline(void)
{
    reset_all();
    inverter_normal();
    fake_rtu_set_soc(60.0f);
    uint32_t seq = 0;
    CHECK_I(deye_ctrl_apply_timed(DEYE_SRC_MQTT, DEYE_MODE_FORCE_DISCHARGE, 3000, 100, 30, 3600,
                                  NULL, NULL, &seq), ESP_OK);
    deye_ctrl_tick(true);
    /* invalid values are no SoC: NaN, 65535, 101 -- fresh as they may be */
    const float bad[] = { NAN, 65535.0f, 101.0f };
    for (int i = 0; i < 11; i++) {          /* 110 s */
        fake_time_advance_ms(10000);
        fake_rtu_set_soc(bad[i % 3]);
        deye_ctrl_tick(false);
    }
    CHECK_I(deye_ctrl_get_mode(), DEYE_MODE_FORCE_DISCHARGE);
    fake_time_advance_ms(15000);            /* past DEYE_SOC_LOST_S */
    deye_ctrl_tick(false);
    CHECK_I(deye_ctrl_get_mode(), DEYE_MODE_NORMAL);
    CHECK_I(deye_ctrl_end_reason(seq), DEYE_END_SOC_LOST);
    CHECK(is_normal());

    /* A STALE valid value is no SoC either. */
    reset_all();
    inverter_normal();
    fake_rtu_set_soc(60.0f);
    CHECK_I(deye_ctrl_apply_timed(DEYE_SRC_MQTT, DEYE_MODE_FORCE_DISCHARGE, 3000, 100, 30, 3600,
                                  NULL, NULL, &seq), ESP_OK);
    deye_ctrl_tick(true);
    for (int i = 0; i < 13; i++) { fake_time_advance_ms(10000); deye_ctrl_tick(false); }
    CHECK_I(deye_ctrl_end_reason(seq), DEYE_END_SOC_LOST);
}

static void test_f03_a_floor_needs_a_fresh_valid_soc_above_it(void)
{
    uint32_t seq = 77;
    reset_all();
    inverter_normal();
    CHECK_I(deye_ctrl_apply_timed(DEYE_SRC_WEB, DEYE_MODE_FORCE_DISCHARGE, 3000, 100, 30, 3600,
                                  NULL, NULL, &seq), DEYE_ERR_NO_SOC);              /* never measured */
    CHECK(!fake_rtu_locked);
    CHECK_I(nvs_store_get_deye_mode(), DEYE_MODE_NORMAL);
    const float bad[] = { NAN, 65535.0f, 101.0f, -1.0f };
    for (int i = 0; i < 4; i++) {
        fake_rtu_set_soc(bad[i]);
        CHECK_I(deye_ctrl_apply_timed(DEYE_SRC_WEB, DEYE_MODE_FORCE_DISCHARGE, 3000, 100, 30, 3600,
                                      NULL, NULL, &seq), DEYE_ERR_NO_SOC);
    }
    fake_rtu_set_soc(60.0f);
    fake_time_advance_ms(DEYE_SOC_FRESH_MS + 1000);
    CHECK_I(deye_ctrl_apply_timed(DEYE_SRC_WEB, DEYE_MODE_FORCE_DISCHARGE, 3000, 100, 30, 3600,
                                  NULL, NULL, &seq), DEYE_ERR_NO_SOC);              /* stale */
    fake_rtu_set_soc(30.0f);
    CHECK_I(deye_ctrl_apply_timed(DEYE_SRC_WEB, DEYE_MODE_FORCE_DISCHARGE, 3000, 100, 30, 3600,
                                  NULL, NULL, &seq), DEYE_ERR_SOC_LOW);
    CHECK_I(seq, 77);
    CHECK(!fake_rtu_locked);
    /* F16: no bus is its own refusal, even with a valid SoC */
    fake_rtu_set_soc(60.0f);
    fake_rtu_bus = -1;
    CHECK_I(deye_ctrl_apply_timed(DEYE_SRC_WEB, DEYE_MODE_FORCE_CHARGE, 3000, 80, 0, 3600,
                                  NULL, NULL, &seq), DEYE_ERR_NO_BUS);
    CHECK(DEYE_ERR_NO_BUS != DEYE_ERR_NO_SOC);
    CHECK(strcmp(deye_ctrl_refusal_de(DEYE_ERR_NO_BUS), deye_ctrl_refusal_de(DEYE_ERR_NO_SOC)) != 0);
    /* a charge needs no floor and no SoC */
    fake_rtu_bus = 0;
    fake_rtu_soc_reset();
    CHECK_I(deye_ctrl_apply_timed(DEYE_SRC_WEB, DEYE_MODE_FORCE_CHARGE, 3000, 80, 30, 3600,
                                  NULL, NULL, &seq), ESP_OK);
    CHECK_I(status().floor_soc, 0);
}

/* ------------ F08: a correction belongs to one order and version ------------ */

static void test_f08_a_correction_for_an_older_order_is_refused(void)
{
    /* 10 kW discharge, the guard computes 8 kW ... */
    reset_all();
    inverter_normal();
    deye_ctrl_apply(DEYE_MODE_FORCE_DISCHARGE, 10000);
    deye_ctrl_tick(true);
    deye_power_snap_t s;
    deye_ctrl_power_snapshot(&s);
    CHECK_I(s.mode, DEYE_MODE_FORCE_DISCHARGE);
    CHECK_I(s.power_w, 10000);
    CHECK_I(s.user_power_w, 10000);
    CHECK(s.confirmed);
    CHECK_I(s.confirmed_w, 10000);
    /* ... and before it hands it over, someone orders a 2-kW discharge. */
    deye_ctrl_apply(DEYE_MODE_FORCE_DISCHARGE, 2000);
    CHECK_I(deye_ctrl_set_throttled(s.seq, s.rev, 8000), ESP_ERR_INVALID_STATE);
    CHECK_I(deye_ctrl_get_power(), 2000);

    /* The same mode and the same watts again: still another order. */
    deye_ctrl_power_snapshot(&s);
    deye_ctrl_apply(DEYE_MODE_FORCE_DISCHARGE, 2000);
    CHECK(deye_ctrl_get_seq() != s.seq);
    CHECK_I(deye_ctrl_set_throttled(s.seq, s.rev, 1000), ESP_ERR_INVALID_STATE);
    CHECK_I(deye_ctrl_get_power(), 2000);

    /* A retune of the same order: another version. */
    deye_ctrl_power_snapshot(&s);
    deye_ctrl_retune(1500);
    CHECK_I(deye_ctrl_set_throttled(s.seq, s.rev, 1000), ESP_ERR_INVALID_STATE);
    CHECK_I(deye_ctrl_get_power(), 1500);
}

static void test_f08_raising_again_never_lands_on_a_newer_wish(void)
{
    reset_all();
    inverter_normal();
    deye_ctrl_apply(DEYE_MODE_FORCE_DISCHARGE, 10000);
    deye_ctrl_tick(true);
    CHECK_I(throttle(6000), ESP_OK);
    deye_ctrl_tick(true);
    /* The guard wants to step back up to 6.5 kW -- an order change first. */
    deye_power_snap_t s;
    deye_ctrl_power_snapshot(&s);
    CHECK_I(s.power_w, 6000);
    deye_ctrl_apply(DEYE_MODE_FORCE_DISCHARGE, 3000);
    deye_ctrl_tick(true);
    CHECK_I(deye_ctrl_set_throttled(s.seq, s.rev, 6500), ESP_ERR_INVALID_STATE);
    CHECK_I(deye_ctrl_get_power(), 3000);
    CHECK_I(fake_rtu_reg(143), 3000);

    /* The wish drops to what the throttle holds (no new version: the power
     * asked for is the same); a raise computed before is cut to the wish. */
    CHECK_I(throttle(2000), ESP_OK);
    deye_ctrl_tick(true);
    deye_ctrl_power_snapshot(&s);
    deye_ctrl_retune(2000);                 /* power stays 2000: same rev */
    deye_power_snap_t s2;
    deye_ctrl_power_snapshot(&s2);
    CHECK_I(s2.rev, s.rev);
    CHECK_I(s2.user_power_w, 2000);
    CHECK_I(deye_ctrl_set_throttled(s.seq, s.rev, 2500), ESP_OK);
    CHECK_I(deye_ctrl_get_power(), 2000);
}

static void test_f08_the_guard_state_belongs_to_one_order(void)
{
    /* A wait for an unconfirmed step of order A says nothing about order B. */
    d4_discharge_8k();
    uint32_t t0 = (uint32_t)(fake_now_us / 1000);
    guard_tick(D4_MAX + 2500.0f, t0);       /* 5.5 kW asked, not written */
    CHECK(g_st.unconf);
    uint32_t a = g_st.seq;
    deye_ctrl_apply(DEYE_MODE_FORCE_DISCHARGE, 8000);   /* same mode, same watts */
    deye_ctrl_tick(true);
    fake_time_advance_ms(1000);
    sls_decision_t d = guard_tick(D4_MAX + 2500.0f, (uint32_t)(fake_now_us / 1000));
    CHECK(g_st.seq != a);
    CHECK(d.write);                         /* decided for B, from B's confirmed 8 kW */
    CHECK_I(deye_ctrl_get_power(), 5500);
}

/* 2026-12-24: the SLS import guard throttles a forced CHARGE -- written as
 * the charge current (128), the user's wish kept, floor DEYE_POWER_FLOOR. */
static void test_a_charge_can_be_throttled_for_the_sls(void)
{
    reset_all();
    inverter_normal();
    deye_ctrl_apply(DEYE_MODE_FORCE_CHARGE, 13000);
    deye_ctrl_tick(true);
    CHECK_I(fake_rtu_reg(128), 260);
    CHECK_I(throttle(7000), ESP_OK);
    deye_ctrl_tick(true);
    CHECK_I(fake_rtu_reg(128), 140);        /* 7000 W / 50 V */
    deye_power_snap_t s;
    deye_ctrl_power_snapshot(&s);
    CHECK_I(s.power_w, 7000);
    CHECK_I(s.user_power_w, 13000);
    CHECK_I(throttle(100), ESP_OK);         /* below the floor: cut to it */
    CHECK_I(deye_ctrl_get_power(), DEYE_POWER_FLOOR);
    CHECK_I(throttle(20000), ESP_OK);       /* never above the wish */
    CHECK_I(deye_ctrl_get_power(), 13000);
}

/* 2026-12-24: a charge starts with what the connection has free, a renewal
 * and a retune too -- the wish stays, a discharge is not touched. */
static int f_cap_w;
static int cap_fn(int user_w) { (void)user_w; return f_cap_w; }
static void test_a_charge_starts_with_what_the_connection_has_free(void)
{
    reset_all();
    inverter_normal();
    deye_ctrl_set_charge_cap(cap_fn);
    f_cap_w = 6000;
    uint32_t seq = 0;
    CHECK_I(deye_ctrl_apply_auto_from(DEYE_SRC_THRESHOLD, DEYE_MODE_FORCE_CHARGE, 18000, 100, 3600, &seq), ESP_OK);
    CHECK_I(status().power_w, 6000);
    CHECK_I(status().user_power_w, 18000);
    deye_ctrl_tick(true);
    CHECK_I(fake_rtu_reg(128), 120);                /* 6000 W / 50, never the 360 A of the wish */
    f_cap_w = 9000;                                 /* the renewal: again what is free, not 18 kW */
    CHECK_I(deye_ctrl_apply_auto_from(DEYE_SRC_THRESHOLD, DEYE_MODE_FORCE_CHARGE, 18000, 100, 3600, &seq), ESP_OK);
    CHECK_I(status().power_w, 9000);
    f_cap_w = 4000;
    CHECK_I(deye_ctrl_retune_charge_seq(seq, 12000, 100), ESP_OK);
    CHECK_I(status().power_w, 4000);
    CHECK_I(status().user_power_w, 12000);
    f_cap_w = 50000;                                /* more room than wish: the wish */
    CHECK_I(deye_ctrl_apply_auto_from(DEYE_SRC_THRESHOLD, DEYE_MODE_FORCE_CHARGE, 5000, 100, 3600, &seq), ESP_OK);
    CHECK_I(status().power_w, 5000);
    f_cap_w = 0;                                    /* none: the floor */
    CHECK_I(deye_ctrl_apply_auto_from(DEYE_SRC_THRESHOLD, DEYE_MODE_FORCE_CHARGE, 5000, 100, 3600, &seq), ESP_OK);
    CHECK_I(status().power_w, DEYE_POWER_FLOOR);
    deye_ctrl_apply(DEYE_MODE_FORCE_DISCHARGE, 8000);
    CHECK_I(status().power_w, 8000);
    deye_ctrl_set_charge_cap(NULL);
}

int main(void)
{
    RUN(test_a_charge_can_be_throttled_for_the_sls);
    RUN(test_a_charge_starts_with_what_the_connection_has_free);
    RUN(test_normal_writes_the_reset_values);
    RUN(test_discharge_writes_mode_and_power);
    RUN(test_charge_converts_watt_to_ampere);
    RUN(test_an_inverter_already_normal_costs_no_write);
    RUN(test_a_model_without_block_reads_is_asked_one_by_one);
    RUN(test_a_silently_ignored_write_is_caught);
    RUN(test_a_failing_bus_is_caught);
    RUN(test_a_failed_mode_write_never_raises_the_sell_limit);
    RUN(test_selling_first_is_not_switched_on_without_its_limit);
    RUN(test_discharge_after_charge_ends_the_grid_charge_first);
    RUN(test_charge_after_discharge_ends_selling_first);
    RUN(test_every_break_point_of_normal_is_noticed);
    RUN(test_apply_clamps_and_remembers);
    RUN(test_the_marker_goes_only_when_normal_is_confirmed);
    RUN(test_a_restart_before_the_first_write_still_undoes);
    RUN(test_a_forced_mode_whose_marker_cannot_be_stored_is_refused);
    RUN(test_one_failed_flag_keeps_normal_owed);
    RUN(test_the_time_limit_with_a_dead_bus_is_retried_when_it_returns);
    RUN(test_a_new_forced_mode_replaces_what_is_owed);
    RUN(test_the_guard_never_touches_the_user_setpoint);
    RUN(test_status_counts_down_and_stops);
    RUN(test_start_owes_normal_for_a_stored_forced_mode);
    RUN(test_start_is_quiet_when_nothing_was_forced);
    RUN(test_a_throttle_writes_only_the_sell_power);
    RUN(test_an_unconfirmed_throttle_is_retried);
    RUN(test_a_pending_mode_change_outranks_a_throttle);
    RUN(test_apply_asks_for_a_full_write);
    RUN(test_the_wear_counter_sees_every_register);
    RUN(test_every_order_has_a_source_and_a_number);
    RUN(test_a_session_can_only_end_itself);
    RUN(test_a_discharge_retune_writes_only_the_sell_power);
    RUN(test_a_charge_retune_writes_only_the_charge_current);
    RUN(test_the_plan_changes_power_and_target_inside_a_block);
    RUN(test_a_retune_in_normal_is_refused);
    RUN(test_a_preset_in_normal_writes_nothing);
    RUN(test_a_retune_does_not_restart_the_clock);
    RUN(test_a_retune_is_clamped_and_persisted);
    RUN(test_the_sweep_may_go_under_the_slider_range);
    RUN(test_an_auto_charge_stops_at_its_target_soc);
    RUN(test_an_auto_window_is_bounded);
    RUN(test_the_decision_log_keeps_the_newest_first);
    RUN(test_an_older_stop_never_clears_a_newer_marker);
    RUN(test_a_broken_change_of_direction_blocks_power_only_writes);
    RUN(test_a_failed_discharge_start_is_completed_not_just_throttled);
    RUN(test_a_new_target_is_not_confirmed_by_the_old_success);
    RUN(test_the_undo_stays_with_its_device);
    RUN(test_normal_by_hand_is_the_way_out_of_a_moved_target);
    RUN(test_the_lock_is_released_only_with_confirmed_normal);
    RUN(test_the_normal_preview_reads_and_writes_nothing);
    RUN(test_a_profile_is_taken_only_from_a_complete_read);
    RUN(test_a_value_outside_its_range_refuses_the_whole_profile);
    RUN(test_no_profile_is_taken_while_anything_of_ours_is_in_the_inverter);
    RUN(test_an_order_placed_during_the_read_voids_it);
    RUN(test_a_save_needs_the_token_of_the_read_just_shown);
    RUN(test_normal_with_the_own_profile_confirms_exactly_those_registers);
    RUN(test_a_failed_own_normal_stays_owed_and_is_retried);
    RUN(test_another_target_gets_the_fixed_profile);
    RUN(test_the_serial_number_binds_the_profile_to_one_inverter);
    RUN(test_the_profile_can_be_deleted_at_any_time);
    RUN(test_a_restart_with_normal_owed_uses_the_right_profile);
    RUN(test_a_stored_record_this_firmware_does_not_know_is_ignored);
    RUN(test_a_backup_brings_the_profile_back_only_to_its_own_target);
    RUN(test_a_restored_profile_is_judged_against_the_stored_rtu_target);
    RUN(test_a_backup_for_another_inverter_brings_its_profile_along);
    RUN(test_a_forced_order_without_a_control_bus_is_refused);
    RUN(test_a_refused_order_gives_back_only_its_own_lock);
    RUN(test_a_failed_charge_retune_is_retried);
    RUN(test_a_charge_retry_never_touches_a_newer_order);
    RUN(test_requested_and_confirmed_power_are_told_apart);
    RUN(test_the_same_excess_is_not_corrected_twice);
    RUN(test_an_unconfirmed_throttle_is_waited_for_but_not_forever);
    RUN(test_f02_normal_without_a_bus_never_reaches_a_later_device);
    RUN(test_f02_a_failed_normal_is_retried_only_at_its_device);
    RUN(test_f02_a_release_never_retargets_an_owed_normal);
    RUN(test_f02_a_release_of_a_running_order_stays_at_its_device);
    RUN(test_f03_no_forced_order_without_a_running_writer);
    RUN(test_f03_after_ota_with_a_marker_and_no_writer);
    RUN(test_f03_the_writer_ends_a_discharge_at_its_floor);
    RUN(test_f03_no_valid_soc_ends_a_discharge_after_the_deadline);
    RUN(test_f03_a_floor_needs_a_fresh_valid_soc_above_it);
    RUN(test_f08_a_correction_for_an_older_order_is_refused);
    RUN(test_f08_raising_again_never_lands_on_a_newer_wish);
    RUN(test_f08_the_guard_state_belongs_to_one_order);
    return t_report("deye_ctrl");
}
