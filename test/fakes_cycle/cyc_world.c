/* The world of the cycle suite and everything in it that is simulated:
 * flash, the RS485 bus with its inverters, the regular Modbus-TCP poll, the
 * feeds, and the modules of the firmware that play no part in an order
 * (history, battery price, load profile, ...). See cyc_world.h.
 *
 * NOT here, because they are the real thing (compiled from ../main through
 * the cyc_*.c wrappers): energy_mgr, em_planner, em_cfg, deye_ctrl,
 * deye_force, fronius_storage, ctl_who, ctl_log, nvs_store, mqtt_fwd. */

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "cyc_pre.h"
#include "harness.h"

#include "esp_err.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "em_cfg.h"
#include "pv_forecast.h"
#include "load_profile.h"
#include "load_weather.h"
#include "em_hist.h"
#include "bat_cost.h"
#include "bat_lock.h"
#include "em_savings.h"
#include "eff_sweep.h"
#include "modbus_rtu.h"
#include "byd_energy.h"
#include "keep_ram.h"
#include "https_get.h"

cyc_world_t *W;
int64_t fake_now_us;                 /* uptime: starts at 0 with every boot */

/* LP RAM (keep_ram.c) and https_get.c's postpone clock: never postponed. */
keep_ram_t g_keep_ram;
int64_t https_postponed_since_ms(void) { return 0; }

bool cyc_task_made[CYC_TASK_N];
bool cyc_task_notified[CYC_TASK_N];
int  cyc_rtu_acc_boot, cyc_rtu_wr_boot, cyc_fr_wr_boot;
uint8_t  cyc_hist_src, cyc_hist_conf, cyc_hist_bsrc, cyc_hist_bconf, cyc_hist_bkind;
uint32_t cyc_hold_s;

static int64_t *unix_ms(void) { return &W->unix_ms; }

