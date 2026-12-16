#pragma once

/* Multi-device Modbus-TCP manager.
 *
 * Each device is configured by MANUFACTURER (protocol/register profile) + ROLE
 * (which UI value it feeds) + IP/port/slave-id. The values are aggregated into
 * the energy-flow UI. A Fronius hybrid INVERTER additionally reads its battery
 * (SunSpec storage model 124 = SoC, MPPT model 160 = power) -> BYD node.
 *
 * The device list is edited in the "Mod TCP" settings tab and stored in NVS.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MB_MAX_DEVICES 8

/* Manufacturer -> protocol / register map. */
typedef enum {
    MB_MFR_FRONIUS = 0,   /* SunSpec (FC03)            */
    MB_MFR_DEYE,          /* Deye SG04LP3 native (FC03) */
    MB_MFR_ELTAKO,        /* Eltako DSZ15/DSZ16 (FC04 int32 watts) */
    MB_MFR_COUNT
} mb_mfr_t;

/* Device role -> which energy-flow value it provides. */
typedef enum {
    MB_ROLE_GRID = 0,     /* Zähler am Netzübergabepunkt -> Netz        */
    MB_ROLE_PRODMETER,    /* Zähler vor dem Wechselrichter -> PV         */
    MB_ROLE_INVERTER,     /* Wechselrichter (Fronius:+BYD, Deye:+Akku)   */
    MB_ROLE_BATTERY,      /* dedizierte Batterie -> Akku                 */
    MB_ROLE_DEYE_METER,   /* Zähler vor dem Deye-WR -> Deye-AC-Leistung  */
    MB_ROLE_COUNT
} mb_role_t;

/* Plain-old-data, persisted to NVS as a blob.
 * NOTE: fields are APPENDED so each new field migrates in-place from the
 * previous NVS layout -- see load_cfg() in modbus_tcp.c. */
typedef struct {
    char     ip[32];
    uint16_t port;        /* default 502         */
    uint8_t  slave;       /* Modbus slave/unit id */
    uint8_t  mfr;         /* mb_mfr_t            */
    uint8_t  role;        /* mb_role_t           */
    uint8_t  enabled;     /* 0/1                 */
    uint16_t poll_ms;     /* per-device poll interval (0 -> default 2000) */
    uint16_t timeout_ms;  /* connect/liveness timeout (0 -> default 500); reads
                             get a >=2s floor for slow dataloggers */
    char     name[24];    /* user label shown in the UI (APPENDED -> devs5) */
    uint8_t  invert;      /* 0/1: meter wired the other way round -- negate its
                             power (total + phases) on read (APPENDED -> devs6) */
    uint8_t  ctrl;        /* 0/1, grid meters only: THIS one steers the Deye.
                             Was the reserved pad byte of devs6, stored as 0
                             everywhere -> no layout change, no migration. See
                             modbus_tcp_grid_slot(). */
} mb_dev_cfg_t;

/* Roles whose reading reaches the inverter rather than just the screen: the
 * grid meter feeds the Eastron emulation and the SLS guard, the Deye meter
 * feeds the same balance. They are polled first, on a higher-priority worker
 * and with a tighter interval ceiling -- three places that used to spell the
 * same pair of roles out by hand. */
static inline bool is_ctrl_role(uint8_t role)
{
    return role == MB_ROLE_GRID || role == MB_ROLE_DEYE_METER;
}

/* Max age at which the grid reading still counts as a real value for anything
 * that steers or protects (the Eastron emulation, the SLS export guard).
 * Generous enough for a congested multi-device poll cycle, far below the time
 * in which the household load can change dangerously. */
#define MB_GRID_MAX_AGE_MS  12000

/* The meter emulation has a tighter bound than that. The Deye corrects once a
 * second against what we tell it: a reading served unchanged for 12 s is, to
 * its control loop, an error that will not go away, and it integrates on it.
 * 2026-12-16: two answers of the Eltako gateway went missing in a row, the
 * Deye was shown the same 3 kW export for ~10 s, wound the charge up to
 * 7.5 kW (138 A at the battery) and then stopped charging altogether for
 * minutes. Past this age the emulation bridges with 0 W ("hold") instead --
 * it can do nothing useful with an older number. Sized for a gateway that
 * answers in 0.5..2 s at a 1-s poll: one missed answer still fits. */
#define MB_CTRL_MAX_AGE_MS  4000

#define MB_DEFAULT_POLL_MS    2000
#define MB_MIN_POLL_MS        200
#define MB_MAX_POLL_MS        60000
/* A device whose reading STEERS the inverter may not be polled slower than the
 * age at which that reading stops counting for the emulation
 * (MB_CTRL_MAX_AGE_MS, above). At 60 s the grid meter would be stale nearly
 * all the time and the meter emulation would spend its life in the bridge and
 * then silent -- an interval the settings page happily accepted. One second:
 * the Deye corrects once a second, and both meters deliver a new value about
 * that often (Eltako via ZGW 0.5-1 s, Fronius Smart Meter via the Symo ~1 s
 * per answer), so a slower poll only adds age. */
