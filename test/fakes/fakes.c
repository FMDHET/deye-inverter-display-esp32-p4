/* The parts of the fakes that need storage or a body.
 *
 * Rule for everything in here: a fake may be simple, but it must not be
 * *dishonest*. Where the real function can fail, the fake must be able to fail
 * too, and a test must be able to make it fail -- otherwise the tests only ever
 * see the happy path, which is the one that was never broken.
 */

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "esp_err.h"
#include "esp_timer.h"
#include "driver/uart.h"
#include "fakes.h"
#include "keep_ram.h"
#include "modbus_tcp.h"

/* The LP RAM keep object (keep_ram.c on the device). */
keep_ram_t g_keep_ram;

/* https_get.c's "postponed since" (uptime ms, 0 = not postponed). */
int64_t fake_https_postponed_ms;
int64_t https_postponed_since_ms(void) { return fake_https_postponed_ms; }

/* -------------------------------- time --------------------------------- */

int64_t fake_now_us = 0;

/* -------------------------------- UART --------------------------------- */

uint8_t fake_uart_tx[512];
size_t  fake_uart_tx_len;
int     fake_uart_writes;
bool    fake_uart_write_fail;

esp_err_t uart_driver_install(uart_port_t p, int rx_buf, int tx_buf, int q,
                              void *queue, int flags)
{
    (void)p; (void)rx_buf; (void)tx_buf; (void)q; (void)queue; (void)flags;
    return ESP_OK;
}
esp_err_t uart_driver_delete(uart_port_t p) { (void)p; return ESP_OK; }
int       uart_is_driver_installed(uart_port_t p) { (void)p; return 0; }
esp_err_t uart_param_config(uart_port_t p, const uart_config_t *cfg)
{
    (void)p; (void)cfg; return ESP_OK;
}
esp_err_t uart_set_pin(uart_port_t p, int tx, int rx, int rts, int cts)
{
    (void)p; (void)tx; (void)rx; (void)rts; (void)cts; return ESP_OK;
}
esp_err_t uart_set_mode(uart_port_t p, uart_mode_t mode) { (void)p; (void)mode; return ESP_OK; }
esp_err_t uart_flush_input(uart_port_t p) { (void)p; return ESP_OK; }
esp_err_t uart_wait_tx_done(uart_port_t p, TickType_t t) { (void)p; (void)t; return ESP_OK; }

/* A queue a test can fill. Reads hand out at most what was pushed -- a short
 * read is exactly what a half-arrived frame looks like on a real bus, and the
 * code under test has to cope with it. */
static uint8_t s_rx[512];
static size_t  s_rx_len, s_rx_pos;

void fake_uart_rx_push(const void *data, size_t n)
{
    if (s_rx_len + n > sizeof(s_rx)) return;
    memcpy(s_rx + s_rx_len, data, n);
    s_rx_len += n;
}

/* Called while a read waits for its answer, before any byte is handed out:
 * whatever a test does here happens "while the request is on the bus". */
void (*fake_uart_on_read)(void);

int uart_read_bytes(uart_port_t p, void *buf, uint32_t len, TickType_t ticks)
{
    (void)p; (void)ticks;
    if (fake_uart_on_read) fake_uart_on_read();
    size_t have = s_rx_len - s_rx_pos;
    size_t n = have < len ? have : len;
    if (n) { memcpy(buf, s_rx + s_rx_pos, n); s_rx_pos += n; }
    return (int)n;
}

int uart_write_bytes(uart_port_t p, const void *src, size_t len)
{
    (void)p;
    /* The real driver can refuse (not installed, bad argument): then nothing
     * went out, and the code under test must not book it as sent. */
    if (fake_uart_write_fail) return -1;
    fake_uart_writes++;
    if (len <= sizeof(fake_uart_tx)) {
        memcpy(fake_uart_tx, src, len);
        fake_uart_tx_len = len;
    }
    return (int)len;
}

void fake_uart_reset(void)
{
    memset(fake_uart_tx, 0, sizeof(fake_uart_tx));
    fake_uart_tx_len = 0;
    fake_uart_writes = 0;
    fake_uart_write_fail = false;
    fake_uart_on_read = NULL;
    s_rx_len = s_rx_pos = 0;
}

/* ------------------------- modbus_tcp (the grid) ------------------------
 * The value the control path reads. A test drives it directly: this is the
 * "is the reading fresh?" gate whose failure caused the 15 kW runaway, so the
 * tests must be able to say "stale" at will. */

bool  fake_grid_fresh;
float fake_grid_w;
bool  fake_grid_phases_fresh;
float fake_grid_phases[3];