void cyc_world_create(void)
{
    W = mmap(NULL, sizeof(*W), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
    if (W == MAP_FAILED) { perror("mmap"); _exit(2); }
}

void cyc_sync_counts(void)
{
    W->checks += t_checks; W->fails += t_fails;
    t_checks = t_fails = 0;
}

void cyc_power_cut(void)
{
    cyc_sync_counts();
    fflush(NULL);
    _exit(0);
}

void cyc_time_pass_ms(int64_t ms)
{
    fake_now_us += ms * 1000;
    *unix_ms() += ms;
    W->unix_now = *unix_ms() / 1000;
}

time_t cyc_time(time_t *out)
{
    time_t t = (time_t)W->unix_now;
    if (out) *out = t;
    return t;
}

/* ------------------------------- tasks --------------------------------- */

static int task_id(const char *name)
{
    if (!strcmp(name, "deye_ctrl"))  return CYC_TASK_DEYE;
    if (!strcmp(name, "energy_mgr")) return CYC_TASK_EM;
    if (!strcmp(name, "em_feeds"))   return CYC_TASK_FEEDS;
    if (!strncmp(name, "mqtt", 4))   return CYC_TASK_MQTT;
    return CYC_TASK_OTHER;
}

BaseType_t cyc_task_create(void (*fn)(void *), const char *name, uint32_t stack, void *arg, unsigned prio,
                           TaskHandle_t *out, int core)
{
    (void)fn; (void)stack; (void)arg; (void)prio; (void)core;
    int id = task_id(name);
    cyc_task_made[id] = true;
    if (out) *out = (TaskHandle_t)(intptr_t)id;
    return pdPASS;
}

BaseType_t cyc_task_create_any(void (*fn)(void *), const char *name, uint32_t stack, void *arg, unsigned prio,
                               TaskHandle_t *out)
{
    return cyc_task_create(fn, name, stack, arg, prio, out, 0);
}

BaseType_t cyc_task_notify(TaskHandle_t h)
{
    int id = (int)(intptr_t)h;
    if (id > 0 && id < CYC_TASK_N) cyc_task_notified[id] = true;
    return pdTRUE;
}

/* ------------------------------ the plant ------------------------------ */

void cyc_rtu_normal_profile(cyc_rtu_dev_t *d)
{
    d->reg[142] = 2; d->reg[143] = 20000;
    d->reg[126] = 5000; d->reg[127] = 10; d->reg[128] = 40;
    for (int r = 166; r <= 171; r++) d->reg[r] = 13;
    for (int r = 172; r <= 177; r++) d->reg[r] = 0;
}

bool cyc_rtu_is_normal(const cyc_rtu_dev_t *d)
{
    if (d->reg[142] != 2 || d->reg[143] != 20000) return false;
    if (d->reg[126] != 5000 || d->reg[127] != 10 || d->reg[128] != 40) return false;
    for (int r = 166; r <= 171; r++) if (d->reg[r] != 13) return false;
    for (int r = 172; r <= 177; r++) if (d->reg[r] != 0) return false;
    return true;
}

cyc_rtu_dev_t *cyc_rtu_at(int bus, uint8_t slave)
{
    for (int i = 0; i < CYC_RTU_DEVS; i++)
        if (W->rtu[i].bus == bus && W->rtu[i].slave == slave) return &W->rtu[i];
    return NULL;
}

uint16_t *cyc_fr_reg(int dev, int reg) { return &W->fr[dev].r[reg - CYC_FR_BASE]; }

void cyc_fr_set_soc(int dev, float pct)
{
    *cyc_fr_reg(dev, CYC_FR_P(CYC_F_CHASTATE)) = isfinite(pct) ? (uint16_t)(pct * 100.0f + 0.5f) : 0xFFFF;
}

/* The register map as read from the real inverter (test_fronius_storage.c),
 * with a serial number of its own per device. */
static void fr_map(int dev, const char *sn)
{
    memset(W->fr[dev].r, 0, sizeof(W->fr[dev].r));
    *cyc_fr_reg(dev, 40000) = 0x5375; *cyc_fr_reg(dev, 40001) = 0x6E53;
    static const uint16_t chain[][3] = {
        { 40002,   1, 65 }, { 40069, 103, 50 }, { 40121, 120, 26 },
        { 40149, 121, 30 }, { 40181, 122, 44 }, { 40227, 123, 24 },
        { 40253, 160, 48 }, { 40303, 124, 24 }, { 40329, 0xFFFF, 0 },
    };
    for (size_t i = 0; i < sizeof(chain) / sizeof(chain[0]); i++) {
        *cyc_fr_reg(dev, chain[i][0]) = chain[i][1]; *cyc_fr_reg(dev, chain[i][0] + 1) = chain[i][2];
    }
    for (int i = 0; i < 16 && sn[2 * i]; i++)
        *cyc_fr_reg(dev, 40004 + 48 + i) = (uint16_t)((sn[2 * i] << 8) | (uint8_t)sn[2 * i + 1]);
    /* The operator's own values: both limits switched on (StorCtl_Mod 3),
     * 26.04 % each way, no revert timer (0), grid charge allowed. */
    static const uint16_t pl[24] = {
        7680, 100, 100, 3, 0xFFFF, 1200, 7920, 0xFFFF, 0xFFFF, 6,   /* ChaSt 6 HOLDING */
        2604, 2604, 0, 65535, 0, 1,
        0, 0, 0x8000, (uint16_t)-2, (uint16_t)-2, 0x8000, 0x8000, (uint16_t)-2,
    };
    for (int i = 0; i < 24; i++) *cyc_fr_reg(dev, CYC_FR_P(i)) = pl[i];
}

void cyc_world_reset(void)
{
    int checks = W->checks, fails = W->fails, findings = W->findings;
    memset(W, 0, sizeof(*W));
    W->checks = checks; W->fails = fails; W->findings = findings;

    /* 2026-12-25 00:01:00 UTC, one minute into a quarter hour */
    *unix_ms() = (1798156800LL + 60) * 1000;
    W->unix_now = *unix_ms() / 1000;

    /* RS485: the Deye at bus 0, id 1 -- and a second inverter of the same
     * kind at id 2 on the same bus, which nothing may ever be sent to. */
    W->rtu[0] = (cyc_rtu_dev_t){ .bus = 0, .slave = 1, .online = true, .soc = 50.0f };
    W->rtu[1] = (cyc_rtu_dev_t){ .bus = 0, .slave = 2, .online = true, .soc = 70.0f };
    cyc_rtu_normal_profile(&W->rtu[0]);
    cyc_rtu_normal_profile(&W->rtu[1]);
    W->rtu_tgt_bus = 0; W->rtu_tgt_slave = 1;
    W->rtu_answer_ms = 40; W->rtu_timeout_ms = 1000;
    W->hist_t0 = 1798156800LL;                   /* history slot 0: the quarter hour of the start */

    /* Modbus TCP: the Fronius with the BYD, and a second Fronius (unit 2). */
    snprintf(W->fr[0].ip, sizeof(W->fr[0].ip), "192.168.177.33");
    W->fr[0].unit = 1; W->fr[0].reachable = true; fr_map(0, "SN-A-0001");
    snprintf(W->fr[1].ip, sizeof(W->fr[1].ip), "192.168.177.44");
    W->fr[1].unit = 2; W->fr[1].reachable = true; fr_map(1, "SN-B-0002");
    cyc_fr_set_soc(0, 40.0f);
    cyc_fr_set_soc(1, 55.0f);
    mb_dev_cfg_t *d = &W->tcp_list[0];
    snprintf(d->ip, sizeof(d->ip), "%s", W->fr[0].ip);
    d->port = 502; d->slave = 1; d->mfr = MB_MFR_FRONIUS; d->role = MB_ROLE_INVERTER; d->enabled = 1;
    W->tcp_list_n = 1;
    W->tcp_connected = true;
    W->pv_w = 0; W->house_w = 500; W->grid_w = 500;

    /* prices: 24 h of 30 ct from the start of the quarter hour */
    price_set_t *ps = &W->prices;
    ps->total.t0 = ps->energy.t0 = 1798156800LL;
    ps->total.n = ps->energy.n = 96;
    for (int i = 0; i < EM_MAX_SLOTS; i++) ps->total.v[i] = ps->energy.v[i] = i < 96 ? 30.0f : NAN;
    ps->known = 96;
    ps->fetched = 1798156800LL - 3600;
    snprintf(ps->src, sizeof(ps->src), "tibber");
    W->price_rev = 1;
    W->plan_table = true;
}

/* --------------------------------- NVS ---------------------------------
 * As test/fakes/fakes_nvs.c (never truncating, see fakes/nvs.h), with the
 * table in the world: it is the flash, and flash survives a restart. */

static char s_ns[8][16];
static int  s_ns_n;
size_t fake_nvs_available_entries = 500;

static cyc_nvs_entry_t *nvs_find(const char *ns, const char *key, bool create)
{
    for (int i = 0; i < CYC_NVS_ENTRIES; i++)
        if (W->nvs[i].used && !strcmp(W->nvs[i].ns, ns) && !strcmp(W->nvs[i].key, key)) return &W->nvs[i];
    if (!create) return NULL;
    for (int i = 0; i < CYC_NVS_ENTRIES; i++)
        if (!W->nvs[i].used) {
            W->nvs[i].used = true;
            snprintf(W->nvs[i].ns, sizeof(W->nvs[i].ns), "%s", ns);
            snprintf(W->nvs[i].key, sizeof(W->nvs[i].key), "%s", key);
            W->nvs[i].len = 0;
            return &W->nvs[i];
        }
    return NULL;
}

static const char *ns_of(nvs_handle_t h) { return (h >= 1 && (int)h <= s_ns_n) ? s_ns[h - 1] : ""; }

esp_err_t nvs_get_stats(const char *part_name, nvs_stats_t *st)
{
    (void)part_name;
    st->total_entries = 756; st->available_entries = fake_nvs_available_entries;
    st->free_entries = fake_nvs_available_entries + 126;
    st->used_entries = 756 - st->free_entries; st->namespace_count = 8;
    return ESP_OK;
}

esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *out)
{
    (void)mode;
    for (int i = 0; i < s_ns_n; i++)
        if (!strcmp(s_ns[i], ns)) { *out = (nvs_handle_t)(i + 1); return ESP_OK; }
    if (s_ns_n >= 8) return ESP_FAIL;
    snprintf(s_ns[s_ns_n], sizeof(s_ns[0]), "%s", ns);
    *out = (nvs_handle_t)++s_ns_n;
    return ESP_OK;
}
void      nvs_close(nvs_handle_t h)  { (void)h; }
esp_err_t nvs_commit(nvs_handle_t h) { (void)h; return W->nvs_write_fail ? ESP_FAIL : ESP_OK; }

