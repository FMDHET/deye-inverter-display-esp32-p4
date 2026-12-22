#include "harness.h"
#include "fakes.h"

/* The unit under test, included as source: the interesting functions
 * (compute_served, crc16, sdm630_response) are static, and they are static for
 * a good reason -- nothing outside this file may call them. Testing them
 * without first refactoring the live control path means compiling the
 * translation unit right here. */
/* The configuration mutex, made visible: the host semaphore is always
 * granted, so a test could not tell whether a section is protected at all.
 * These count how deep s_cfg_mtx is held (the test points it at the marker). */
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
static int t_cfg_marker, t_cfg_held;
static inline BaseType_t t_sem_take(SemaphoreHandle_t s, TickType_t t)
{
    if (s == (SemaphoreHandle_t)&t_cfg_marker) t_cfg_held++;
    return xSemaphoreTake(s, t);
}
static inline BaseType_t t_sem_give(SemaphoreHandle_t s)
{
    if (s == (SemaphoreHandle_t)&t_cfg_marker) t_cfg_held--;
    return xSemaphoreGive(s);
}
#define xSemaphoreTake(s, t) t_sem_take((s), (t))
#define xSemaphoreGive(s)    t_sem_give((s))

#include "modbus_rtu.c"

/* ------------------------------- helpers ------------------------------- */

static void reset_all(void)
{
    fake_nvs_reset();
    fake_uart_reset();
    fake_grid_fresh        = false;
    fake_grid_w            = 0;
    fake_grid_phases_fresh = false;
    fake_grid_phases_old   = false;
    fake_grid_has_reading  = false;
    fake_grid_age_ms       = 0;
    fake_grid_slot_no      = 0;
    memset(fake_grid_phases, 0, sizeof(fake_grid_phases));
    memset(&s_manip, 0, sizeof(s_manip));
    s_grid_sp = 0;
}

static void manip_set(int phase, uint8_t mode, float value)
{
    s_manip.enabled       = 1;
    s_manip.ph[phase].mode  = mode;
    s_manip.ph[phase].value = value;
}

/* ------------- the safety property: stale means zero --------------------
 * This is the one that cost 15 kW of export once. Nothing -- no setpoint, no
 * manipulation, no leftover reading -- may put a non-zero number in front of
 * the inverter while the grid reading is stale. */

static void test_stale_serves_zero(void)
{
    reset_all();
    float p[3], real[3], total = -1;
    bool per_phase = true;

    /* A big, fresh-looking value sitting in the fake, but fresh = false. */
    fake_grid_w            = 9000;
    fake_grid_phases_fresh = true;
    fake_grid_phases[0] = 3000; fake_grid_phases[1] = 3000; fake_grid_phases[2] = 3000;
    modbus_rtu_set_grid_setpoint(-5000);
    manip_set(0, MB_PH_ABS, 12000);        /* and manipulation turned up hard */

    compute_served(false, 9000, &per_phase, real, p, &total, NULL);

    CHECK_F(p[0], 0, 0);
    CHECK_F(p[1], 0, 0);
    CHECK_F(p[2], 0, 0);
    CHECK_F(total, 0, 0);
    CHECK(!per_phase);                     /* no per-phase claim when stale */
    CHECK_F(real[0], 0, 0);                /* and no real value leaks out    */
    CHECK_F(real[1], 0, 0);
    CHECK_F(real[2], 0, 0);
}

/* ---------------- the zero-export trick, split evenly ------------------ */

static void test_fresh_no_phase_data_splits_evenly(void)
{
    reset_all();
    fake_grid_phases_fresh = false;        /* meter without per-phase data */
    float p[3], real[3], total = 0;
    bool per_phase = true;

    compute_served(true, 900, &per_phase, real, p, &total, NULL);

    CHECK(!per_phase);
    CHECK_F(real[0], 300, 0.01);
    CHECK_F(p[0], 300, 0.01);
    CHECK_F(p[1], 300, 0.01);
    CHECK_F(p[2], 300, 0.01);
    CHECK_F(total, 900, 0.01);
}

static void test_setpoint_shifts_what_the_deye_sees(void)
{
    reset_all();
    /* "Please export 350 W": the Deye is told 350 W MORE than is really
     * flowing, so it keeps pushing until the real point sits at -350 W. */
    modbus_rtu_set_grid_setpoint(-350);
    float p[3], total = 0;

    compute_served(true, 0, NULL, NULL, p, &total, NULL);

    CHECK_F(p[0], 350.0 / 3.0, 0.01);
    CHECK_F(total, 350, 0.01);

    /* And once the real flow HAS reached -350 W, the Deye must see zero --
     * otherwise it would keep turning up. That is the whole trick. */
    compute_served(true, -350, NULL, NULL, p, &total, NULL);
    CHECK_F(total, 0, 0.01);
}

static void test_per_phase_data_is_used_as_is(void)
{
    reset_all();
    fake_grid_phases_fresh = true;
    fake_grid_phases[0] = 100; fake_grid_phases[1] = 200; fake_grid_phases[2] = -300;
    float p[3], real[3], total = 0;
    bool per_phase = false;

    compute_served(true, 0, &per_phase, real, p, &total, NULL);

    CHECK(per_phase);
    CHECK_F(p[0], 100, 0.01);
    CHECK_F(p[1], 200, 0.01);
    CHECK_F(p[2], -300, 0.01);
    CHECK_F(total, 0, 0.01);               /* imbalance, but balanced in sum */
    CHECK_F(real[2], -300, 0.01);
}

/* ------------------------ per-phase manipulation ----------------------- */

static void test_manipulation_off_changes_nothing(void)
{
    reset_all();
    s_manip.enabled = 0;                   /* master switch off ... */
    s_manip.ph[0].mode  = MB_PH_ABS;       /* ... but a value left behind */
    s_manip.ph[0].value = 5000;
    float p[3], total = 0;

    compute_served(true, 900, NULL, NULL, p, &total, NULL);

    CHECK_F(p[0], 300, 0.01);              /* untouched */
    CHECK_F(total, 900, 0.01);
}

static void test_manipulation_modes(void)
{
    float p[3], total = 0;

    reset_all();
    manip_set(0, MB_PH_OFFSET, 500);
    compute_served(true, 900, NULL, NULL, p, &total, NULL);
    CHECK_F(p[0], 800, 0.01);              /* 300 + 500 */
    CHECK_F(p[1], 300, 0.01);

    reset_all();
    manip_set(1, MB_PH_ABS, -1234);
    compute_served(true, 900, NULL, NULL, p, &total, NULL);
    CHECK_F(p[1], -1234, 0.01);
    CHECK_F(p[0], 300, 0.01);

    reset_all();
    manip_set(2, MB_PH_SCALE, 50);         /* percent */
    compute_served(true, 900, NULL, NULL, p, &total, NULL);
    CHECK_F(p[2], 150, 0.01);
}

static void test_manipulation_rejects_garbage(void)
{
    float p[3], total = 0;

    /* NaN must never reach the inverter. */
    reset_all();
    manip_set(0, MB_PH_ABS, NAN);
    compute_served(true, 900, NULL, NULL, p, &total, NULL);
    CHECK(isfinite(p[0]));
    CHECK_F(p[0], 0, 0.01);

    /* Neither must an absurd number: everything served is clamped. */
    reset_all();
    manip_set(0, MB_PH_ABS, 5e6);
    compute_served(true, 900, NULL, NULL, p, &total, NULL);
    CHECK_F(p[0], MB_SERVED_CLAMP_W, 0.01);

    reset_all();
    manip_set(0, MB_PH_ABS, -5e6);
    compute_served(true, 900, NULL, NULL, p, &total, NULL);
    CHECK_F(p[0], -MB_SERVED_CLAMP_W, 0.01);

    /* An unknown mode (a config from a newer firmware) passes through. */
    reset_all();
    manip_set(0, 99, 4711);
    compute_served(true, 900, NULL, NULL, p, &total, NULL);
    CHECK_F(p[0], 300, 0.01);
}

/* ------------------------------ setpoint -------------------------------- */

static void test_setpoint_is_bounded(void)
{
    reset_all();
    modbus_rtu_set_grid_setpoint(999999);
    CHECK_I(modbus_rtu_get_grid_setpoint(), MB_GRID_SP_MAX_W);
    modbus_rtu_set_grid_setpoint(-999999);
    CHECK_I(modbus_rtu_get_grid_setpoint(), -MB_GRID_SP_MAX_W);
    modbus_rtu_set_grid_setpoint(-350);
    CHECK_I(modbus_rtu_get_grid_setpoint(), -350);
}

/* --------------------------- Modbus framing ---------------------------- */

/* Cross-check against an independent implementation: the expected values were
 * produced by a Python CRC-16/MODBUS (see test/README.md), not by this code. */
static void test_crc16_matches_reference(void)
{
    const uint8_t read_req[6]  = { 0x01, 0x03, 0x00, 0x00, 0x00, 0x0A };
    const uint8_t sdm_req[6]   = { 0x01, 0x04, 0x00, 0x0C, 0x00, 0x02 };
    const uint8_t empty[1]     = { 0x00 };

    CHECK_I(crc16(read_req, 6), 0xCDC5);
    CHECK_I(crc16(sdm_req, 6),  0xC8B1);
    CHECK_I(crc16(empty, 1),    0x40BF);
}

static void test_sdm630_response_shape(void)
{
    reset_all();
    /* FC04, 2 registers from 0x000C (L1 power in the SDM630 map). */
    const uint8_t req[8] = { 0x01, 0x04, 0x00, 0x0C, 0x00, 0x02, 0x00, 0x00 };
    uint8_t out[260];
    float p[3] = { 1234.5f, 0, 0 };

    int n = sdm630_response(req, out, p, 1234.5f);

    CHECK_I(n, 3 + 2 * 2 + 2);             /* header + 2 regs + CRC */
    CHECK_I(out[0], 0x01);                 /* echoes slave id ... */
    CHECK_I(out[1], 0x04);                 /* ... and function code */
    CHECK_I(out[2], 4);                    /* byte count */

    /* The two registers carry one IEEE-754 float, high word first. */
    uint32_t u = ((uint32_t)out[3] << 24) | ((uint32_t)out[4] << 16) |
                 ((uint32_t)out[5] << 8)  |  (uint32_t)out[6];
    float f;
    memcpy(&f, &u, sizeof(f));
    CHECK_F(f, 1234.5, 0.01);

    /* And the CRC over the whole frame checks out. */
    uint16_t c = crc16(out, n - 2);
    CHECK_I(out[n - 2], c & 0xFF);
    CHECK_I(out[n - 1], c >> 8);

    /* A request for zero or too many registers is refused, not answered. */
    const uint8_t bad0[8] = { 0x01, 0x04, 0x00, 0x0C, 0x00, 0x00, 0, 0 };
    const uint8_t bad200[8] = { 0x01, 0x04, 0x00, 0x0C, 0x00, 200, 0, 0 };
    CHECK_I(sdm630_response(bad0, out, p, 0), 0);
    CHECK_I(sdm630_response(bad200, out, p, 0), 0);
}

/* ---------------------- config: defaults and the gate ------------------ */

static void test_clamp_cfg_fills_defaults(void)
{
    mb_rtu_cfg_t c;
    memset(&c, 0, sizeof(c));              /* a blob from an older firmware */

    clamp_cfg(&c);

    CHECK_I(c.bus[0].baud, 9600);
    CHECK_I(c.bus[1].baud, 9600);
    CHECK_I(c.bus[0].slave_id, 1);
    CHECK_I(c.gw_port, MB_GW_DEFAULT_PORT);
    CHECK_I(c.gw_timeout_ms, MB_GW_DEFAULT_TIMEOUT_MS);
    CHECK_I(c.gw_max_clients, MB_GW_DEFAULT_CLIENTS);
    /* 0 stays 0 here: the meaning "use the default" is resolved where it is
     * used (do_slave), so a changed default still reaches an old device. */
    CHECK_I(c.slave_hold_s, 0);

    /* Bridge on without a bus picked -> serve every bus, rather than
     * answering 0x0A to everything. */
    memset(&c, 0, sizeof(c));
    c.gw_enabled = 1;
    clamp_cfg(&c);
    CHECK_I(c.gw_bus_mask, (1u << MB_RTU_BUSES) - 1u);

    /* An out-of-range role falls back to master, never to "slave by
     * accident" -- a bus that emulates a meter without being told to would
     * talk to the inverter. */
    memset(&c, 0, sizeof(c));
    c.bus[0].role = 42;
    clamp_cfg(&c);
    CHECK_I(c.bus[0].role, MB_RTU_MASTER);
}

