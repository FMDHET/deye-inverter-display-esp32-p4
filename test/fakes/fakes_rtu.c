/* Fakes for the RS485 side that deye_ctrl.c talks to, plus the two NVS keys it
 * uses. Kept apart from fakes.c because that one is linked with the suite that
 * *includes* modbus_rtu.c -- the same symbols would collide.
 *
 * The register file is the point of this fake: the code under test writes a
 * register and reads it back to check the inverter really took it. So the fake
 * has to be able to say "written but not applied", which is precisely the
 * silent failure the read-back was added for.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "esp_err.h"
#include "nvs.h"
#include "fakes_rtu.h"

/* The inverter's registers, as far as anyone here cares. */
static uint16_t s_regs[512];

fake_rtu_write_t fake_rtu_log[64];
int              fake_rtu_log_n;
int              fake_rtu_write_rc;      /* != 0 -> every write fails      */
int              fake_rtu_read_rc;       /* != 0 -> every read-back fails  */
bool             fake_rtu_deaf;          /* writes "succeed" but change nothing */
uint16_t         fake_rtu_fail_addr;
uint16_t         fake_rtu_deaf_addr;
int              fake_rtu_fail_from;
bool             fake_rtu_no_block;
int              fake_rtu_accesses;
int              fake_rtu_reads;

void fake_rtu_keep_regs_reset(void)
{
    memset(fake_rtu_log, 0, sizeof(fake_rtu_log));
    fake_rtu_log_n    = 0;
    fake_rtu_write_rc = 0;
    fake_rtu_read_rc  = 0;
    fake_rtu_deaf     = false;
    fake_rtu_fail_addr = 0;
    fake_rtu_deaf_addr = 0;
    fake_rtu_fail_from = 0;
    fake_rtu_no_block  = false;
    fake_rtu_accesses  = 0;
    fake_rtu_reads     = 0;
    fake_rtu_on_access = NULL;
}

void fake_rtu_soc_reset(void);
void fake_rtu_reset(void)
{
    memset(s_regs, 0, sizeof(s_regs));
    fake_rtu_keep_regs_reset();
    fake_rtu_soc_reset();
}

/* Counts the access; true when the bus is "dead" from here on. */
static bool bus_dead(void)
{
    fake_rtu_accesses++;
    return fake_rtu_fail_from && fake_rtu_accesses >= fake_rtu_fail_from;
}

uint16_t fake_rtu_reg(uint16_t addr)
{
    return addr < 512 ? s_regs[addr] : 0;
}

void fake_rtu_set_reg(uint16_t addr, uint16_t val)
{
    if (addr < 512) s_regs[addr] = val;
}

int fake_rtu_wrote(uint16_t addr)
{
    int n = 0;
    for (int i = 0; i < fake_rtu_log_n; i++)
        if (fake_rtu_log[i].addr == addr) n++;
    return n;
}

void (*fake_rtu_on_access)(int n, uint16_t addr, bool write);
int     fake_rtu_bus = 0;
uint8_t fake_rtu_slave = 1;
bool    fake_rtu_locked;
void modbus_rtu_deye_target(int *bus, uint8_t *slave) { if (bus) *bus = fake_rtu_bus; if (slave) *slave = fake_rtu_slave; }
void modbus_rtu_deye_target_lock(bool on) { fake_rtu_locked = on; }
/* Target and lock in one step; no bus (fake_rtu_bus < 0) -> nothing locked. */
esp_err_t modbus_rtu_deye_target_acquire(int *bus, uint8_t *slave)
{
    if (fake_rtu_bus < 0) { if (bus) *bus = -1; if (slave) *slave = 0; return ESP_ERR_NOT_FOUND; }
    if (bus) *bus = fake_rtu_bus;
    if (slave) *slave = fake_rtu_slave;
    fake_rtu_locked = true;
    return ESP_OK;
}
bool modbus_rtu_deye_target_locked(void) { return fake_rtu_locked; }

/* The Deye's SoC with the age of its measurement (modbus_rtu_deye_soc). */
extern int64_t fake_now_us;              /* fakes.c */
bool    fake_rtu_soc_measured;
float   fake_rtu_soc;
int64_t fake_rtu_soc_at_ms;
void fake_rtu_set_soc(float soc)
{
    fake_rtu_soc_measured = true;
    fake_rtu_soc          = soc;
    fake_rtu_soc_at_ms    = fake_now_us / 1000;
}
void fake_rtu_soc_reset(void) { fake_rtu_soc_measured = false; fake_rtu_soc = 0; fake_rtu_soc_at_ms = 0; }
bool modbus_rtu_deye_soc(float *soc, uint32_t *age_ms)
{
    if (!fake_rtu_soc_measured) return false;
    int64_t age = fake_now_us / 1000 - fake_rtu_soc_at_ms;
    if (soc)    *soc = fake_rtu_soc;
    if (age_ms) *age_ms = age < 0 ? 0 : (uint32_t)age;
    return true;
}