esp_err_t nvs_erase_key(nvs_handle_t h, const char *key)
{
    if (W->nvs_write_fail) return ESP_FAIL;
    cyc_nvs_entry_t *e = nvs_find(ns_of(h), key, false);
    if (!e) return ESP_ERR_NVS_NOT_FOUND;
    e->used = false;
    return ESP_OK;
}

esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len)
{
    cyc_nvs_entry_t *e = nvs_find(ns_of(h), key, false);
    if (!e) return ESP_ERR_NVS_NOT_FOUND;
    if (!out) { *len = e->len; return ESP_OK; }
    if (*len < e->len) return ESP_ERR_NVS_INVALID_LENGTH;
    memcpy(out, e->val, e->len);
    *len = e->len;
    return ESP_OK;
}

esp_err_t nvs_set_blob(nvs_handle_t h, const char *key, const void *val, size_t len)
{
    if (W->nvs_write_fail) return ESP_FAIL;
    cyc_nvs_entry_t *e = nvs_find(ns_of(h), key, true);
    if (!e || len > CYC_NVS_VAL) return ESP_FAIL;
    memcpy(e->val, val, len);
    e->len = len;
    return ESP_OK;
}

esp_err_t nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *len)
{
    return nvs_get_blob(h, key, out, len);
}
esp_err_t nvs_set_str(nvs_handle_t h, const char *key, const char *val)
{
    return nvs_set_blob(h, key, val, strlen(val) + 1);
}