static void test_set_cfg_is_a_noop_when_nothing_changed(void)
{
    reset_all();
    mb_rtu_cfg_t c;
    memset(&c, 0, sizeof(c));
    clamp_cfg(&c);
    CHECK_I(modbus_rtu_set_cfg(&c), ESP_OK);      /* first write goes through */

    /* The Deye reading was invalidated by that first (real) change ... */
    fake_rtu_deye_valid = true;
    /* ... and writing the same thing again must not touch anything: no NVS
     * write, and above all no blanked Deye value. Every widget in the Mod-RTU
     * tab saves the whole struct on each change, so this is the common case. */
    fake_nvs_fail = true;                          /* would fail IF it wrote */
    CHECK_I(modbus_rtu_set_cfg(&c), ESP_OK);
    CHECK(fake_rtu_deye_valid);                    /* untouched */
}

static void test_bridge_change_keeps_the_deye_reading(void)
{
    reset_all();
    mb_rtu_cfg_t c;
    memset(&c, 0, sizeof(c));
    clamp_cfg(&c);
    modbus_rtu_set_cfg(&c);

    fake_rtu_deye_valid = true;
    c.gw_port = 1502;                              /* bridge only */
    CHECK_I(modbus_rtu_set_cfg(&c), ESP_OK);
    CHECK(fake_rtu_deye_valid);                    /* still there */

    fake_rtu_deye_valid = true;
    c.bus[0].baud = 19200;                         /* a bus, though */
    CHECK_I(modbus_rtu_set_cfg(&c), ESP_OK);
    CHECK(!fake_rtu_deye_valid);                   /* dropped, as it must be */
}

/* ----------------- the whole slave path, request to answer -------------
 * do_slave() is where the emulation actually talks to the inverter, and where
 * the bridge-then-silence rule lives. With a queue on the fake UART the whole
 * path is testable -- including the part that needed a real meter outage on a
 * live inverter to observe (Nachtrag 4). */

/* An SDM630 request as the Deye sends it: FC04, 2 registers from `addr`. */
static void push_request(uint8_t slave, uint8_t fc, uint16_t addr, uint16_t cnt)
{
    uint8_t req[8] = { slave, fc, (uint8_t)(addr >> 8), (uint8_t)addr,
                       (uint8_t)(cnt >> 8), (uint8_t)cnt, 0, 0 };
    uint16_t c = crc16(req, 6);
    req[6] = (uint8_t)(c & 0xFF);
    req[7] = (uint8_t)(c >> 8);
    fake_uart_rx_push(req, sizeof(req));
}

static mb_rtu_bus_cfg_t slave_bus(void)
{
    mb_rtu_bus_cfg_t c = { .enabled = 1, .role = MB_RTU_SLAVE, .slave_id = 1, .baud = 9600 };
    return c;
}

/* Drives do_slave() from a known state: fresh reading first, so the internal
 * fresh/stale edge detector is where the test wants it. */
static void slave_warmup(void)
{
    mb_rtu_bus_cfg_t c = slave_bus();
    fake_grid_fresh = true;
    fake_grid_w = 0;
    push_request(1, 4, 0x0C, 2);
    do_slave(0, 0, &c);
    fake_uart_reset();
}