#define MB_CRIT_MAX_POLL_MS   1000   /* <= MB_CTRL_MAX_AGE_MS / 2; the Deye corrects once a second */
#define MB_DEFAULT_TIMEOUT_MS 500
#define MB_MIN_TIMEOUT_MS     100
#define MB_MAX_TIMEOUT_MS     10000

typedef struct {
    uint8_t  dev_count;
    uint8_t  connected;
    uint32_t poll_count;
    uint32_t err_count;
    float    pv_w, house_w, grid_w;
    float    deye_w, deye_soc;
    float    byd_w,  byd_soc;
} modbus_tcp_status_t;

esp_err_t modbus_tcp_start(void);

/* Run Modbus transactions on the poll's own connection to ip:port instead of
 * opening a second one (fronius_storage.c). Returns the socket, held for the
 * caller until modbus_tcp_give_back() -- the poll of that address waits
 * meanwhile, so keep the batch short. Connects if the poll has no socket
 * right now. -1: no enabled device at that address, no connection, or the
 * lock was not free within wait_ms. One borrower at a time. broken = a
 * transaction failed: the socket is closed, the poll reconnects. */
int       modbus_tcp_borrow(const char *ip, uint16_t port, uint32_t wait_ms);
void      modbus_tcp_give_back(int sk, bool broken);
void      modbus_tcp_reconfigure(void);
void      modbus_tcp_get_status(modbus_tcp_status_t *out);

/* Latest grid power (W, +import / -export), but ONLY if it was refreshed from a
 * real meter read within max_age_ms. Returns false when no grid source exists,
 * the value is stale (poll task slow/stalled), or nothing has been read since
 * (re)config. Anything that STEERS the inverter (the RTU Eastron emulation)
 * MUST gate on this and stay passive on false -- never regulate against a
 * frozen value (that caused a 15 kW export runaway). */
bool      modbus_tcp_grid_w_fresh(float *out_w, uint32_t max_age_ms);

/* ---------------- which grid meter steers -------------------------------
 * Several devices may carry role GRID (an Eltako DSZ16 and the Fronius Smart
 * Meter behind the Symo Hybrid, say). Exactly ONE of them is the ACTIVE grid
 * meter: its reading is the grid value everywhere -- the SDM630 emulation the
 * Deye regulates on, the SLS guard, the energy flow, the energy manager. The
 * others are polled and shown (/deye, meter table) but feed nothing, so two
 * meters can never take turns in the control loop.
 *
 * Active = the enabled grid meter flagged `ctrl`; without such a flag the first
 * enabled grid meter in the list (the behaviour before the choice existed). */
int       modbus_tcp_grid_slot(void);        /* device slot, -1 = no grid meter */

/* The rule itself, on a device list (the settings page marks the active meter
 * from its own copy before the poll has reconfigured). */
static inline int mb_active_grid(const mb_dev_cfg_t *d, int n)
{
    int first = -1;
    for (int i = 0; i < n; i++) {
        if (!d[i].enabled || d[i].role != MB_ROLE_GRID) continue;
        if (d[i].ctrl) return i;
        if (first < 0) first = i;
    }
    return first;
}

/* Make slot `idx` the active grid meter: sets its `ctrl` flag, clears it on
 * every other device, saves the list and reconfigures. The emulation bridges
 * the switch-over like any reconfiguration (0 W until the first fresh read of
 * the new meter, normally within one poll interval). ESP_ERR_INVALID_ARG for
 * a slot that is not an enabled grid meter. */
esp_err_t modbus_tcp_set_grid_meter(int idx);

/* ---------------- damping for a meter that reports late ------------------
 * The Deye steps its power once a second by what the meter shows as the
 * error. That is tuned for a meter that shows the effect of the last step
 * within about a second (the Eltako does). The Fronius Smart Meter, read
 * through the Symo, shows it ~2.5 s later still (cross-correlated against
 * the Eltako, 2026-12-16) -- over 4 s in all -- and with the full error the
 * Deye overshoots and swings: 13 kW between phases within 17 s.
 * So for such a meter the emulation serves only a FRACTION of the deviation
 * from the setpoint. Zero stays zero, the Deye ends up at the same point; it
 * just takes several smaller steps to get there. An integrating loop with a
 * dead time of d steps is stable below a gain of 2*sin(pi / (2*(2d+1))):
 * 0.35 at d = 4, 0.24 at d = 6.
 * Returns 1.0 for a prompt meter (Eltako). */
#define MB_SLOW_GAIN_DEFAULT_PCT  20
float     modbus_tcp_grid_ctrl_gain(void);
/* Tuning only, RAM: 5..100 %, applies to a Fronius grid meter. */
void      modbus_tcp_set_slow_gain_pct(int pct);
int       modbus_tcp_get_slow_gain_pct(void);