#define NUM_GET(fn, type)                                                      \
    esp_err_t fn(nvs_handle_t h, const char *key, type *out)                   \
    {                                                                          \
        cyc_nvs_entry_t *e = nvs_find(ns_of(h), key, false);                   \
        if (!e || e->len != sizeof(type)) return ESP_ERR_NVS_NOT_FOUND;        \
        memcpy(out, e->val, sizeof(type));                                     \
        return ESP_OK;                                                         \
    }
#define NUM_SET(fn, type)                                                      \
    esp_err_t fn(nvs_handle_t h, const char *key, type v) { return nvs_set_blob(h, key, &v, sizeof(v)); }
NUM_GET(nvs_get_u8,  uint8_t)
NUM_SET(nvs_set_u8,  uint8_t)
NUM_GET(nvs_get_u16, uint16_t)
NUM_SET(nvs_set_u16, uint16_t)
NUM_GET(nvs_get_i32, int32_t)
NUM_SET(nvs_set_i32, int32_t)

/* The partition cannot be opened for as long as the world says so: the data
 * stays where it is (nvs_store never erases on its own). */
esp_err_t nvs_flash_init(void)  { return W->nvs_init_rc; }
esp_err_t nvs_flash_erase(void) { memset(W->nvs, 0, sizeof(W->nvs)); W->nvs_init_rc = ESP_OK; return ESP_OK; }

/* ------------------------------- RS485 ---------------------------------
 * modbus_rtu.c's side of deye_ctrl: the control target, its lock and the
 * register access. A request goes to the address configured NOW, is logged
 * with that address, and is answered only if an inverter sits there. */

static bool s_tgt_locked;            /* RAM, as in modbus_rtu.c */
cyc_rtu_mid_fn cyc_rtu_mid;          /* per boot, see cyc_world.h */
void (*cyc_pre_acquire)(void);

void modbus_rtu_deye_target(int *bus, uint8_t *slave)
{
    if (bus)   *bus = W->rtu_tgt_bus;
    if (slave) *slave = W->rtu_tgt_bus < 0 ? 0 : W->rtu_tgt_slave;
}
void (*cyc_pre_lock)(void);
void modbus_rtu_deye_target_lock(bool on)
{
    if (on && cyc_pre_lock) { void (*f)(void) = cyc_pre_lock; cyc_pre_lock = NULL; f(); }
    s_tgt_locked = on;
}
bool modbus_rtu_deye_target_locked(void)  { return s_tgt_locked; }

/* modbus_rtu_set_cfg() for the control target (mb_rtu_target_moves): with
 * no master before nothing is bound; a change that leaves bus and id alone
 * is a no-op. */