bool modbus_tcp_grid_w_fresh(float *out_w, uint32_t max_age_ms)
{
    (void)max_age_ms;
    if (!fake_grid_fresh) return false;
    if (out_w) *out_w = fake_grid_w;
    return true;
}

float modbus_tcp_grid_ctrl_gain(void) { return 1.0f; }

bool modbus_tcp_grid_phases_fresh(float p[3], uint32_t max_age_ms)
{
    (void)max_age_ms;
    if (!fake_grid_phases_fresh) return false;
    if (p) { p[0] = fake_grid_phases[0]; p[1] = fake_grid_phases[1]; p[2] = fake_grid_phases[2]; }
    return true;
}

/* The phase rule itself is the real one (mb_phase_split, modbus_tcp.h); the
 * fake only supplies what the poll would have stored: phases of the same
 * round as the total (fake_grid_phases_fresh), or phases of the round BEFORE
 * it (fake_grid_phases_old) next to the newer total fake_grid_w. */
bool fake_grid_phases_old;

mb_split_t modbus_tcp_grid_split(float p[3], uint32_t max_age_ms)
{
    (void)max_age_ms;
    bool have = fake_grid_phases_fresh || fake_grid_phases_old;
    float out[3] = { 0.0f, 0.0f, 0.0f };
    /* total received at t = 1000; the old phases one second earlier */
    mb_split_t r = mb_phase_split(fake_grid_w, 1000, have, fake_grid_phases,
                                  fake_grid_phases_fresh ? 1000 : 0, 1000, 4000, out);
    if (p) { p[0] = out[0]; p[1] = out[1]; p[2] = out[2]; }
    return r;
}

bool     fake_grid_has_reading;
uint32_t fake_grid_age_ms;
int      fake_grid_slot_no;

bool modbus_tcp_grid_age_ms(uint32_t *age_ms)
{
    if (age_ms) *age_ms = fake_grid_age_ms;
    return fake_grid_has_reading;
}

int modbus_tcp_grid_slot(void) { return fake_grid_slot_no; }

float fake_rtu_deye_w, fake_rtu_deye_soc;
bool  fake_rtu_deye_valid;
bool  fake_rtu_deye_failed;
void modbus_tcp_set_rtu_deye(float w, float soc, bool valid)
{
    fake_rtu_deye_w = w; fake_rtu_deye_soc = soc; fake_rtu_deye_valid = valid;
    fake_rtu_deye_failed = false;
}
/* "The poll failed" is not "there is no such source": the real module keeps
 * the two apart (mb_rtu_deye_state_t), so the fake must too. */
void modbus_tcp_rtu_deye_failed(void)
{
    fake_rtu_deye_valid  = false;
    fake_rtu_deye_failed = true;
}

/* --------------------------- nvs_store (flash) -------------------------
 * A dictionary in RAM. `fake_nvs_fail` makes every write fail, so the tests can
 * check what the code does when flash says no -- the real device does say no
 * when a page is full. */

bool fake_nvs_fail;
static int  s_grid_sp;
static uint8_t s_rtu[64];   static size_t s_rtu_len;
static uint8_t s_manip[64]; static size_t s_manip_len;

void fake_nvs_reset(void)
{
    fake_nvs_fail = false;
    s_grid_sp = 0;
    s_rtu_len = 0;
    s_manip_len = 0;
}

int       nvs_store_get_grid_sp(void)        { return s_grid_sp; }
esp_err_t nvs_store_set_grid_sp(int w)
{
    if (fake_nvs_fail) return ESP_FAIL;
    s_grid_sp = w; return ESP_OK;
}

esp_err_t nvs_store_get_mb_rtu(void *buf, size_t len)
{
    if (s_rtu_len == 0) return ESP_ERR_NOT_FOUND;
    memcpy(buf, s_rtu, len < s_rtu_len ? len : s_rtu_len);
    return ESP_OK;
}
/* Called while the RTU configuration is being written to flash: the moment
 * between modbus_rtu_set_cfg()'s target check and its takeover. */
void (*fake_nvs_on_rtu_write)(void);

esp_err_t nvs_store_set_mb_rtu(const void *buf, size_t len)
{
    if (fake_nvs_on_rtu_write) fake_nvs_on_rtu_write();
    if (fake_nvs_fail) return ESP_FAIL;
    if (len > sizeof(s_rtu)) return ESP_ERR_INVALID_SIZE;
    memcpy(s_rtu, buf, len); s_rtu_len = len; return ESP_OK;
}

/* Long-term efficiency sums and the efficiency curve: state blobs, kept
 * here so a test can check what would survive a restart. */
static uint8_t s_eff[64];    static size_t s_eff_len;
static uint8_t s_effc[2048]; static size_t s_effc_len;

