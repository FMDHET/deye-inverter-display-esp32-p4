#pragma once
/* Knobs the tests turn. Everything here is fake state, not production state. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* --- the grid reading the control path sees (modbus_tcp_grid_w_fresh) --- */
extern bool  fake_grid_fresh;         /* false = "stale", the safety case */
extern float fake_grid_w;
extern bool  fake_grid_phases_fresh;
extern float fake_grid_phases[3];
extern bool  fake_grid_phases_old;   /* phases are from the round BEFORE the total */
/* The age of the control value (modbus_tcp_grid_age_ms) and the active grid
 * meter (modbus_tcp_grid_slot). Separate from fake_grid_fresh on purpose: a
 * test of the "stale" alarm says how old, not just whether. */
extern bool     fake_grid_has_reading;   /* false = none since (re)configuration */
extern uint32_t fake_grid_age_ms;        /* its age, or the time without one     */
extern int      fake_grid_slot_no;       /* -1 = no grid meter configured        */

/* --- what modbus_rtu handed back to modbus_tcp --- */
extern float fake_rtu_deye_w, fake_rtu_deye_soc;
extern bool  fake_rtu_deye_valid;
extern bool  fake_rtu_deye_failed;   /* reported as FAILED, not as "no source" */

/* --- UART --- */
extern uint8_t fake_uart_tx[512];
extern size_t  fake_uart_tx_len;
extern int     fake_uart_writes;
extern bool    fake_uart_write_fail;   /* the driver takes nothing (returns -1) */
void fake_uart_reset(void);
void fake_uart_rx_push(const void *data, size_t n);
/* Hooks for races (NULL = none; a hook may clear itself): on_read runs while
 * a UART read waits for its answer (cleared by fake_uart_reset), on_rtu_write
 * while the RTU configuration is being stored. */
extern void (*fake_uart_on_read)(void);
extern void (*fake_nvs_on_rtu_write)(void);

/* --- NVS: set fake_nvs_fail to make every write fail --- */
extern bool fake_nvs_fail;
void fake_nvs_reset(void);
void fake_nvs_reset_eff(void);   /* forget the efficiency blobs */
void fake_nvs_reset_em(void);    /* forget the energy manager blobs */

/* --- HTTP: the request header a test hands in, and what came back --- */
extern char fake_req_auth_hdr[256];
extern char fake_resp_status[64];
extern char fake_resp_www_auth[128];
extern char fake_resp_body[512];
extern int  fake_resp_sends;
void fake_http_reset(void);

/* --- the stored web password (nvs_store_get/set_web_pw) --- */
void fake_web_pw_set(const char *pw);
/* --- nvs_store_degraded(): true = NVS in its recovery state --- */
extern bool fake_nvs_degraded;

/* https_get.c: since when every request is postponed (0 = not). */
extern int64_t fake_https_postponed_ms;
int64_t https_postponed_since_ms(void);