esp_err_t cyc_rtu_set_cfg(int bus, uint8_t slave)
{
    int cb = W->rtu_tgt_bus;
    if (bus < 0) slave = 0;
    if (bus == cb && (bus < 0 || slave == W->rtu_tgt_slave)) return ESP_OK;
    if (s_tgt_locked && cb >= 0) return ESP_ERR_INVALID_STATE;
    W->rtu_tgt_bus = bus;
    W->rtu_tgt_slave = slave;
    W->rtu_cfg_gen++;
    W->rtu_soc_back_ms = W->unix_ms + 2000;      /* the poll reads the new device's battery */
    return ESP_OK;
}

esp_err_t modbus_rtu_deye_target_acquire(int *bus, uint8_t *slave)
{
    if (cyc_pre_acquire) { void (*f)(void) = cyc_pre_acquire; cyc_pre_acquire = NULL; f(); }
    if (W->rtu_tgt_bus < 0) { if (bus) *bus = -1; if (slave) *slave = 0; return ESP_ERR_NOT_FOUND; }
    if (bus)   *bus = W->rtu_tgt_bus;
    if (slave) *slave = W->rtu_tgt_slave;
    s_tgt_locked = true;
    return ESP_OK;
}

static cyc_rtu_acc_t *rtu_note(uint16_t addr, uint16_t val, uint16_t count, bool write)
{
    cyc_rtu_acc_boot++;
    if (W->rtu_cut_at && cyc_rtu_acc_boot == W->rtu_cut_at) cyc_power_cut();
    static cyc_rtu_acc_t spill;
    cyc_rtu_acc_t *a = W->rtu_log_n < CYC_RTU_LOG ? &W->rtu_log[W->rtu_log_n] : &spill;
    W->rtu_log_n++;
    *a = (cyc_rtu_acc_t){ .bus = (int8_t)W->rtu_tgt_bus, .slave = W->rtu_tgt_slave, .write = write,
                          .locked = s_tgt_locked, .addr = addr, .val = val, .count = count,
                          .boot = W->boot_no };
    return a;
}

static cyc_rtu_dev_t *rtu_answering(void)
{
    cyc_rtu_dev_t *d = W->rtu_tgt_bus < 0 ? NULL : cyc_rtu_at(W->rtu_tgt_bus, W->rtu_tgt_slave);
    return d && d->online ? d : NULL;
}

/* The hand-over of an answer (modbus_rtu.c, serve_deye_req): the request
 * has been on the wire, `ms` is the time its answer (or timeout) takes. While
 * it is on the way another task may act (cyc_rtu_mid). An answer whose bus
 * configuration has changed since the request was queued belongs to the old
 * device and is not handed over. */
static int rtu_hand_over(cyc_rtu_acc_t *a, uint32_t gen, int rc, int ms)
{
    if (cyc_rtu_mid) {
        cyc_rtu_mid_fn f = cyc_rtu_mid;
        cyc_rtu_mid = NULL;                      /* not re-entered by what it does */
        if (f(a)) cyc_time_pass_ms(W->rtu_mid_ms);   /* this is the slow answer */
        else if (!cyc_rtu_mid) cyc_rtu_mid = f;      /* not this access: stays armed */
    }
    cyc_time_pass_ms(ms);
    if (W->rtu_cfg_gen != gen || W->rtu_tgt_bus != a->bus || (a->bus >= 0 && W->rtu_tgt_slave != a->slave))
        rc = MB_DEYE_REQ_ERR_TARGET;
    return a->rc = (int16_t)rc;
}

int modbus_rtu_deye_write(uint16_t addr, uint16_t val)
{
    cyc_rtu_acc_t *a = rtu_note(addr, val, 1, true);
    uint32_t gen = W->rtu_cfg_gen;
    cyc_rtu_dev_t *d = rtu_answering();
    if (!d || W->rtu_lose_writes > 0) {
        if (d) W->rtu_lose_writes--;
        return rtu_hand_over(a, gen, -1, W->rtu_timeout_ms);
    }
    if (addr < CYC_RTU_REGS) d->reg[addr] = val;
    cyc_rtu_wr_boot++;
    if (W->rtu_cut_after_write && cyc_rtu_wr_boot == W->rtu_cut_after_write) cyc_power_cut();
    if (W->rtu_lose_acks > 0) {                  /* it landed; only the answer is gone */
        W->rtu_lose_acks--;
        return rtu_hand_over(a, gen, -1, W->rtu_timeout_ms);
    }
    return rtu_hand_over(a, gen, 0, W->rtu_answer_ms);
}