static void hook(uint16_t addr, bool write)
{
    if (!fake_rtu_on_access) return;
    void (*f)(int, uint16_t, bool) = fake_rtu_on_access;
    f(fake_rtu_accesses + 1, addr, write);
}

int modbus_rtu_deye_write(uint16_t addr, uint16_t val)
{
    hook(addr, true);
    if (fake_rtu_log_n < (int)(sizeof(fake_rtu_log) / sizeof(fake_rtu_log[0]))) {
        fake_rtu_log[fake_rtu_log_n].addr = addr;
        fake_rtu_log[fake_rtu_log_n].val  = val;
        fake_rtu_log_n++;
    }
    if (bus_dead()) return -1;
    if (fake_rtu_write_rc) return fake_rtu_write_rc;
    if (fake_rtu_fail_addr && addr == fake_rtu_fail_addr) return -1;
    if (fake_rtu_deaf_addr && addr == fake_rtu_deaf_addr) return 0;
    if (!fake_rtu_deaf && addr < 512) s_regs[addr] = val;
    return 0;
}

int modbus_rtu_deye_read(uint16_t addr, uint16_t count, uint16_t *out)
{
    hook(addr, false);
    fake_rtu_reads++;
    if (bus_dead()) return -1;
    if (fake_rtu_read_rc) return fake_rtu_read_rc;
    if (fake_rtu_no_block && count > 1) return -2;
    for (uint16_t i = 0; i < count; i++)
        out[i] = (addr + i) < 512 ? s_regs[addr + i] : 0;
    return 0;
}

/* --------------------------- NVS: forced mode -------------------------- */

extern bool fake_nvs_fail;               /* shared knob, defined in fakes.c */

static uint8_t  s_mode_stored;
static uint16_t s_power_stored;
static uint8_t  s_tbus = 0xFF, s_tslave = 0xFF;
void nvs_store_get_deye_target(uint8_t *bus, uint8_t *slave) { if (bus) *bus = s_tbus; if (slave) *slave = s_tslave; }
esp_err_t nvs_store_set_deye_target(uint8_t bus, uint8_t slave)
{
    if (fake_nvs_fail) return ESP_FAIL;
    s_tbus = bus; s_tslave = slave;
    return ESP_OK;
}

/* The own Normal profile: one blob, as nvs_store keeps it. */
uint8_t fake_nprof_blob[64];
size_t  fake_nprof_len;                  /* 0 = nothing stored */
esp_err_t nvs_store_get_deye_nprof(void *buf, size_t len)
{
    if (!fake_nprof_len) return ESP_ERR_NVS_NOT_FOUND;
    memcpy(buf, fake_nprof_blob, len < fake_nprof_len ? len : fake_nprof_len);
    return ESP_OK;
}
esp_err_t nvs_store_set_deye_nprof(const void *buf, size_t len)
{
    if (fake_nvs_fail || len > sizeof(fake_nprof_blob)) return ESP_FAIL;
    memcpy(fake_nprof_blob, buf, len);
    fake_nprof_len = len;
    return ESP_OK;
}
esp_err_t nvs_store_erase_deye_nprof(void)
{
    if (fake_nvs_fail) return ESP_FAIL;
    fake_nprof_len = 0;
    return ESP_OK;
}

void fake_deye_nvs_reset(void)
{
    fake_nprof_len = 0;
    s_mode_stored  = 0;
    s_power_stored = 0;
    s_tbus = s_tslave = 0xFF;
    fake_rtu_bus = 0; fake_rtu_slave = 1; fake_rtu_locked = false;
}

void fake_deye_nvs_set(uint8_t mode, uint16_t power)
{
    s_mode_stored  = mode;
    s_power_stored = power;
}

uint8_t   nvs_store_get_deye_mode(void)  { return s_mode_stored; }
uint16_t  nvs_store_get_deye_power(void) { return s_power_stored; }

esp_err_t nvs_store_set_deye_mode(uint8_t m)
{
    if (fake_nvs_fail) return ESP_FAIL;
    s_mode_stored = m;
    return ESP_OK;
}

esp_err_t nvs_store_set_deye_power(uint16_t w)
{
    if (fake_nvs_fail) return ESP_FAIL;
    s_power_stored = w;
    return ESP_OK;
}
