#include "harness.h"

/* Which grid meter steers the Deye (mb_active_grid, modbus_tcp.h). The device
 * list of 2026-12-16: Eltako DSZ16 as grid meter, three Fronius inverters,
 * plus the Fronius Smart Meter (Symo Hybrid, unit 240) as a second one. */
#include <string.h>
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

int main(void)
{
    RUN(test_without_flag_first_wins);
    RUN(test_flag_selects);
    RUN(test_flag_on_disabled_or_wrong_role_ignored);
    RUN(test_no_grid_meter);
    RUN(test_layout_unchanged);
    return t_report("mb_grid");
}