static float answered_l1(void)
{
    /* out[3..6] = L1 power as an IEEE-754 float, high word first. */
    uint32_t u = ((uint32_t)fake_uart_tx[3] << 24) | ((uint32_t)fake_uart_tx[4] << 16) |
                 ((uint32_t)fake_uart_tx[5] << 8)  |  (uint32_t)fake_uart_tx[6];
    float f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

static void test_slave_answers_a_valid_request(void)
{
    reset_all();
    fake_time_set_ms(1000);
    slave_warmup();
    mb_rtu_bus_cfg_t c = slave_bus();

    fake_grid_fresh = true;
    fake_grid_w     = 900;
    push_request(1, 4, 0x0C, 2);
    do_slave(0, 0, &c);

    CHECK_I(fake_uart_writes, 1);
    CHECK_I(fake_uart_tx[0], 1);           /* our slave id */
    CHECK_I(fake_uart_tx[1], 4);
    CHECK_F(answered_l1(), 300, 0.01);     /* 900 W split over three phases */
}

static void test_slave_ignores_what_is_not_for_it(void)
{
    mb_rtu_bus_cfg_t c = slave_bus();

    reset_all(); fake_time_set_ms(1000); slave_warmup();
    push_request(2, 4, 0x0C, 2);           /* someone else's slave id */
    do_slave(0, 0, &c);
    CHECK_I(fake_uart_writes, 0);

    reset_all(); fake_time_set_ms(1000); slave_warmup();
    push_request(1, 6, 0x0C, 2);           /* a write function code */
    do_slave(0, 0, &c);
    CHECK_I(fake_uart_writes, 0);

    /* A corrupted frame: right length, wrong checksum. */
    reset_all(); fake_time_set_ms(1000); slave_warmup();
    uint8_t bad[8] = { 1, 4, 0, 0x0C, 0, 2, 0xAA, 0xBB };
    fake_uart_rx_push(bad, sizeof(bad));
    do_slave(0, 0, &c);
    CHECK_I(fake_uart_writes, 0);
}

static void test_stale_bridges_with_zero_then_goes_silent(void)
{
    reset_all();
    fake_time_set_ms(100000);
    slave_warmup();                        /* starts fresh */
    mb_rtu_bus_cfg_t c = slave_bus();

    /* The reading goes stale. For the next minute the meter stays alive and
     * answers a balanced zero -- the Deye holds instead of chasing. */
    fake_grid_fresh = false;
    push_request(1, 4, 0x0C, 2);
    do_slave(0, 0, &c);
    CHECK_I(fake_uart_writes, 1);
    CHECK_F(answered_l1(), 0, 0.01);
    CHECK(!s_slave_quiet);

    fake_time_advance_ms(59 * 1000);       /* still inside the bridge */
    fake_uart_reset();
    push_request(1, 4, 0x0C, 2);
    do_slave(0, 0, &c);
    CHECK_I(fake_uart_writes, 1);
    CHECK_F(answered_l1(), 0, 0.01);

    /* Past the bridge: silence, so the inverter falls back to its own CT
     * instead of holding a number nobody is updating. */
    fake_time_advance_ms(3 * 1000);
    fake_uart_reset();
    push_request(1, 4, 0x0C, 2);
    do_slave(0, 0, &c);
    CHECK_I(fake_uart_writes, 0);
    CHECK(s_slave_quiet);

    /* And when the meter comes back, so does the emulation. */
    fake_grid_fresh = true;
    fake_grid_w     = 600;
    fake_uart_reset();
    push_request(1, 4, 0x0C, 2);
    do_slave(0, 0, &c);
    CHECK_I(fake_uart_writes, 1);
    CHECK_F(answered_l1(), 200, 0.01);
    CHECK(!s_slave_quiet);
}

static void test_hold_forever_keeps_the_old_behaviour(void)
{
    reset_all();
    fake_time_set_ms(100000);
    slave_warmup();
    mb_rtu_bus_cfg_t c = slave_bus();
    s_cfg.slave_hold_s = MB_SLAVE_HOLD_FOREVER;

    fake_grid_fresh = false;
    push_request(1, 4, 0x0C, 2);
    do_slave(0, 0, &c);                    /* enters the stale state */

    fake_time_advance_ms(60 * 60 * 1000);  /* an hour later */
    fake_uart_reset();
    push_request(1, 4, 0x0C, 2);
    do_slave(0, 0, &c);
    CHECK_I(fake_uart_writes, 1);          /* still answering */
    CHECK_F(answered_l1(), 0, 0.01);
    CHECK(!s_slave_quiet);
    s_cfg.slave_hold_s = 0;
}

static void test_manipulation_expires_on_its_own(void)
{
    reset_all();
    fake_time_set_ms(500000);
    slave_warmup();
    mb_rtu_bus_cfg_t c = slave_bus();

    fake_grid_fresh = true;
    fake_grid_w     = 900;
    manip_set(0, MB_PH_ABS, 7000);
    s_manip_ms = (uint32_t)(fake_now_us / 1000);

    push_request(1, 4, 0x0C, 2);
    do_slave(0, 0, &c);
    CHECK_F(answered_l1(), 7000, 0.01);            /* manipulated, as asked */
    CHECK(s_manip.enabled);
    CHECK(modbus_rtu_manip_left_s() > 0);

    /* Just before the limit it is still in force ... */
    fake_time_advance_ms((MB_MANIP_MAX_S - 60) * 1000);
    fake_uart_reset();
    push_request(1, 4, 0x0C, 2);
    do_slave(0, 0, &c);
    CHECK_F(answered_l1(), 7000, 0.01);
    CHECK(s_manip.enabled);

    /* ... and past it, the inverter gets the honest number again. */
    fake_time_advance_ms(2 * 60 * 1000);
    fake_uart_reset();
    push_request(1, 4, 0x0C, 2);
    do_slave(0, 0, &c);
    CHECK(!s_manip.enabled);
    CHECK_F(answered_l1(), 300, 0.01);
    CHECK_I(modbus_rtu_manip_left_s(), 0);
}

static void test_manipulation_is_off_after_a_restart(void)
{
    /* Manipulation lives only in this device. Resuming it after an unattended
     * restart would mean quietly feeding the inverter wrong numbers with
     * nobody watching -- so the boot path switches it off, in RAM and in
     * flash, and keeps the values for the next deliberate switch-on. */
    reset_all();
    fake_time_set_ms(1000);

    mb_manip_cfg_t stored;
    memset(&stored, 0, sizeof(stored));
    stored.enabled       = 1;
    stored.ph[1].mode    = MB_PH_ABS;
    stored.ph[1].value   = 4200;
    CHECK_I(nvs_store_set_mb_manip(&stored, sizeof(stored)), ESP_OK);

    load_manip();

    CHECK(!s_manip.enabled);                    /* off in RAM ... */
    CHECK_F(s_manip.ph[1].value, 4200, 0.01);   /* ... values kept */
    CHECK_I(s_manip.ph[1].mode, MB_PH_ABS);

    mb_manip_cfg_t back;
    memset(&back, 0, sizeof(back));
    CHECK_I(nvs_store_get_mb_manip(&back, sizeof(back)), ESP_OK);
    CHECK(!back.enabled);                       /* ... and off in flash */
    CHECK_F(back.ph[1].value, 4200, 0.01);

    /* An untouched config must not be rewritten on every boot. */
    reset_all();
    memset(&stored, 0, sizeof(stored));
    stored.ph[0].mode = MB_PH_OFFSET;
    stored.ph[0].value = 100;
    nvs_store_set_mb_manip(&stored, sizeof(stored));
    fake_nvs_fail = true;                       /* any write would fail now */
    load_manip();
    CHECK(!s_manip.enabled);
    fake_nvs_fail = false;
}

/* ---------------------- self-test bus selection ------------------------
 * The test asks over one bus and is answered over the other. It used to be
 * wired to "bus 1 asks, bus 0 answers" regardless of configuration -- which
 * on this installation (bus 0 master, bus 1 slave) meant transmitting onto
 * the bus the Deye is actively polling, asking for the Deye's own id, and
 * reporting FAIL every time. The pair now comes from the roles. */

static mb_rtu_cfg_t pair_cfg(uint8_t master_idx)
{
    mb_rtu_cfg_t c;
    memset(&c, 0, sizeof(c));
    for (int i = 0; i < MB_RTU_BUSES; i++) {
        c.bus[i].enabled  = 1;
        c.bus[i].baud     = 9600;
        c.bus[i].slave_id = (uint8_t)(i + 1);
        c.bus[i].role     = (i == master_idx) ? MB_RTU_MASTER : MB_RTU_SLAVE;
    }
    return c;
}

static void test_selftest_accepts_either_bus_as_master(void)
{
    /* Both layouts are legitimate; neither may be privileged. */
    mb_rtu_cfg_t a = pair_cfg(0);
    CHECK(selftest_why_not(&a) == NULL);
    mb_rtu_cfg_t b = pair_cfg(1);
    CHECK(selftest_why_not(&b) == NULL);
}

static void test_selftest_refuses_without_a_partner(void)
{
    /* Two masters: the request would go out and nothing could answer it. */
    mb_rtu_cfg_t c = pair_cfg(0);
    c.bus[1].role = MB_RTU_MASTER;
    CHECK(selftest_why_not(&c) != NULL);

    /* Two slaves: nobody to ask with. */
    c = pair_cfg(0);
    c.bus[0].role = MB_RTU_SLAVE;
    CHECK(selftest_why_not(&c) != NULL);
}

static void test_selftest_refuses_when_a_bus_is_switched_off(void)
{
    /* A disabled bus cannot answer -- and the old code did not even look at
     * `enabled`: the check sat in FRONT of it, so the test transmitted on a
     * bus the operator had switched off. */
    mb_rtu_cfg_t c = pair_cfg(0);
    c.bus[1].enabled = 0;
    CHECK(selftest_why_not(&c) != NULL);

    c = pair_cfg(0);
    c.bus[0].enabled = 0;
    CHECK(selftest_why_not(&c) != NULL);

    c = pair_cfg(0);
    c.bus[0].enabled = c.bus[1].enabled = 0;
    CHECK(selftest_why_not(&c) != NULL);
}

static void test_selftest_says_which_half_is_missing(void)
{
    /* The reason reaches the operator on the display, so it has to name the
     * missing half rather than just "failed". */
    mb_rtu_cfg_t c = pair_cfg(0);
    c.bus[1].role = MB_RTU_MASTER;          /* no slave */
    CHECK(strstr(selftest_why_not(&c), "Slave") != NULL);

    c = pair_cfg(0);
    c.bus[0].role = MB_RTU_SLAVE;           /* no master */
    CHECK(strstr(selftest_why_not(&c), "Master") != NULL);
}

/* ------------------------------ HOLD ----------------------------------- */

static void hold_live(float inv_total)
{
    s_live.valid = true;
    s_live.blocks = MB_DEYE_BLK_ALL;
    s_live.inv_total = inv_total;
    s_live_ms = (uint32_t)(fake_now_us / 1000);
}

static void test_hold_ramps_a_discharging_deye_to_zero(void)
{
    reset_all();
    fake_grid_fresh = true;
    fake_grid_w = 400;                       /* still importing 400 W     */
    hold_live(-1200);                        /* Deye delivers 1200 W      */
    modbus_rtu_set_hold(600);
    float total = 0;
    compute_served(true, fake_grid_w, NULL, NULL, NULL, &total, NULL);
    CHECK_F(total, -1200, 0.5);              /* "you export your output"  */

    hold_live(0);                            /* it has ramped down        */
    fake_grid_w = 1600;                      /* the grid now covers it    */
    compute_served(true, fake_grid_w, NULL, NULL, NULL, &total, NULL);
    CHECK_F(total, 0, 0.5);                  /* equilibrium at 0 W        */
    modbus_rtu_set_hold(0);
}

static void test_hold_still_takes_a_surplus(void)
{
    reset_all();
    fake_grid_fresh = true;
    fake_grid_w = -2000;                     /* Fronius exports 2 kW      */
    hold_live(800);                          /* Deye charges 800 W        */
    modbus_rtu_set_hold(600);
    float total = 0;
    compute_served(true, fake_grid_w, NULL, NULL, NULL, &total, NULL);
    CHECK_F(total, -2000, 0.5);              /* normal: keep absorbing    */
    modbus_rtu_set_hold(0);
}

/* The operator's lock is a second source of the same hold: it holds alone,
 * and the energy manager lifting ITS hold does not lift the lock. */
static void test_lock_holds_and_survives_the_managers_release(void)
{
    reset_all();
    fake_grid_fresh = true;
    fake_grid_w = 400;
    hold_live(-1200);
    modbus_rtu_set_lock(120);
    CHECK(modbus_rtu_lock_active());
    CHECK(!modbus_rtu_hold_active());
    float total = 0;
    compute_served(true, fake_grid_w, NULL, NULL, NULL, &total, NULL);
    CHECK_F(total, -1200, 0.5);
    modbus_rtu_set_hold(600);
    modbus_rtu_set_hold(0);                  /* the manager lets go ...   */
    compute_served(true, fake_grid_w, NULL, NULL, NULL, &total, NULL);
    CHECK_F(total, -1200, 0.5);              /* ... the lock still holds  */
    fake_now_us += 121LL * 1000000;          /* not renewed: it expires   */
    hold_live(-1200);
    CHECK(!modbus_rtu_lock_active());
    compute_served(true, fake_grid_w, NULL, NULL, NULL, &total, NULL);
    CHECK_F(total, 400, 0.5);                /* normal again              */
    modbus_rtu_set_lock(0);
}

static void test_hold_never_touches_a_stale_reading(void)
{
    reset_all();
    hold_live(-1200);
    modbus_rtu_set_hold(600);
    float total = 123;
    compute_served(false, 0, NULL, NULL, NULL, &total, NULL);
    CHECK_F(total, 0, 0.001);                /* stale is still 0          */
    modbus_rtu_set_hold(0);
}

static void test_hold_expires_and_needs_fresh_output(void)
{
    reset_all();
    fake_grid_fresh = true;
    fake_grid_w = 400;
    hold_live(-1200);
    modbus_rtu_set_hold(60);
    CHECK(modbus_rtu_hold_active());
    fake_time_advance_ms(61000);
    CHECK(!modbus_rtu_hold_active());
    float total = 0;
    hold_live(-1200);
    compute_served(true, fake_grid_w, NULL, NULL, NULL, &total, NULL);
    CHECK_F(total, 400, 0.5);                /* expired: normal again     */

    modbus_rtu_set_hold(600);
    fake_time_advance_ms(7000);              /* output reading 7 s old    */
    compute_served(true, fake_grid_w, NULL, NULL, NULL, &total, NULL);
    CHECK_F(total, 400, 0.5);                /* no guessing: normal       */
    modbus_rtu_set_hold(0);
}

/* ------------- old phases next to a newer total (2.1) -------------------
 * Through compute_served() to the bytes on the wire: the phase block of the
 * current round is missing, the previous one says EXPORT, the new total says
 * IMPORT. The Deye must be shown the new total. */
static void test_old_phases_do_not_override_the_new_total(void)
{
    reset_all();
    fake_time_set_ms(1000);
    slave_warmup();
    mb_rtu_bus_cfg_t c = slave_bus();

    fake_grid_fresh      = true;
    fake_grid_w          = 1500;                     /* new total: import    */
    fake_grid_phases_old = true;                     /* phases of the round before */
    fake_grid_phases[0] = -500; fake_grid_phases[1] = -300; fake_grid_phases[2] = -100;

    float p[3], real[3], total = 0;
    bool per_phase = true;
    served_info_t info;
    compute_served(true, fake_grid_w, &per_phase, real, p, &total, &info);
    CHECK_F(total, 1500, 0.01);                      /* not -900             */
    CHECK(!per_phase);                               /* not "measured" ...   */
    CHECK(info.est);                                 /* ... but estimated    */
    CHECK_F(p[1] - p[0], 200, 0.01);                 /* last known imbalance */

    push_request(1, 4, 0x0C, 2);
    do_slave(0, 0, &c);
    CHECK_I(fake_uart_writes, 1);
    CHECK_F(answered_l1(), 300, 0.01);               /* -500 + (1500+900)/3  */

    mb_served_t sv;
    modbus_rtu_get_served(&sv);
    CHECK(sv.phase_est);
    CHECK(!sv.per_phase);
    CHECK_F(sv.real_total, 1500, 0.01);

    /* same round again: measured, no estimate */
    fake_grid_phases_old = false;
    fake_grid_phases_fresh = true;
    fake_grid_phases[0] = 700; fake_grid_phases[1] = 500; fake_grid_phases[2] = 300;
    compute_served(true, fake_grid_w, &per_phase, real, p, &total, &info);
    CHECK(per_phase);
    CHECK(!info.est);
    CHECK_F(p[0], 700, 0.01);
}

/* ------------- asked, answered, deliberately not answered (2.5) ---------
 * Six minutes without a grid reading: the Deye keeps asking once a second,
 * the emulation bridges for a minute and then stays silent ON PURPOSE. The
 * request counter must keep running -- it used to count answers, and after
 * five minutes the display said "the Deye has stopped asking, cut the
 * power". */
static void test_silence_on_purpose_is_not_a_deaf_bus(void)
{
    reset_all();
    fake_time_set_ms(500000);
    slave_warmup();
    mb_rtu_bus_cfg_t c = slave_bus();
    s_cfg.bus[0] = c;

    mb_served_t sv;
    modbus_rtu_get_served(&sv);
    uint32_t req0 = sv.requests, ans0 = sv.answered, skip0 = sv.skipped;

    /* a last real answer, so "last sent" has something to show */
    fake_grid_fresh = true;
    fake_grid_w = 900;
    push_request(1, 4, 0x0C, 2);
    do_slave(0, 0, &c);

    fake_grid_fresh = false;                          /* the grid meter drops out */
    for (int sec = 0; sec < 360; sec++) {
        fake_time_advance_ms(1000);
        fake_uart_reset();
        push_request(1, 4, 0x0C, 2);
        do_slave(0, 0, &c);
    }
    modbus_rtu_get_served(&sv);
    CHECK(sv.quiet);
    CHECK_I(sv.requests - req0, 361);                 /* every request seen   */
    CHECK(sv.age_ms < 5000);                          /* the Deye IS asking   */
    /* the real one + the bridge: 60 s counted from the first stale request,
     * i.e. the requests at 0..60 s after it */
    CHECK_I(sv.answered - ans0, 1 + 61);
    CHECK_I(sv.skipped - skip0, 299);                 /* the rest: on purpose */
    CHECK(sv.answer_age_ms >= 298000);
    /* what ui_flow.c's "Deye fragt nicht mehr" hint tests */
    CHECK(!(sv.slave_running && sv.requests > 0 && sv.age_ms > 5 * 60 * 1000u));

    /* the last value that really went out was the 0 W bridge, whatever the
     * preview computes now */
    CHECK(sv.sent_valid);
    CHECK(!sv.sent_fresh);
    CHECK_F(sv.sent_total, 0, 0.01);

    /* a frame that is not for us is not a request of the Deye */
    fake_uart_reset();
    push_request(2, 4, 0x0C, 2);
    do_slave(0, 0, &c);
    mb_served_t sv2;
    modbus_rtu_get_served(&sv2);
    CHECK_I(sv2.requests, sv.requests);

    /* back again: answered, and "last sent" follows */
    fake_grid_fresh = true;
    fake_grid_w = 600;
    fake_uart_reset();
    push_request(1, 4, 0x0C, 2);
    do_slave(0, 0, &c);
    modbus_rtu_get_served(&sv);
    CHECK(!sv.quiet);
    CHECK(sv.sent_fresh);
    CHECK_F(sv.sent_total, 600, 0.01);
    CHECK_F(sv.sent_p[0], 200, 0.01);
    CHECK(sv.answer_age_ms < 1000);
    memset(&s_cfg.bus[0], 0, sizeof(s_cfg.bus[0]));
}

/* ------------- lock requested / sent / effect measured (2.4) ------------ */

static void bat_live(float bat_p, float inv_total)
{
    s_live.valid  = true;
    s_live.online = true;
    s_live.blocks = MB_DEYE_BLK_ALL;
    s_live.bat_p  = bat_p;
    s_live.inv_total = inv_total;
    s_live_ms = (uint32_t)(fake_now_us / 1000);
}

static void test_lock_requested_is_not_lock_working(void)
{
    reset_all();
    fake_time_set_ms(900000);
    slave_warmup();
    mb_rtu_bus_cfg_t c = slave_bus();
    mb_hold_state_t h;

    modbus_rtu_get_hold_state(&h);
    CHECK(!h.requested && !h.sent && !h.violated);

    /* Lock asked for, but no bus is in meter mode: nothing can be sent. */
    memset(&s_cfg.bus[0], 0, sizeof(s_cfg.bus[0]));
    fake_grid_fresh = true; fake_grid_w = 400;
    bat_live(1200, -1200);
    modbus_rtu_set_lock(3600);
    modbus_rtu_get_hold_state(&h);
    CHECK(h.requested);
    CHECK(!h.sent);
    CHECK_I(h.why, MB_HOLD_WHY_NO_SLAVE);

    /* Slave bus there, the Deye asks, but its output block is missing: the
     * correction stays out (compute_served), and the state says so. */
    s_cfg.bus[0] = c;
    s_live.blocks = MB_DEYE_BLK_BAT;
    push_request(1, 4, 0x0C, 2);
    do_slave(0, 0, &c);
    modbus_rtu_get_hold_state(&h);
    CHECK(h.requested && !h.sent);
    CHECK_I(h.why, MB_HOLD_WHY_NO_OUTPUT);

    /* Grid reading stale: 0 W bridge, no correction either. */
    bat_live(1200, -1200);
    fake_grid_fresh = false;
    fake_uart_reset(); push_request(1, 4, 0x0C, 2);
    do_slave(0, 0, &c);
    modbus_rtu_get_hold_state(&h);
    CHECK(!h.sent);
    CHECK_I(h.why, MB_HOLD_WHY_GRID_STALE);

    /* Everything there: the answer carries the correction. */
    fake_grid_fresh = true;
    fake_uart_reset(); push_request(1, 4, 0x0C, 2);
    do_slave(0, 0, &c);
    CHECK_F(answered_l1(), -400, 0.5);               /* -1200 W over three phases */
    modbus_rtu_get_hold_state(&h);
    CHECK(h.requested && h.sent);
    CHECK_I(h.why, MB_HOLD_WHY_OK);
    CHECK_I(h.effect, MB_HOLD_EFFECT_PENDING);       /* still discharging, just started */
    CHECK(!h.violated);
    CHECK_F(h.bat_w, 1200, 0.01);

    /* The Deye stops asking: "sent" expires on its own. */
    fake_time_advance_ms(MB_HOLD_SENT_MAX_MS + 1000);
    bat_live(1200, -1200);
    modbus_rtu_get_hold_state(&h);
    CHECK(!h.sent);
    CHECK_I(h.why, MB_HOLD_WHY_NOT_POLLED);

    /* Effect: the battery follows -> OK. */
    hold_watch(true, 1200);
    fake_time_advance_ms(20000);
    bat_live(40, 0);
    hold_watch(true, 40);
    modbus_rtu_get_hold_state(&h);
    CHECK_I(h.effect, MB_HOLD_EFFECT_OK);
    CHECK(!h.violated);

    /* It does not follow: after the tolerance this is a finding. */
    bat_live(1200, -1200);
    hold_watch(true, 1200);
    fake_time_advance_ms((MB_HOLD_TOL_S - 5) * 1000);
    bat_live(1200, -1200);
    hold_watch(true, 1200);
    modbus_rtu_get_hold_state(&h);
    CHECK_I(h.effect, MB_HOLD_EFFECT_PENDING);
    CHECK(!h.violated);
    fake_time_advance_ms(10 * 1000);
    bat_live(1200, -1200);
    hold_watch(true, 1200);
    modbus_rtu_get_hold_state(&h);
    CHECK_I(h.effect, MB_HOLD_EFFECT_NONE);
    CHECK(h.violated);
    CHECK(h.discharge_s > MB_HOLD_TOL_S);

    /* No battery reading: unknown, never "works". */
    hold_watch(false, 0);
    s_live.online = false;
    modbus_rtu_get_hold_state(&h);
    CHECK_I(h.effect, MB_HOLD_EFFECT_UNKNOWN);
    CHECK(!h.violated);
    CHECK(isnan(h.bat_w));

    /* Lock lifted: nothing is claimed any more. */
    modbus_rtu_set_lock(0);
    bat_live(1200, -1200);
    hold_watch(true, 1200);
    modbus_rtu_get_hold_state(&h);
    CHECK(!h.requested && !h.sent && !h.violated);
    CHECK_I(h.effect, MB_HOLD_EFFECT_UNKNOWN);
    memset(&s_cfg.bus[0], 0, sizeof(s_cfg.bus[0]));
    memset(&s_live, 0, sizeof(s_live));
}

/* Queue a Deye register request the way modbus_rtu_deye_read/_write do
 * (deye_req_post: target, configuration number and request number taken
 * from the configuration in force), without the waiting. Returns its number. */
static uint32_t queue_req(bool is_write, uint16_t addr, uint16_t wval)
{
    memset(&s_deye_req, 0, sizeof(s_deye_req));
    int rc = -1;
    uint32_t seq = deye_req_post(is_write, addr, 1, wval, -1, 0, &rc);
    CHECK(seq != 0);
    CHECK_I(rc, 0);
    return seq;
}

/* ------------- two masters, one Deye (1.7) ------------------------------
 * Both buses are MASTER, with different slave ids so the bytes on the wire
 * say which bus acted. The global Deye request and the regular poll belong
 * to the control bus (lowest enabled master) alone. */
static void test_two_masters_one_control_bus(void)
{
    reset_all();
    fake_time_set_ms(2000000);
    mb_rtu_cfg_t c;
    memset(&c, 0, sizeof(c));
    for (int i = 0; i < MB_RTU_BUSES; i++) {
        c.bus[i].enabled  = 1;
        c.bus[i].baud     = 9600;
        c.bus[i].role     = MB_RTU_MASTER;
        c.bus[i].slave_id = (uint8_t)(i + 1);          /* bus 0 -> id 1, bus 1 -> id 2 */
    }
    mb_rtu_cfg_t saved = s_cfg;
    s_cfg = c;
    CHECK_I(modbus_rtu_deye_bus(), 0);
    CHECK_I(mb_rtu_deye_bus_of(&c), 0);
    mb_rtu_status_t st;
    modbus_rtu_get_status(&st);
    CHECK_I(st.deye_bus, 0);

    /* A write is waiting. The second master must not touch it ... */
    queue_req(true, 108, 55);
    /* a poll is due on both -- on the control bus just due, not overdue: an
     * OVERDUE poll goes ahead of the request (test_requests_cannot_starve_the_poll) */
    s_next_poll_us[0] = fake_now_us;
    s_next_poll_us[1] = 0;
    fake_rtu_deye_valid = true;
    fake_uart_reset();
    do_master(1, 0, &c.bus[1], s_cfg_gen);
    CHECK_I(fake_uart_writes, 0);                       /* ... nor poll "its" Deye */
    CHECK(s_deye_req.pending);
    CHECK(fake_rtu_deye_valid);                         /* live values untouched */

    /* ... the control bus carries it out, with ITS slave id. */
    do_master(0, 0, &c.bus[0], s_cfg_gen);
    CHECK_I(fake_uart_writes, 1);
    CHECK_I(fake_uart_tx[0], 1);
    CHECK_I(fake_uart_tx[1], 0x10);
    CHECK(!s_deye_req.pending && s_deye_req.done);

    /* The read-back that follows a write takes the same way. */
    queue_req(false, 108, 0);
    fake_uart_reset();
    do_master(1, 0, &c.bus[1], s_cfg_gen);
    CHECK_I(fake_uart_writes, 0);
    do_master(0, 0, &c.bus[0], s_cfg_gen);
    CHECK_I(fake_uart_writes, 1);
    CHECK_I(fake_uart_tx[0], 1);
    CHECK_I(fake_uart_tx[1], 0x03);
    s_deye_req.pending = false;

    /* The regular poll: control bus only. */
    fake_uart_reset();
    do_master(0, 0, &c.bus[0], s_cfg_gen);
    CHECK(fake_uart_writes >= 1);
    CHECK_I(fake_uart_tx[0], 1);
    CHECK(!fake_rtu_deye_valid);                        /* fake Deye did not answer */

    /* Control bus switched off: the other master takes over -- explicitly. */
    s_cfg.bus[0].enabled = 0;
    CHECK_I(modbus_rtu_deye_bus(), 1);
    s_cfg.bus[1].role = MB_RTU_SLAVE;
    CHECK_I(modbus_rtu_deye_bus(), -1);                 /* no master: no Deye access */
    s_cfg = saved;
    memset(&s_deye_req, 0, sizeof(s_deye_req));
}

/* ============ the review of 2026-12-21 (agenten.md) ===================== */

/* The Deye's answer to the battery read: FC03, 7 registers from 586. */
static void push_bat_answer(uint8_t slave, uint16_t soc, int16_t bat_w)
{
    uint16_t r[7] = { 1250, 5300, soc, 0, (uint16_t)bat_w, 0, 0 };   /* 586..592 */
    uint8_t f[3 + 14 + 2] = { slave, 0x03, 14 };
    for (int i = 0; i < 7; i++) { f[3 + 2 * i] = (uint8_t)(r[i] >> 8); f[4 + 2 * i] = (uint8_t)r[i]; }
    uint16_t c = crc16(f, 17);
    f[17] = (uint8_t)(c & 0xFF); f[18] = (uint8_t)(c >> 8);
    fake_uart_rx_push(f, sizeof(f));
}

static mb_rtu_cfg_t two_bus_cfg(void)
{
    mb_rtu_cfg_t c;
    memset(&c, 0, sizeof(c));
    c.bus[0] = (mb_rtu_bus_cfg_t){ .enabled = 0, .role = MB_RTU_MASTER, .slave_id = 1, .baud = 9600 };
    c.bus[1] = (mb_rtu_bus_cfg_t){ .enabled = 1, .role = MB_RTU_MASTER, .slave_id = 1, .baud = 9600 };
    clamp_cfg(&c);
    return c;
}

/* ------------- 1.3: the control target stays with the intervention ------
 * The Deye on bus B (index 1) is in a forced mode. Enabling bus A as a
 * master as well makes A the control bus: "Normal" would go to another
 * inverter. While deye_ctrl holds the lock, such a change is refused --
 * here, at the one place every writer passes. */
static void test_the_control_target_cannot_move_while_locked(void)
{
    reset_all();
    mb_rtu_cfg_t saved = s_cfg;
    mb_rtu_cfg_t base = two_bus_cfg();
    s_cfg = base;
    modbus_rtu_deye_target_lock(false);

    int bus = -9; uint8_t id = 0;
    modbus_rtu_deye_target(&bus, &id);
    CHECK_I(bus, 1);
    CHECK_I(id, 1);

    /* the rule itself */
    mb_rtu_cfg_t n = base;
    CHECK(!mb_rtu_target_moves(&base, &n));
    n = base; n.bus[0].enabled = 1;                  /* a master with a lower index */
    CHECK(mb_rtu_target_moves(&base, &n));
    n = base; n.bus[1].slave_id = 2;                 /* another device on the bus   */
    CHECK(mb_rtu_target_moves(&base, &n));
    n = base; n.bus[1].enabled = 0;                  /* the control bus switched off */
    CHECK(mb_rtu_target_moves(&base, &n));
    n = base; n.bus[1].role = MB_RTU_SLAVE;          /* ...or made a meter          */
    CHECK(mb_rtu_target_moves(&base, &n));
    n = base; n.bus[1].baud = 19200;                 /* unreachable at another speed */
    CHECK(mb_rtu_target_moves(&base, &n));
    n = base; n.bus[0].enabled = 1; n.bus[0].role = MB_RTU_SLAVE;   /* the OTHER bus as meter */
    CHECK(!mb_rtu_target_moves(&base, &n));
    n = base; n.gw_enabled = 1; n.gw_port = 1502; n.slave_hold_s = 30;
    CHECK(!mb_rtu_target_moves(&base, &n));
    mb_rtu_cfg_t none = base; none.bus[1].enabled = 0;               /* no target at all: */
    n = none; n.bus[0].enabled = 1;                                  /* nothing is bound  */
    CHECK(!mb_rtu_target_moves(&none, &n));

    /* locked: refused, nothing stored, the target is where it was */
    modbus_rtu_deye_target_lock(true);
    CHECK(modbus_rtu_deye_target_locked());
    fake_rtu_deye_valid = true;
    n = base; n.bus[0].enabled = 1;
    CHECK_I(modbus_rtu_cfg_check(&n), ESP_ERR_INVALID_STATE);
    CHECK_I(modbus_rtu_set_cfg(&n), ESP_ERR_INVALID_STATE);
    CHECK_I(modbus_rtu_deye_bus(), 1);
    CHECK(fake_rtu_deye_valid);                      /* and no reading was blanked */
    n = base; n.bus[1].slave_id = 7;
    CHECK_I(modbus_rtu_set_cfg(&n), ESP_ERR_INVALID_STATE);
    modbus_rtu_deye_target(&bus, &id);
    CHECK_I(bus, 1);
    CHECK_I(id, 1);

    /* locked, but the change leaves the target alone: goes through */
    n = base; n.bus[0].enabled = 1; n.bus[0].role = MB_RTU_SLAVE; n.slave_hold_s = 30;
    CHECK_I(modbus_rtu_cfg_check(&n), ESP_OK);
    CHECK_I(modbus_rtu_set_cfg(&n), ESP_OK);
    CHECK_I(s_cfg.bus[0].enabled, 1);
    CHECK_I(modbus_rtu_deye_bus(), 1);

    /* released: the same change that was refused is accepted */
    modbus_rtu_deye_target_lock(false);
    n = base; n.bus[0].enabled = 1;
    CHECK_I(modbus_rtu_cfg_check(&n), ESP_OK);
    CHECK_I(modbus_rtu_set_cfg(&n), ESP_OK);
    CHECK_I(modbus_rtu_deye_bus(), 0);
    s_cfg = saved;
}

/* ------------- A2: pick the target and lock it, in one step -------------
 * An order is bound to the device it is written to. Reading the target and
 * locking it were two calls, and set_cfg checked the lock long before it took
 * the new configuration over (the flash write lies in between): either gap
 * let a slave id change slip past a lock. Both now run under one mutex. */
static int  t_race_held_in_write = -1;
static bool t_race_locked_in_write;
static void t_race_on_rtu_write(void)
{
    fake_nvs_on_rtu_write = NULL;
    /* An acquire that arrives NOW waits here: set_cfg holds the mutex from
     * its target check until the new configuration is in force. */
    t_race_held_in_write   = t_cfg_held;
    t_race_locked_in_write = s_target_lock;
}

static void test_target_is_picked_and_locked_in_one_step(void)
{
    reset_all();
    mb_rtu_cfg_t saved = s_cfg;
    SemaphoreHandle_t saved_mtx = s_cfg_mtx;
    s_cfg_mtx = (SemaphoreHandle_t)&t_cfg_marker;
    t_cfg_held = 0;
    modbus_rtu_deye_target_lock(false);

    /* no enabled master: nothing to bind an order to, and nothing is locked */
    mb_rtu_cfg_t none = two_bus_cfg();
    none.bus[1].enabled = 0;
    s_cfg = none;
    int bus = 5; uint8_t id = 9;
    CHECK_I(modbus_rtu_deye_target_acquire(&bus, &id), ESP_ERR_NOT_FOUND);
    CHECK_I(bus, -1);
    CHECK_I(id, 0);
    CHECK(!modbus_rtu_deye_target_locked());
    CHECK_I(modbus_rtu_deye_target_acquire(NULL, NULL), ESP_ERR_NOT_FOUND);
    /* ...so setting a master up afterwards is an ordinary change */
    mb_rtu_cfg_t base = two_bus_cfg();
    CHECK_I(modbus_rtu_set_cfg(&base), ESP_OK);
    CHECK(!modbus_rtu_deye_target_locked());

    /* acquire first: the target is named and locked, the id change refused */
    CHECK_I(modbus_rtu_deye_target_acquire(&bus, &id), ESP_OK);
    CHECK_I(bus, 1);
    CHECK_I(id, 1);
    CHECK(modbus_rtu_deye_target_locked());
    mb_rtu_cfg_t n = base; n.bus[1].slave_id = 7;
    CHECK_I(modbus_rtu_set_cfg(&n), ESP_ERR_INVALID_STATE);
    modbus_rtu_deye_target(&bus, &id);
    CHECK_I(id, 1);
    CHECK_I(modbus_rtu_deye_target_acquire(&bus, &id), ESP_OK);   /* again: still that one */
    CHECK_I(id, 1);
    CHECK_I(t_cfg_held, 0);

    /* the change first, the acquire racing it: while the configuration is
     * being stored the mutex is held, so the acquire cannot land between
     * the check and the takeover ... */
    modbus_rtu_deye_target_lock(false);
    t_race_held_in_write = -1;
    fake_nvs_on_rtu_write = t_race_on_rtu_write;
    CHECK_I(modbus_rtu_set_cfg(&n), ESP_OK);
    CHECK_I(t_race_held_in_write, 1);
    CHECK(!t_race_locked_in_write);
    CHECK_I(t_cfg_held, 0);
    /* ... it runs after it, gets the NEW target and locks that */
    CHECK_I(modbus_rtu_deye_target_acquire(&bus, &id), ESP_OK);
    CHECK_I(bus, 1);
    CHECK_I(id, 7);
    CHECK_I(modbus_rtu_set_cfg(&base), ESP_ERR_INVALID_STATE);    /* and it stays there */
    modbus_rtu_deye_target(&bus, &id);
    CHECK_I(id, 7);

    /* a refused or failed change never leaves the mutex taken */
    fake_nvs_fail = true;
    modbus_rtu_deye_target_lock(false);
    CHECK(modbus_rtu_set_cfg(&base) != ESP_OK);
    fake_nvs_fail = false;
    CHECK_I(t_cfg_held, 0);
    modbus_rtu_deye_target(&bus, &id);
    CHECK_I(id, 7);                                  /* not stored -> not in force */

    fake_nvs_on_rtu_write = NULL;
    s_cfg_mtx = saved_mtx;
    s_cfg = saved;
}

/* ------------- A6: an answer of the old address stays old ---------------
 * A (id 1) stands at 80 %, B (id 2) at 15 %. The request to A is on the bus
 * when the slave id is changed to B; A's answer arrives after that. It used
 * to come back as B's fresh state of charge -- and a discharge "down to
 * 20 %" passed its start check on a battery that was at 15 %. */
static int t_sw_at, t_sw_reads;
static void t_switch_to_b(void)
{
    if (++t_sw_reads != t_sw_at) return;
    fake_uart_on_read = NULL;
    mb_rtu_cfg_t n = s_cfg;
    n.bus[1].slave_id = 2;
    CHECK_I(modbus_rtu_set_cfg(&n), ESP_OK);
}

static void a6_start(void)
{
    reset_all();
    fake_time_set_ms(5000000);
    s_cfg = two_bus_cfg();                           /* A: bus 1, id 1 */
    memset(&s_live, 0, sizeof(s_live));
    memset(&s_st, 0, sizeof(s_st));
    memset(s_blk_fail, 0, sizeof(s_blk_fail));
    s_live_ms = 0; s_soc_us = 0;
    s_ectr_try_us = esp_timer_get_time();            /* counters not due */
    memset(&s_deye_req, 0, sizeof(s_deye_req));
    fake_rtu_deye_valid = fake_rtu_deye_failed = false;
    fake_rtu_deye_w = fake_rtu_deye_soc = 0;
    modbus_rtu_deye_target_lock(false);
    t_sw_reads = 0;
}

static void a6_nothing_of_a_is_fresh(void)
{
    float soc = -1; uint32_t age = 0;
    CHECK(!modbus_rtu_deye_soc(&soc, &age));         /* the start check finds NO SoC */
    CHECK(age == UINT32_MAX);
    CHECK(modbus_rtu_deye_soc_age_ms() == UINT32_MAX);
    CHECK(!fake_rtu_deye_valid);                     /* the energy flow has no 80 % either */
    mb_deye_live_t l;
    modbus_rtu_get_deye_live(&l);
    CHECK(!l.online);
    CHECK_I(l.blocks, 0);
}

static void test_a_late_answer_of_the_old_address_is_dropped(void)
{
    mb_rtu_cfg_t saved = s_cfg;

    /* the switch falls into the battery read itself */
    a6_start();
    uint32_t gen_a = s_cfg_gen;
    push_bat_answer(1, 80, 500);                     /* A answers -- late */
    t_sw_at = 1;
    fake_uart_on_read = t_switch_to_b;
    poll_deye(1, 0, 1, gen_a);
    CHECK_I(s_cfg.bus[1].slave_id, 2);
    CHECK(s_cfg_gen != gen_a);
    a6_nothing_of_a_is_fresh();
    mb_rtu_status_t st;
    modbus_rtu_get_status(&st);
    CHECK(!st.bus[1].online);
    CHECK_F(st.bus[1].b, 0, 0.01);

    /* a failed read of A after the switch does not report B as failed */
    fake_uart_reset();
    poll_deye(1, 0, 1, gen_a);
    CHECK(!fake_rtu_deye_failed);

    /* B's own first measurement, under the new generation, is what counts */
    fake_uart_reset();
    push_bat_answer(2, 15, 0);
    poll_deye(1, 0, 2, s_cfg_gen);
    float soc = -1;
    CHECK(modbus_rtu_deye_soc(&soc, NULL));
    CHECK_F(soc, 15, 0.01);
    CHECK(fake_rtu_deye_valid);
    CHECK_F(fake_rtu_deye_soc, 15, 0.01);

    /* the switch falls AFTER the battery answer, during the rest of the
     * round: the battery value was handed over while A was still configured,
     * set_cfg blanks it -- and the round's end must not bring A back */
    a6_start();
    gen_a = s_cfg_gen;
    push_bat_answer(1, 80, 500);
    t_sw_at = 2;                                     /* the read of the grid block */
    fake_uart_on_read = t_switch_to_b;
    poll_deye(1, 0, 1, gen_a);
    CHECK_I(s_cfg.bus[1].slave_id, 2);
    a6_nothing_of_a_is_fresh();
    mb_deye_live_t l;
    modbus_rtu_get_deye_live(&l);
    CHECK(!l.valid);                                 /* A's round never became the live state */
    CHECK_F(l.bat_soc, 0, 0.01);

    /* unchanged configuration: the same round is published as before */
    a6_start();
    push_bat_answer(1, 80, 500);
    poll_deye(1, 0, 1, s_cfg_gen);
    CHECK(modbus_rtu_deye_soc(&soc, NULL));
    CHECK_F(soc, 80, 0.01);
    modbus_rtu_get_deye_live(&l);
    CHECK(l.valid && l.online);
    CHECK_F(l.bat_soc, 80, 0.01);

    /* a change that leaves the buses alone (bridge port) keeps the generation */
    uint32_t g = s_cfg_gen;
    mb_rtu_cfg_t n = s_cfg; n.gw_port = 1502;
    CHECK_I(modbus_rtu_set_cfg(&n), ESP_OK);
    CHECK(s_cfg_gen == g);

    s_cfg = saved;
    memset(&s_live, 0, sizeof(s_live));
    s_live_ms = 0; s_soc_us = 0;
}

/* ------------- 1.6: the age of the state of charge ----------------------
 * A SoC is as old as its measurement. Nothing but a new, successful read of
 * the register makes it young again -- not a failed read, not a poll that
 * never comes, not the passing of a check cycle. */
static void test_soc_age_counts_from_the_measurement(void)
{
    reset_all();
    fake_time_set_ms(3000000);
    mb_rtu_cfg_t saved = s_cfg;
    s_cfg = two_bus_cfg();
    memset(&s_live, 0, sizeof(s_live));
    s_live_ms = 0; s_soc_us = 0;
    memset(&s_deye_req, 0, sizeof(s_deye_req));

    float soc = -1; uint32_t age = 0;
    CHECK(!modbus_rtu_deye_soc(&soc, &age));         /* never measured */
    CHECK(age == UINT32_MAX);
    CHECK(modbus_rtu_deye_soc_age_ms() == UINT32_MAX);

    /* one real measurement: 64 %, discharging 1500 W */
    push_bat_answer(1, 64, 1500);
    poll_deye(1, 0, 1, s_cfg_gen);
    CHECK(modbus_rtu_deye_soc(&soc, &age));
    CHECK_F(soc, 64, 0.01);
    CHECK_I(age, 0);
    CHECK(fake_rtu_deye_valid && !fake_rtu_deye_failed);
    mb_deye_live_t l;
    modbus_rtu_get_deye_live(&l);
    CHECK(l.valid && l.online);
    mb_rtu_status_t st;
    modbus_rtu_get_status(&st);
    CHECK(st.bus[1].online);

    /* only the clock runs: 180 s later the value is 180 s old -- and the
     * Deye is no longer "online", although no read ever failed */
    fake_time_advance_ms(180000);
    CHECK_I(modbus_rtu_deye_soc_age_ms(), 180000);
    modbus_rtu_get_deye_live(&l);
    CHECK(l.valid);
    CHECK(!l.online);
    CHECK_I(l.blocks, 0);
    CHECK_F(l.bat_soc, 64, 0.01);                    /* the old value is still there ... */
    CHECK(l.age_ms >= 180000);                       /* ... and says how old it is       */
    modbus_rtu_get_status(&st);
    CHECK(!st.bus[1].online);

    /* a read that FAILS does not touch the age either */
    fake_uart_reset();
    poll_deye(1, 0, 1, s_cfg_gen);                              /* no answer */
    CHECK(fake_rtu_deye_failed);                     /* failed -- not "no source" (2.1) */
    CHECK(!fake_rtu_deye_valid);
    fake_time_advance_ms(1000);
    CHECK_I(modbus_rtu_deye_soc_age_ms(), 181000);
    CHECK(modbus_rtu_deye_soc(&soc, NULL));
    CHECK_F(soc, 64, 0.01);

    /* a register that holds no percentage is no measurement */
    fake_uart_reset();
    push_bat_answer(1, 0xFFFF, 0);
    poll_deye(1, 0, 1, s_cfg_gen);
    CHECK_I(modbus_rtu_deye_soc_age_ms(), 181000);

    /* a new measurement, and only that, starts the age over */
    fake_uart_reset();
    push_bat_answer(1, 63, 1400);
    poll_deye(1, 0, 1, s_cfg_gen);
    CHECK_I(modbus_rtu_deye_soc_age_ms(), 0);
    CHECK(modbus_rtu_deye_soc(&soc, NULL));
    CHECK_F(soc, 63, 0.01);
    modbus_rtu_get_deye_live(&l);
    CHECK(l.online);

    /* the control bus is reconfigured: maybe another inverter -- not its SoC */
    mb_rtu_cfg_t n = s_cfg;
    n.bus[1].slave_id = 2;
    CHECK_I(modbus_rtu_set_cfg(&n), ESP_OK);
    CHECK(modbus_rtu_deye_soc_age_ms() == UINT32_MAX);

    s_cfg = saved;
    memset(&s_live, 0, sizeof(s_live));
    s_live_ms = 0; s_soc_us = 0;
}

/* Register requests (the /deye page, deye_ctrl) and bridge clients are served
 * ahead of the poll. Kept up without a pause they used to keep the poll from
 * ever happening. An overdue poll now goes first -- once, and short. */
static void test_requests_cannot_starve_the_poll(void)
{
    reset_all();
    fake_time_set_ms(4000000);
    mb_rtu_cfg_t saved = s_cfg;
    s_cfg = two_bus_cfg();
    memset(&s_live, 0, sizeof(s_live));
    s_live_ms = 0; s_soc_us = 0;
    s_ectr_try_us = 0;

    /* a measurement, then the next poll is due in 2 s */
    push_bat_answer(1, 70, 0);
    s_next_poll_us[1] = 0;
    memset(&s_deye_req, 0, sizeof(s_deye_req));
    do_master(1, 0, &s_cfg.bus[1], s_cfg_gen);
    CHECK_I(modbus_rtu_deye_soc_age_ms(), 0);

    /* from now on a register read is waiting on EVERY pass */
    int polls_before = (int)s_st.bus[1].polls;
    for (int i = 0; i < 5; i++) {                    /* 5 s: due, but not yet overdue */
        fake_time_advance_ms(1000);
        queue_req(false, 108, 0);
        fake_uart_reset();
        do_master(1, 0, &s_cfg.bus[1], s_cfg_gen);
        CHECK_I(fake_uart_writes, 1);                /* the request alone */
        CHECK_I(fake_uart_tx[3], 108);
        CHECK(s_deye_req.done);
    }
    CHECK_I(modbus_rtu_deye_soc_age_ms(), 5000);     /* the SoC has aged all the while */

    /* overdue by more than DEYE_POLL_STARVE_MS: the battery read goes first,
     * then the request -- two frames, and the SoC is new again */
    fake_time_advance_ms(2000);
    queue_req(false, 108, 0);
    fake_uart_reset();
    push_bat_answer(1, 69, 0);
    do_master(1, 0, &s_cfg.bus[1], s_cfg_gen);
    CHECK_I(fake_uart_writes, 2);
    CHECK_I(fake_uart_tx[3], 108);                   /* the request came last */
    CHECK(s_deye_req.done);                          /* and was served in the same pass */
    CHECK_I(modbus_rtu_deye_soc_age_ms(), 0);
    CHECK_I((int)s_st.bus[1].polls - polls_before, 1);
    float soc = 0;
    CHECK(modbus_rtu_deye_soc(&soc, NULL));
    CHECK_F(soc, 69, 0.01);

    /* ...and the request after that is served first again */
    fake_time_advance_ms(1000);
    queue_req(false, 108, 0);
    fake_uart_reset();
    do_master(1, 0, &s_cfg.bus[1], s_cfg_gen);
    CHECK_I(fake_uart_writes, 1);

    s_cfg = saved;
    memset(&s_deye_req, 0, sizeof(s_deye_req));
    memset(&s_live, 0, sizeof(s_live));
    s_live_ms = 0; s_soc_us = 0;
}

/* ------------- F04: the state of charge has its own validity -----------
 * Register 588 can hold 0xFFFF or a number above 100 while the read itself
 * succeeds. That is no state of charge: the live record carries NAN with
 * bat_soc_ok false, the last good value and its age stay as they are, and the
 * battery power of the same answer is still a measurement. 0 and 100 are
 * real values. */
static void test_a_soc_register_without_a_percentage_is_no_soc(void)
{
    mb_rtu_cfg_t saved = s_cfg;
    a6_start();                                      /* bus 1, id 1 */
    static const struct { uint16_t raw; bool ok; float soc; } cases[] = {
        { 0, true, 0 }, { 100, true, 100 }, { 101, false, NAN }, { 0xFFFF, false, NAN },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        /* a good 42 % first, so that "the last good value stays" is visible */
        fake_time_advance_ms(1000);
        fake_uart_reset();
        push_bat_answer(1, 42, 0);
        poll_deye(1, 0, 1, s_cfg_gen);
        fake_time_advance_ms(1000);

        fake_uart_reset();
        push_bat_answer(1, cases[i].raw, -700);
        poll_deye(1, 0, 1, s_cfg_gen);

        mb_deye_live_t l;
        modbus_rtu_get_deye_live(&l);
        CHECK(l.online);
        CHECK(l.blocks & MB_DEYE_BLK_BAT);           /* the battery block was read */
        CHECK_F(l.bat_p, -700, 0.01);                /* the power is a measurement */
        CHECK(l.bat_soc_ok == cases[i].ok);
        CHECK(fake_rtu_deye_valid);                  /* the energy flow keeps its power */
        CHECK_F(fake_rtu_deye_w, -700, 0.01);
        mb_rtu_status_t st;
        modbus_rtu_get_status(&st);
        float soc = -1; uint32_t age = 0;
        CHECK(modbus_rtu_deye_soc(&soc, &age));
        if (cases[i].ok) {
            CHECK_F(l.bat_soc, cases[i].soc, 0.01);
            CHECK_F(fake_rtu_deye_soc, cases[i].soc, 0.01);
            CHECK_F(st.bus[1].b, cases[i].soc, 0.01);
            CHECK_F(soc, cases[i].soc, 0.01);        /* the new measurement ... */
            CHECK_I(age, 0);                         /* ... starts the age over  */
        } else {
            CHECK(isnan(l.bat_soc));                 /* never 65535 or 101 */
            CHECK(isnan(fake_rtu_deye_soc));
            CHECK(isnan(st.bus[1].b));
            CHECK_F(soc, 42, 0.01);                  /* the last GOOD value ...  */
            CHECK_I(age, 1000);                      /* ... with its own age     */
        }
    }

    /* a failed battery read: the flag goes, the old number is no measurement */
    fake_uart_reset();
    push_bat_answer(1, 55, 0);
    poll_deye(1, 0, 1, s_cfg_gen);
    fake_uart_reset();
    poll_deye(1, 0, 1, s_cfg_gen);                   /* no answer */
    mb_deye_live_t l;
    modbus_rtu_get_deye_live(&l);
    CHECK(!l.bat_soc_ok);

    /* and an aged record says so too */
    fake_uart_reset();
    push_bat_answer(1, 55, 0);
    poll_deye(1, 0, 1, s_cfg_gen);
    modbus_rtu_get_deye_live(&l);
    CHECK(l.bat_soc_ok);
    fake_time_advance_ms(MB_DEYE_ONLINE_MAX_AGE_MS + 1000);
    modbus_rtu_get_deye_live(&l);
    CHECK(!l.bat_soc_ok);

    memset(&s_live, 0, sizeof(s_live));
    s_live_ms = 0; s_soc_us = 0;
    fake_uart_reset();
    s_cfg = saved;
}

/* ------------- F06: a register request is bound to its device -----------
 * Device 1 holds 111 in register 108, device 2 holds 222 (and 333 in 109). */
static void push_reg_answer(uint8_t slave, uint16_t val)
{
    uint8_t f[7] = { slave, 0x03, 2, (uint8_t)(val >> 8), (uint8_t)val };
    uint16_t c = crc16(f, 5);
    f[5] = (uint8_t)(c & 0xFF); f[6] = (uint8_t)(c >> 8);
    fake_uart_rx_push(f, sizeof(f));
}

static void push_write_echo(uint8_t slave, uint16_t addr)
{
    uint8_t f[8] = { slave, 0x10, (uint8_t)(addr >> 8), (uint8_t)addr, 0, 1 };
    uint16_t c = crc16(f, 6);
    f[6] = (uint8_t)(c & 0xFF); f[7] = (uint8_t)(c >> 8);
    fake_uart_rx_push(f, sizeof(f));
}

static void t_set_slave(uint8_t id)
{
    mb_rtu_cfg_t n = s_cfg;
    n.bus[1].slave_id = id;
    CHECK_I(modbus_rtu_set_cfg(&n), ESP_OK);
}

static uint32_t f06_seq1, f06_seq2;
static int      f06_rc1;
/* During the advanced poll of device 1: the id is switched to 2, the waiting
 * caller of request 1 is told (it is refused, nothing was sent for it), and
 * the next caller queues a read for device 2. */
static void f06_switch_during_poll(void)
{
    fake_uart_on_read = NULL;
    t_set_slave(2);
    f06_rc1 = 0;
    CHECK(deye_req_collect(f06_seq1, false, 1, &(uint16_t){ 0 }, &f06_rc1));
    portENTER_CRITICAL(&s_mux);
    s_deye_req.pending = false;                      /* deye_req_run's tidy-up */
    portEXIT_CRITICAL(&s_mux);
    int rc = -1;
    f06_seq2 = deye_req_post(false, 108, 1, 0, -1, 0, &rc);
    CHECK_I(rc, 0);
}

static uint32_t f06_seq4;
/* While the answer to request 3 is on the wire, its caller gives up and the
 * next one queues request 4. */
static void f06_next_caller_during_answer(void)
{
    fake_uart_on_read = NULL;
    int rc = -1;
    f06_seq4 = deye_req_post(false, 109, 1, 0, -1, 0, &rc);
    CHECK_I(rc, 0);
}

static void f06_switch_back_during_answer(void)
{
    fake_uart_on_read = NULL;
    t_set_slave(1);
}

static void test_a_register_request_goes_to_its_own_device(void)
{
    mb_rtu_cfg_t saved = s_cfg;
    a6_start();                                      /* bus 1, id 1 = device 1 */
    s_next_poll_us[1] = 0;                           /* the poll is long overdue */

    /* request 1, for device 1, waits -- and the poll goes first */
    f06_seq1 = queue_req(false, 108, 0);
    CHECK_I(s_deye_req.slave, 1);
    CHECK_I(s_deye_req.bus, 1);
    CHECK(s_deye_req.gen == s_cfg_gen);
    uint32_t gen_1 = s_cfg_gen;
    fake_uart_reset();
    push_bat_answer(1, 80, 0);                       /* device 1 answers the poll */
    push_reg_answer(1, 111);                         /* and would answer a read too */
    fake_uart_on_read = f06_switch_during_poll;
    do_master(1, 0, &s_cfg.bus[1], gen_1);           /* the pass still works by gen 1 */

    CHECK_I(s_cfg.bus[1].slave_id, 2);
    CHECK_I(f06_rc1, MB_DEYE_REQ_ERR_TARGET);        /* request 1 refused, not re-addressed */
    CHECK_I(fake_uart_writes, 1);                    /* the poll alone: nothing for request 2 */
    CHECK_I(fake_uart_tx[0], 1);
    CHECK(f06_seq2 != 0 && f06_seq2 != f06_seq1);
    CHECK(s_deye_req.pending && !s_deye_req.done);   /* request 2 waits for its device */
    CHECK_I(s_deye_req.slave, 2);
    CHECK(s_deye_req.gen == s_cfg_gen);

    /* the next pass works by the new configuration: device 2 is asked */
    fake_uart_reset();
    push_reg_answer(2, 222);
    do_master(1, 0, &s_cfg.bus[1], s_cfg_gen);
    CHECK_I(fake_uart_writes, 1);
    CHECK_I(fake_uart_tx[0], 2);
    uint16_t v = 0; int rc = -1;
    CHECK(deye_req_collect(f06_seq2, false, 1, &v, &rc));
    CHECK_I(rc, 0);
    CHECK_I(v, 222);                                 /* device 2's register, not 111 */

    /* a stale answer is never handed to a newer request */
    uint32_t seq3 = queue_req(false, 108, 0);
    fake_uart_reset();
    push_reg_answer(2, 222);
    fake_uart_on_read = f06_next_caller_during_answer;
    do_master(1, 0, &s_cfg.bus[1], s_cfg_gen);
    CHECK_I(fake_uart_writes, 1);                    /* request 3 went out ... */
    CHECK(f06_seq4 != seq3);
    CHECK(s_deye_req.seq == f06_seq4);
    CHECK(s_deye_req.pending && !s_deye_req.done);   /* ... its answer did not land on 4 */
    CHECK_I(s_deye_req.result[0], 0);
    CHECK(!deye_req_collect(seq3, false, 1, &v, &rc));   /* nor on 3's place */
    fake_uart_reset();
    push_reg_answer(2, 333);
    do_master(1, 0, &s_cfg.bus[1], s_cfg_gen);
    v = 0;
    CHECK(deye_req_collect(f06_seq4, false, 1, &v, &rc));
    CHECK_I(rc, 0);
    CHECK_I(v, 333);                                 /* request 4 gets ITS answer */
    CHECK_I(fake_uart_tx[3], 109);

    /* a write whose answer comes back after the switch is not confirmed */
    uint32_t seq5 = queue_req(true, 108, 7);
    fake_uart_reset();
    push_write_echo(2, 108);
    fake_uart_on_read = f06_switch_back_during_answer;
    do_master(1, 0, &s_cfg.bus[1], s_cfg_gen);
    CHECK_I(fake_uart_tx[0], 2);
    CHECK(deye_req_collect(seq5, true, 0, NULL, &rc));
    CHECK_I(rc, MB_DEYE_REQ_ERR_TARGET);

    /* queued, then reconfigured before the bus task came: refused unsent */
    uint32_t seq6 = queue_req(false, 108, 0);
    t_set_slave(2);
    fake_uart_reset();
    do_master(1, 0, &s_cfg.bus[1], s_cfg_gen);
    CHECK_I(fake_uart_writes, 0);
    CHECK(deye_req_collect(seq6, false, 1, &v, &rc));
    CHECK_I(rc, MB_DEYE_REQ_ERR_TARGET);

    /* a caller that names its device: nothing is queued for another one */
    memset(&s_deye_req, 0, sizeof(s_deye_req));
    rc = 0;
    CHECK(deye_req_post(false, 108, 1, 0, 1, 1, &rc) == 0);   /* device 1 is gone */
    CHECK_I(rc, MB_DEYE_REQ_ERR_TARGET);
    CHECK(!s_deye_req.pending);
    CHECK(deye_req_post(false, 108, 1, 0, 1, 2, &rc) != 0);   /* device 2 is it */
    CHECK_I(rc, 0);
    CHECK_I(s_deye_req.slave, 2);

    /* no control bus at all: refused at once, not after a 3-s wait */
    memset(&s_deye_req, 0, sizeof(s_deye_req));
    mb_rtu_cfg_t n = s_cfg;
    n.bus[1].enabled = 0;
    CHECK_I(modbus_rtu_set_cfg(&n), ESP_OK);
    CHECK(deye_req_post(false, 108, 1, 0, -1, 0, &rc) == 0);
    CHECK_I(rc, -103);

    memset(&s_deye_req, 0, sizeof(s_deye_req));
    memset(&s_live, 0, sizeof(s_live));
    s_live_ms = 0; s_soc_us = 0;
    fake_uart_reset();
    s_cfg = saved;
}

/* ------------- 2.4a: "grid meter stale", by the age of the reading ------
 * Not by whether the emulation has gone silent: that is only updated when
 * the Deye asks, and with unbounded bridging it never happens at all. */
static void test_grid_feed_state_goes_by_the_age_of_the_reading(void)
{
    reset_all();
    mb_rtu_cfg_t saved = s_cfg;
    memset(&s_cfg, 0, sizeof(s_cfg));
    clamp_cfg(&s_cfg);
    s_cfg.bus[0] = slave_bus();
    uint32_t age = 7;

    /* no grid meter at all: nothing that could be stale */
    fake_grid_slot_no = -1;
    CHECK_I(modbus_rtu_grid_feed_state(&age), MB_GRID_FEED_NONE);
    CHECK(age == UINT32_MAX);

    fake_grid_slot_no = 0;
    fake_grid_has_reading = true;
    fake_grid_age_ms = 900;
    CHECK_I(modbus_rtu_grid_feed_state(&age), MB_GRID_FEED_FRESH);
    CHECK_I(age, 900);
    fake_grid_age_ms = MB_CTRL_MAX_AGE_MS;
    CHECK_I(modbus_rtu_grid_feed_state(NULL), MB_GRID_FEED_FRESH);

    /* stale -- and NOT ONE request of the Deye was needed to notice */
    fake_grid_age_ms = MB_CTRL_MAX_AGE_MS + 1;
    CHECK_I(modbus_rtu_grid_feed_state(&age), MB_GRID_FEED_BRIDGED);
    CHECK_I(age, MB_CTRL_MAX_AGE_MS + 1);
    fake_grid_age_ms = MB_CTRL_MAX_AGE_MS + MB_SLAVE_HOLD_DEFAULT_S * 1000u;
    CHECK_I(modbus_rtu_grid_feed_state(NULL), MB_GRID_FEED_BRIDGED);
    fake_grid_age_ms += 1;                           /* the bridge window is over */
    CHECK_I(modbus_rtu_grid_feed_state(NULL), MB_GRID_FEED_SILENT);

    /* another window */
    s_cfg.slave_hold_s = 10;
    fake_grid_age_ms = MB_CTRL_MAX_AGE_MS + 9000;
    CHECK_I(modbus_rtu_grid_feed_state(NULL), MB_GRID_FEED_BRIDGED);
    fake_grid_age_ms = MB_CTRL_MAX_AGE_MS + 11000;
    CHECK_I(modbus_rtu_grid_feed_state(NULL), MB_GRID_FEED_SILENT);

    /* unbounded bridging: never silent -- and still not "fresh", for hours */
    s_cfg.slave_hold_s = MB_SLAVE_HOLD_FOREVER;
    fake_grid_age_ms = 3 * 3600 * 1000u;
    CHECK_I(modbus_rtu_grid_feed_state(&age), MB_GRID_FEED_BRIDGED);
    CHECK_I(age, 3 * 3600 * 1000u);
    s_cfg.slave_hold_s = 0;

    /* no bus emulates a meter: stale all the same, just nobody regulates on it */
    s_cfg.bus[0].enabled = 0;
    fake_grid_age_ms = 20000;
    CHECK_I(modbus_rtu_grid_feed_state(NULL), MB_GRID_FEED_STALE);
    fake_grid_age_ms = 1000;
    CHECK_I(modbus_rtu_grid_feed_state(NULL), MB_GRID_FEED_FRESH);
    s_cfg.bus[0].enabled = 1;

    /* a meter is configured but has not delivered anything yet (new meter
     * chosen 90 s ago): no age to give, and by now past the bridge */
    fake_grid_has_reading = false;
    fake_grid_age_ms = 2000;
    CHECK_I(modbus_rtu_grid_feed_state(&age), MB_GRID_FEED_BRIDGED);
    CHECK(age == UINT32_MAX);
    fake_grid_age_ms = 90000;
    CHECK_I(modbus_rtu_grid_feed_state(NULL), MB_GRID_FEED_SILENT);

    CHECK(modbus_rtu_grid_feed_text(MB_GRID_FEED_FRESH)[0] == '\0');
    CHECK(modbus_rtu_grid_feed_text(MB_GRID_FEED_NONE)[0] == '\0');
    CHECK(modbus_rtu_grid_feed_text(MB_GRID_FEED_BRIDGED)[0] != '\0');
    CHECK(modbus_rtu_grid_feed_text(MB_GRID_FEED_SILENT)[0] != '\0');
    CHECK(modbus_rtu_grid_feed_text(MB_GRID_FEED_STALE)[0] != '\0');
    s_cfg = saved;
}

/* ------------- 2.4b: "hold correction sent" means power registers -------
 * The Deye asks for the frequency. The answer is produced and goes out --
 * and carries nothing of the hold. It used to renew "sent" all the same. */
static void test_hold_is_only_sent_with_power_registers(void)
{
    CHECK(sdm630_has_power(0x000C, 2));              /* P L1 */
    CHECK(sdm630_has_power(0x0010, 2));              /* P L3 */
    CHECK(sdm630_has_power(0x0034, 2));              /* total */
    CHECK(sdm630_has_power(0x0000, 18));             /* the whole phase block */
    CHECK(sdm630_has_power(0x0011, 1));
    CHECK(!sdm630_has_power(0x0000, 6));             /* voltages */
    CHECK(!sdm630_has_power(0x0006, 6));             /* currents */
    CHECK(!sdm630_has_power(0x0012, 2));
    CHECK(!sdm630_has_power(0x0046, 2));             /* frequency */
    CHECK(!sdm630_has_power(0x0036, 2));

    reset_all();
    fake_time_set_ms(5000000);
    slave_warmup();
    mb_rtu_cfg_t saved = s_cfg;
    mb_rtu_bus_cfg_t c = slave_bus();
    s_cfg.bus[0] = c;
    s_hold_sent_ms = 0; s_sent_pw_ms = 0;
    mb_hold_state_t h;
    mb_served_t sv;

    fake_grid_fresh = true; fake_grid_w = 400;
    bat_live(1200, -1200);
    modbus_rtu_set_lock(3600);

    /* only the frequency is asked for, once a second, for a minute */
    modbus_rtu_get_served(&sv);
    uint32_t ans0 = sv.answered;
    for (int i = 0; i < 60; i++) {
        fake_time_advance_ms(1000);
        bat_live(1200, -1200);
        fake_uart_reset();
        push_request(1, 4, 0x0046, 2);
        do_slave(0, 0, &c);
        CHECK_I(fake_uart_writes, 1);                /* it IS answered */
    }
    modbus_rtu_get_served(&sv);
    CHECK_I(sv.answered - ans0, 60);
    CHECK(!sv.sent_valid);                           /* no power value has gone out */
    modbus_rtu_get_hold_state(&h);
    CHECK(h.requested);
    CHECK(!h.sent);                                  /* correction still pending */
    CHECK_I(h.why, MB_HOLD_WHY_NOT_POLLED);

    /* the UART takes nothing: asked for power, but nothing was sent */
    fake_uart_reset();
    fake_uart_write_fail = true;
    uint32_t errs0 = s_st.bus[0].errs;
    push_request(1, 4, 0x000C, 2);
    do_slave(0, 0, &c);
    modbus_rtu_get_served(&sv);
    CHECK_I(sv.answered - ans0, 60);                 /* not counted as an answer */
    CHECK_I(s_st.bus[0].errs - errs0, 1);
    modbus_rtu_get_hold_state(&h);
    CHECK(!h.sent);

    /* the power registers, and the UART takes them: now it is sent */
    fake_uart_reset();
    push_request(1, 4, 0x000C, 2);
    do_slave(0, 0, &c);
    CHECK_F(answered_l1(), -400, 0.5);
    modbus_rtu_get_hold_state(&h);
    CHECK(h.sent);
    CHECK_I(h.why, MB_HOLD_WHY_OK);
    modbus_rtu_get_served(&sv);
    CHECK(sv.sent_valid);
    CHECK_F(sv.sent_total, -1200, 1.0);

    /* frequency requests in between neither renew nor clear the mark: it
     * runs out by itself */
    fake_time_advance_ms(MB_HOLD_SENT_MAX_MS - 2000);
    bat_live(1200, -1200);
    fake_uart_reset();
    push_request(1, 4, 0x0046, 2);
    do_slave(0, 0, &c);
    modbus_rtu_get_hold_state(&h);
    CHECK(h.sent);
    fake_time_advance_ms(4000);
    bat_live(1200, -1200);
    fake_uart_reset();
    push_request(1, 4, 0x0046, 2);
    do_slave(0, 0, &c);
    modbus_rtu_get_hold_state(&h);
    CHECK(!h.sent);
    modbus_rtu_get_served(&sv);
    CHECK_F(sv.sent_total, -1200, 1.0);              /* still the last POWER answer */

    modbus_rtu_set_lock(0);
    s_cfg = saved;
    memset(&s_live, 0, sizeof(s_live));
    s_live_ms = 0;
}

/* ------------- 3.3: started means everything is there ------------------- */
static void test_started_means_every_resource_exists(void)
{
    reset_all();
    s_started = false;
    s_deye_req_mtx = NULL;
    CHECK(!modbus_rtu_started());
    CHECK_I(modbus_rtu_deye_read(108, 1, &(uint16_t){ 0 }), -101);   /* what a missing mutex means */

    CHECK_I(modbus_rtu_start(), ESP_OK);
    CHECK(modbus_rtu_started());
    CHECK(s_deye_req_mtx != NULL);

    /* any one of them missing: not started */
    SemaphoreHandle_t m = s_deye_req_mtx;
    s_deye_req_mtx = NULL;
    CHECK(!modbus_rtu_started());
    s_deye_req_mtx = m;
    SemaphoreHandle_t d = s_txn[1].done;
    s_txn[1].done = NULL;
    CHECK(!modbus_rtu_started());
    s_txn[1].done = d;
    CHECK(modbus_rtu_started());
}

/* --------------------- efficiency by power (the curve) ------------------ */

static void reset_curve(void)
{
    fake_nvs_reset_eff();
    memset(&s_curve, 0, sizeof(s_curve));
    s_curve.ver = MB_EFF_CURVE_VER; s_curve.nbins = MB_EFF_BINS;
    s_curve_dirty = false;
}

static void test_bins_follow_the_edges(void)
{
    CHECK_I(mb_eff_bin_of(0), 0);
    CHECK_I(mb_eff_bin_of(149.9f), 0);
    CHECK_I(mb_eff_bin_of(150), 1);
    CHECK_I(mb_eff_bin_of(999), 4);
    CHECK_I(mb_eff_bin_of(1000), 5);
    CHECK_I(mb_eff_bin_of(1249), 5);
    CHECK_I(mb_eff_bin_of(1250), 6);            /* 250 W steps from 1 to 5 kW */
    CHECK_I(mb_eff_bin_of(4999), 20);
    CHECK_I(mb_eff_bin_of(5000), 21);
    CHECK_I(mb_eff_bin_of(19999), 27);
    CHECK_I(mb_eff_bin_of(20000), 28);
    CHECK_I(mb_eff_bin_of(45000), 28);          /* the last bin is open */
    CHECK_I(MB_EFF_BIN_LO[MB_EFF_BINS - 1], 20000);
    for (int i = 1; i < MB_EFF_BINS; i++) CHECK(MB_EFF_BIN_LO[i] > MB_EFF_BIN_LO[i - 1]);
}

static void test_a_round_adds_energy_and_time(void)
{
    reset_curve();
    eff_bin_add(&s_curve.dis[5], 1000.0f, 940.0f, 2000000);    /* 2 s */
    eff_bin_add(&s_curve.dis[5], 1000.0f, -30.0f, 2000000);    /* AC drawn: out 0 */
    CHECK_F(s_curve.dis[5].in_wh, 2000.0 * 2 / 3600, 1e-4);
    CHECK_F(s_curve.dis[5].out_wh, 940.0 * 2 / 3600, 1e-4);
    CHECK_I(s_curve.dis[5].s, 4);
    CHECK(s_curve_dirty);
}

static void test_the_curve_survives_a_restart(void)
{
    reset_curve();
    eff_bin_add(&s_curve.chg[17], 4000.0f, 3800.0f, 2000000);
    eff_bin_add(&s_curve.idle, 60.0f, 0.0f, 2000000);
    eff_curve_save(true);
    CHECK(!s_curve_dirty);

    mb_eff_curve_t before = s_curve;
    memset(&s_curve, 0, sizeof(s_curve));
    eff_curve_load();
    CHECK(memcmp(&s_curve, &before, sizeof(before)) == 0);
}

static void test_a_failed_save_is_retried(void)
{
    reset_curve();
    eff_bin_add(&s_curve.dis[3], 600.0f, 540.0f, 2000000);
    fake_nvs_fail = true;
    eff_curve_save(true);
    CHECK(s_curve_dirty);                       /* still owed */
    fake_nvs_fail = false;
    eff_curve_save(true);
    CHECK(!s_curve_dirty);
}

static void test_an_unchanged_curve_is_not_rewritten(void)
{
    reset_curve();
    eff_bin_add(&s_curve.dis[3], 600.0f, 540.0f, 2000000);
    eff_curve_save(true);
    fake_nvs_fail = true;                       /* a write now would fail ... */
    eff_curve_save(true);
    CHECK(!s_curve_dirty);                      /* ... but none is attempted */
    fake_nvs_fail = false;
}

static void test_a_foreign_or_damaged_curve_is_discarded(void)
{
    reset_curve();
    eff_bin_add(&s_curve.dis[3], 600.0f, 540.0f, 2000000);
    s_curve.nbins = MB_EFF_BINS + 1;            /* written by another layout */
    eff_curve_save(true);
    memset(&s_curve, 0, sizeof(s_curve));
    eff_curve_load();
    CHECK_F(s_curve.dis[3].in_wh, 0, 0);

    reset_curve();
    eff_bin_add(&s_curve.dis[3], 600.0f, 540.0f, 2000000);
    s_curve.chg[2].out_wh = NAN;
    eff_curve_save(true);
    memset(&s_curve, 0, sizeof(s_curve));
    eff_curve_load();
    CHECK_F(s_curve.dis[3].in_wh, 0, 0);        /* all of it, not just the bad bin */
}

static void test_reset_empties_and_saves(void)
{
    reset_curve();
    eff_bin_add(&s_curve.dis[3], 600.0f, 540.0f, 2000000);
    eff_curve_save(true);
    modbus_rtu_reset_eff_curve();
    CHECK_I(s_curve.dis[3].s, 0);
    CHECK_I(s_curve.ver, MB_EFF_CURVE_VER);
    memset(&s_curve, 0xFF, sizeof(s_curve));
    eff_curve_load();
    CHECK_I(s_curve.dis[3].s, 0);               /* the empty curve is what was stored */
}

int main(void)
{
    RUN(test_stale_serves_zero);
    RUN(test_fresh_no_phase_data_splits_evenly);
    RUN(test_setpoint_shifts_what_the_deye_sees);
    RUN(test_per_phase_data_is_used_as_is);
    RUN(test_manipulation_off_changes_nothing);
    RUN(test_manipulation_modes);
    RUN(test_manipulation_rejects_garbage);
    RUN(test_setpoint_is_bounded);
    RUN(test_crc16_matches_reference);
    RUN(test_sdm630_response_shape);
    RUN(test_clamp_cfg_fills_defaults);
    RUN(test_set_cfg_is_a_noop_when_nothing_changed);
    RUN(test_bridge_change_keeps_the_deye_reading);
    RUN(test_slave_answers_a_valid_request);
    RUN(test_slave_ignores_what_is_not_for_it);
    RUN(test_stale_bridges_with_zero_then_goes_silent);
    RUN(test_hold_forever_keeps_the_old_behaviour);
    RUN(test_manipulation_expires_on_its_own);
    RUN(test_manipulation_is_off_after_a_restart);
    RUN(test_selftest_accepts_either_bus_as_master);
    RUN(test_selftest_refuses_without_a_partner);
    RUN(test_selftest_refuses_when_a_bus_is_switched_off);
    RUN(test_selftest_says_which_half_is_missing);
    RUN(test_hold_ramps_a_discharging_deye_to_zero);
    RUN(test_hold_still_takes_a_surplus);
    RUN(test_lock_holds_and_survives_the_managers_release);
    RUN(test_hold_never_touches_a_stale_reading);
    RUN(test_hold_expires_and_needs_fresh_output);
    RUN(test_old_phases_do_not_override_the_new_total);
    RUN(test_silence_on_purpose_is_not_a_deaf_bus);
    RUN(test_lock_requested_is_not_lock_working);
    RUN(test_two_masters_one_control_bus);
    RUN(test_the_control_target_cannot_move_while_locked);
    RUN(test_target_is_picked_and_locked_in_one_step);
    RUN(test_a_late_answer_of_the_old_address_is_dropped);
    RUN(test_soc_age_counts_from_the_measurement);
    RUN(test_requests_cannot_starve_the_poll);
    RUN(test_a_soc_register_without_a_percentage_is_no_soc);
    RUN(test_a_register_request_goes_to_its_own_device);
    RUN(test_grid_feed_state_goes_by_the_age_of_the_reading);
    RUN(test_hold_is_only_sent_with_power_registers);
    RUN(test_started_means_every_resource_exists);
    RUN(test_bins_follow_the_edges);
    RUN(test_a_round_adds_energy_and_time);
    RUN(test_the_curve_survives_a_restart);
    RUN(test_a_failed_save_is_retried);
    RUN(test_an_unchanged_curve_is_not_rewritten);
    RUN(test_a_foreign_or_damaged_curve_is_discarded);
    RUN(test_reset_empties_and_saves);
    return t_report("modbus_rtu");
}