esp_err_t nvs_store_get_deye_eff(void *buf, size_t len)
{
    if (s_eff_len == 0) return ESP_ERR_NOT_FOUND;
    memcpy(buf, s_eff, len < s_eff_len ? len : s_eff_len);
    return ESP_OK;
}
esp_err_t nvs_store_set_deye_eff(const void *buf, size_t len)
{
    if (fake_nvs_fail) return ESP_FAIL;
    if (len > sizeof(s_eff)) return ESP_ERR_INVALID_SIZE;
    memcpy(s_eff, buf, len); s_eff_len = len; return ESP_OK;
}
esp_err_t nvs_store_get_deye_effc(void *buf, size_t len)
{
    if (s_effc_len == 0) return ESP_ERR_NOT_FOUND;
    memcpy(buf, s_effc, len < s_effc_len ? len : s_effc_len);
    return ESP_OK;
}
esp_err_t nvs_store_set_deye_effc(const void *buf, size_t len)
{
    if (fake_nvs_fail) return ESP_FAIL;
    if (len > sizeof(s_effc)) return ESP_ERR_INVALID_SIZE;
    memcpy(s_effc, buf, len); s_effc_len = len; return ESP_OK;
}
void fake_nvs_reset_eff(void) { s_eff_len = 0; s_effc_len = 0; }

/* Energy manager state blobs (pv calibration, load profile, settings). */
static uint8_t s_pvcal[1024]; static size_t s_pvcal_len;
static uint8_t s_load[2048];  static size_t s_load_len;
static uint8_t s_emcfg[512];  static size_t s_emcfg_len;
#define FAKE_BLOB(name, arr, n)                                                  \
    esp_err_t nvs_store_get_##name(void *buf, size_t len)                         \
    {                                                                            \
        if (n == 0) return ESP_ERR_NOT_FOUND;                                    \
        memcpy(buf, arr, len < n ? len : n); return ESP_OK;                      \
    }                                                                            \
    esp_err_t nvs_store_set_##name(const void *buf, size_t len)                   \
    {                                                                            \
        if (fake_nvs_fail) return ESP_FAIL;                                      \
        if (len > sizeof(arr)) return ESP_ERR_INVALID_SIZE;                      \
        memcpy(arr, buf, len); n = len; return ESP_OK;                           \
    }
FAKE_BLOB(pv_cal, s_pvcal, s_pvcal_len)
FAKE_BLOB(load_prof, s_load, s_load_len)
FAKE_BLOB(em_cfg, s_emcfg, s_emcfg_len)
static uint8_t s_fsst[256];   static size_t s_fsst_len;   /* fs_rec_t: 150 bytes since build 440 */
FAKE_BLOB(fs_state, s_fsst, s_fsst_len)
static uint8_t s_dlock[64];   static size_t s_dlock_len;
FAKE_BLOB(dlock, s_dlock, s_dlock_len)
void fake_nvs_reset_em(void) { s_pvcal_len = s_load_len = s_emcfg_len = s_fsst_len = s_dlock_len = 0; }

esp_err_t nvs_store_get_mb_manip(void *buf, size_t len)
{
    if (s_manip_len == 0) return ESP_ERR_NOT_FOUND;
    memcpy(buf, s_manip, len < s_manip_len ? len : s_manip_len);
    return ESP_OK;
}
esp_err_t nvs_store_set_mb_manip(const void *buf, size_t len)
{
    if (fake_nvs_fail) return ESP_FAIL;
    if (len > sizeof(s_manip)) return ESP_ERR_INVALID_SIZE;
    memcpy(s_manip, buf, len); s_manip_len = len; return ESP_OK;
}

/* ------------------------- nvs_store: web password ---------------------
 * webauth.c caches this, so a test that changes it must go through
 * web_auth_set() -- fake_web_pw_set() is only for setting the STARTING point
 * before the first read, i.e. "this device already had a password". */
static char s_web_pw[64];

void fake_web_pw_set(const char *pw)
{
    snprintf(s_web_pw, sizeof(s_web_pw), "%s", pw ? pw : "");
}

esp_err_t nvs_store_get_web_pw(char *pw, size_t pw_sz)
{
    if (!pw || pw_sz == 0) return ESP_ERR_INVALID_ARG;
    snprintf(pw, pw_sz, "%s", s_web_pw);
    return ESP_OK;
}

esp_err_t nvs_store_set_web_pw(const char *pw)
{
    if (fake_nvs_fail) return ESP_FAIL;
    fake_web_pw_set(pw);
    return ESP_OK;
}

/* The store's recovery state (nvs_store_degraded): the partition could not be
 * opened at start, so "nothing stored" is not a fact. A suite sets the knob
 * and clears it again itself. */
bool fake_nvs_degraded;
bool nvs_store_degraded(void) { return fake_nvs_degraded; }