int modbus_rtu_deye_read(uint16_t addr, uint16_t count, uint16_t *out)
{
    cyc_rtu_acc_t *a = rtu_note(addr, 0, count, false);
    uint32_t gen = W->rtu_cfg_gen;
    cyc_rtu_dev_t *d = rtu_answering();
    if (!d || W->rtu_lose_reads > 0) {
        if (d) W->rtu_lose_reads--;
        return rtu_hand_over(a, gen, -1, W->rtu_timeout_ms);
    }
    uint16_t got[CYC_RTU_REGS];
    for (uint16_t i = 0; i < count && i < CYC_RTU_REGS; i++)
        got[i] = (addr + i) < CYC_RTU_REGS ? d->reg[addr + i] : 0;
    int rc = rtu_hand_over(a, gen, 0, W->rtu_answer_ms);
    if (rc == 0) memcpy(out, got, sizeof(uint16_t) * count);   /* read when it was asked, handed over now */
    return rc;
}

/* The battery SoC is forgotten when the bus configuration changes, until the
 * poll has read the new device (modbus_rtu_set_cfg: s_soc_us = 0). */
static bool rtu_soc_known(void) { return W->unix_ms >= W->rtu_soc_back_ms; }

void modbus_rtu_get_deye_live(mb_deye_live_t *out)
{
    memset(out, 0, sizeof(*out));
    cyc_rtu_dev_t *d = rtu_answering();
    if (!d || !rtu_soc_known()) return;
    out->valid = out->online = true;
    out->bat_soc = d->soc; out->bat_p = d->bat_w;
    out->bat_soc_ok = isfinite(d->soc) && d->soc >= 0.0f && d->soc <= 100.0f;   /* as the RTU reader (F04) */
}

bool modbus_rtu_deye_soc(float *soc, uint32_t *age_ms)
{
    cyc_rtu_dev_t *d = rtu_answering();
    if (!d || !rtu_soc_known()) return false;
    if (soc) *soc = d->soc;
    if (age_ms) *age_ms = 0;
    return true;
}

void modbus_rtu_get_eff_curve(mb_eff_curve_t *out)   { memset(out, 0, sizeof(*out)); }
void modbus_rtu_get_hold_state(mb_hold_state_t *out) { memset(out, 0, sizeof(*out)); }
void modbus_rtu_get_served(mb_served_t *out)         { memset(out, 0, sizeof(*out)); }
mb_grid_feed_t modbus_rtu_grid_feed_state(uint32_t *age) { if (age) *age = 0; return MB_GRID_FEED_FRESH; }
void modbus_rtu_set_hold(uint32_t s) { cyc_hold_s = s; }

/* --------------------------- Modbus TCP (poll) ------------------------- */

int modbus_tcp_get_devices(mb_dev_cfg_t *out, int max)
{
    int n = W->tcp_list_n < max ? W->tcp_list_n : max;
    memcpy(out, W->tcp_list, sizeof(mb_dev_cfg_t) * (size_t)n);
    return n;
}

void modbus_tcp_get_status(modbus_tcp_status_t *out)
{
    memset(out, 0, sizeof(*out));
    out->dev_count = (uint8_t)W->tcp_list_n;
    out->connected = W->tcp_connected ? out->dev_count : 0;
    out->pv_w = W->pv_w; out->house_w = W->house_w; out->grid_w = W->grid_w;
    out->deye_w = out->deye_soc = NAN;
    out->byd_w = 0;
    /* The BYD's SoC as the regular poll reads it from the datalogger. */
    uint16_t raw = *cyc_fr_reg(0, CYC_FR_P(CYC_F_CHASTATE));
    out->byd_soc = (W->tcp_connected && W->fr[0].reachable && raw != 0xFFFF) ? raw / 100.0f : NAN;
}