/* Deye values supplied by the RTU master (modbus_rtu.c) instead of TCP. They
 * feed the Deye node + house balance; SoC also comes from here. */
void      modbus_tcp_set_rtu_deye(float w, float soc, bool valid);

/* ---------------- per-phase meter snapshot ------------------------------
 * Eltako DSZ15/DSZ16 expose L1..L3 voltage/current/power in the SDM630-style
 * input-register block at address 0..17 (FC04); a Fronius Smart Meter carries
 * them in its SunSpec meter model (201-204 / 211-214: WphA..C, AphA..C,
 * PhVphA..C). Reading them alongside the total gives the /meter page real
 * per-phase values and lets the SDM630 emulation forward the REAL phase split
 * to the Deye instead of total/3. A Fronius INVERTER fills it with U x I
 * (apparent power, its models have no active power per phase). */
typedef struct {
    bool     valid;        /* per-phase block read OK at least once        */
    uint32_t age_ms;       /* ms since that read (0 when !valid)           */
    float    v[3];         /* L1..L3 voltage           (V)                 */
    float    i[3];         /* L1..L3 current           (A)                 */
    float    p[3];         /* L1..L3 active power      (W, + = import)     */
    float    p_total;      /* total active power, reg 52 (W)               */
} mb_phases_t;

/* Per-device phase snapshot by device slot (same index as the device list).
 * Returns false for an unknown slot or a meter that carries no phase data. */
bool      modbus_tcp_get_phases(int idx, mb_phases_t *out);

/* Fresh per-phase GRID power for the control path (the SDM630 emulation).
 * Same freshness contract as modbus_tcp_grid_w_fresh(): false means the caller
 * MUST NOT use the values -- fall back to splitting the total evenly. */
bool      modbus_tcp_grid_phases_fresh(float p[3], uint32_t max_age_ms);

/* ---------------- energy counters (Eltako only) ----------------
 * Total imported / exported active energy of an Eltako DSZ15/DSZ16 (input
 * registers 30073/30075 = address 72/74, int32 in 0.01 kWh). Read every
 * MB_ENERGY_POLL_MS rather than on every poll: the counters move by a few Wh
 * between two reads, and every extra read sits on the grid meter's socket.
 * Import/export are swapped for a meter flagged `invert`, so both mean the
 * same direction as the (flipped) power: import = + = towards the house. */
#define MB_ENERGY_POLL_MS 10000

typedef struct {
    bool     valid;        /* counters read OK at least once since (re)config */
    uint32_t age_ms;       /* ms since that read (0 when !valid)              */
    double   import_kwh;   /* total imported active energy (kWh)              */
    double   export_kwh;   /* total exported active energy (kWh)              */
} mb_energy_t;

/* Energy counters by device slot. False for an unknown slot or a device that
 * carries no counters (anything but Eltako) or has not delivered them yet. */
bool      modbus_tcp_get_energy(int idx, mb_energy_t *out);

/* Per-device live values (for drill-down popups, e.g. individual inverters). */
typedef struct {
    char    ip[32];
    char    name[24];    /* user label (empty -> fall back to mfr/ip) */
    uint8_t slave;       /* Modbus slave/unit id */
    uint8_t mfr;         /* mb_mfr_t  */
    uint8_t role;        /* mb_role_t */
    bool    invert;      /* power sign flipped on read (mb_dev_cfg_t.invert) */
    bool    enabled;     /* polled at all (mb_dev_cfg_t.enabled) */
    bool    connected;
    float   pv_w;        /* PV contribution                 */
    float   w;           /* battery or grid power           */
    float   soc;         /* battery SoC %                   */
} mb_dev_live_t;

/* Decode a device-list blob of ANY stored layout (devs4 42 B, devs5 66 B,
 * current) into `out`; the record size is recognised from the length (no
 * length up to MB_MAX_DEVICES records is ambiguous). Fields the old layout did
 * not have come out zeroed. Returns the record count, -1 if the length fits no
 * layout. Used by the NVS load and by the settings import, so an old backup
 * file restores into the current layout instead of being misread. */
int         modbus_tcp_cfg_decode(const void *blob, size_t len, mb_dev_cfg_t *out, int max);

/* Device-list access for the settings UI. */
int         modbus_tcp_get_devices(mb_dev_cfg_t *out, int max);   /* -> count */
esp_err_t   modbus_tcp_set_devices(const mb_dev_cfg_t *list, int count);
const char *modbus_tcp_mfr_name(uint8_t mfr);
const char *modbus_tcp_role_name(uint8_t role);

/* Snapshot of live per-device values. Returns the count copied. */
int         modbus_tcp_get_device_live(mb_dev_live_t *out, int max);

#ifdef __cplusplus
}
#endif