bool modbus_tcp_grid_w_fresh(float *w, uint32_t max_age_ms)
{
    (void)max_age_ms;
    if (!W->tcp_connected) return false;
    if (w) *w = W->grid_w;
    return true;
}
bool modbus_tcp_sls_blind(void) { return false; }
bool modbus_tcp_sls_import_at_floor(void) { return false; }
void modbus_tcp_sls_import_reserve(int w) { (void)w; }
/* No phase split in this world: the SLS guards fall back on the total. */
bool modbus_tcp_grid_phases_fresh(float p[3], uint32_t max_age_ms) { (void)p; (void)max_age_ms; return false; }
int  modbus_tcp_get_device_live(mb_dev_live_t *out, int max) { (void)out; (void)max; return 0; }
bool modbus_tcp_get_energy(int idx, mb_energy_t *out) { (void)idx; (void)out; return false; }
const char *modbus_tcp_mfr_name(uint8_t mfr) { (void)mfr; return ""; }

/* -------------------------------- feeds -------------------------------- */

void     price_feed_get(price_set_t *out)    { *out = W->prices; }
void     price_feed_get_mix(grid_mix_t *out) { memset(out, 0, sizeof(*out)); }
uint32_t price_feed_rev(void)                { return W->price_rev; }
void     price_feed_request(void)            {}
void     price_feed_tick(int64_t now)        { (void)now; }
void pv_forecast_get(pv_fc_t *out)
{
    memset(out, 0, sizeof(*out));
    for (int i = 0; i < EM_MAX_SLOTS; i++) out->total_kw.v[i] = NAN;
}
void pv_forecast_request(void)        {}
void pv_forecast_tick(int64_t now)    { (void)now; }
void load_weather_tick(int64_t now, const em_cfg_t *c) { (void)now; (void)c; }
float   load_weather_factor(int32_t day) { (void)day; return 1.0f; }
int32_t load_weather_day_key(int64_t t)  { return (int32_t)(t / 86400); }
void load_profile_forecast(int64_t t0, uint16_t n, em_series_t *out)
{
    out->t0 = t0; out->n = n;
    for (int i = 0; i < EM_MAX_SLOTS; i++) out->v[i] = i < n ? 0.5f : NAN;
}
void load_profile_init(void)          {}
void load_profile_tick(int64_t now)   { (void)now; }
void load_profile_save_now(void)      {}

/* --------------------- modules that take no part ----------------------- */

esp_err_t em_hist_init(void) { return ESP_OK; }
void em_hist_set_order(uint8_t src, uint8_t conf) { cyc_hist_src = src; cyc_hist_conf = conf; }
void em_hist_set_byd_order(uint8_t src, uint8_t conf, uint8_t kind)
{ cyc_hist_bsrc = src; cyc_hist_bconf = conf; cyc_hist_bkind = kind; }
void em_hist_tick(int64_t now, const eh_sample_t *s)
{
    (void)s;
    int64_t k = (now - W->hist_t0) / 900;
    if (now < W->hist_t0 || k >= CYC_HIST_SLOTS || cyc_hist_src > 15 || cyc_hist_conf > 3) return;
    uint16_t *n = &W->hist_n[k][cyc_hist_src][cyc_hist_conf];
    if (*n < UINT16_MAX) (*n)++;
}
void bat_cost_init(void) {}
void bat_cost_tick(int64_t now, const em_cfg_t *c, float p) { (void)now; (void)c; (void)p; }
void bat_cost_get(bat_cost_status_t *out) { memset(out, 0, sizeof(*out)); }
void bat_cost_save_now(void) {}
void bat_lock_init(void) {}
void bat_lock_tick(int64_t now, bool a) { (void)now; (void)a; }
void bat_lock_get(bat_t which, bat_lock_t *out) { (void)which; memset(out, 0, sizeof(*out)); }
esp_err_t bat_lock_set(bat_t which, bool on, uint32_t minutes, int64_t now)
{ (void)which; (void)on; (void)minutes; (void)now; return ESP_OK; }
void em_savings_tick(int64_t now, const em_cfg_t *c) { (void)now; (void)c; }
int  em_savings_get(em_sav_day_t *out, int max) { (void)out; (void)max; return 0; }
bool eff_sweep_running(void) { return false; }
bool byd_energy_get(double *chg_kwh, double *dis_kwh) { *chg_kwh = 0; *dis_kwh = 0; return false; }
size_t heap_caps_get_free_size(unsigned caps) { (void)caps; return 100000; }
