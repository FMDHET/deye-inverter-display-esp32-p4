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
#include <string.h>
#include <math.h>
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

/* What makes a device THE device, wherever it stands in the list and whatever
 * it is called: address, port and unit (two inverters behind one datalogger
 * differ only in the unit). FNV-1a, never 0. Stored by the energy manager
 * (em_cfg_t.mkey) -- do not change what goes into it. */
static inline uint32_t mb_dev_id(const char *ip, uint16_t port, uint8_t slave)
{
    uint32_t h = 2166136261u;
    for (int i = 0; i < 32 && ip[i]; i++) h = (h ^ (uint8_t)ip[i]) * 16777619u;
    if (!port) port = 502;
    const uint8_t t[4] = { '|', (uint8_t)port, (uint8_t)(port >> 8), slave };
    for (int i = 0; i < 4; i++) h = (h ^ t[i]) * 16777619u;
    return h ? h : 1;
}
static inline void mb_dev_ids(const mb_dev_cfg_t *d, int n, uint32_t *out)
{
    for (int i = 0; i < n; i++) out[i] = mb_dev_id(d[i].ip, d[i].port, d[i].slave);
}

/* Roles whose reading reaches the inverter rather than just the screen: the
 * grid meter feeds the Eastron emulation and the SLS guard, the Deye meter
 * feeds the same balance. They are polled first, on a higher-priority worker
 * and with a tighter interval ceiling -- three places that used to spell the
 * same pair of roles out by hand. */
static inline bool is_ctrl_role(uint8_t role)
{
    return role == MB_ROLE_GRID || role == MB_ROLE_DEYE_METER;
}

/* Which device type a manufacturer's driver can actually deliver. The two
 * fields used to be checked one by one, so "Deye as grid meter" could be
 * saved: the Deye driver reads the inverter's own registers and never
 * publishes a grid value, and the emulation then had a "grid meter" that
 * stays silent for ever. An Eltako is a meter, never an inverter; a Fronius
 * is everything except the meter in front of the Deye (its driver would
 * count that one as PV). */
static inline bool mb_mfr_role_ok(uint8_t mfr, uint8_t role)
{
    switch (mfr) {
    case MB_MFR_FRONIUS: return role < MB_ROLE_COUNT && role != MB_ROLE_DEYE_METER;
    case MB_MFR_DEYE:    return role == MB_ROLE_INVERTER || role == MB_ROLE_BATTERY;
    case MB_MFR_ELTAKO:  return role == MB_ROLE_GRID || role == MB_ROLE_PRODMETER ||
                                role == MB_ROLE_DEYE_METER;
    default:             return false;
    }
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

/* The aggregated energy model. Every quantity is judged on its own, on every
 * aggregator round: a value whose source has stopped answering is NAN from
 * then on, never the last number it delivered. (A Fronius that had reported
 * 78 % BYD SoC and then dropped off the network kept "78 %" in here for as
 * long as any OTHER device still answered.) Consumers must treat NAN as "no
 * value": JSON null, "--" on the display, a gap in anything that learns.
 * `connected` counts devices of any kind and says nothing about a single
 * quantity -- use mb_val_ok().
 *
 * house_w is a balance (PV + batteries + grid). It is NAN as well while a
 * battery that has delivered its power in this configuration is not
 * answering: the sum would silently lack that term. That includes the Deye
 * read over RS485 whose poll FAILED (mb_rtu_deye_state_t) and a Fronius hybrid
 * of which only a part answered (mb_fronius_split).
 *
 * pv_w is the production of ALL configured PV sources or it is NAN. A source
 * that does not deliver is judged (mb_pv_src_judge): by night it counts as a
 * measured 0 W (a Symo that switched off at dusk); by day it is a hole, the
 * rest is only a PART of the production, and pv_w -- and with it house_w --
 * is NAN. That part is still shown in pv_part_w (NAN whenever pv_w is the
 * full sum or nothing is known at all): for a display that says "at least",
 * never for a balance or anything that learns. */
typedef struct {
    uint8_t  dev_count;
    uint8_t  connected;
    uint32_t poll_count;
    uint32_t err_count;
    float    pv_w, house_w, grid_w;
    float    deye_w, deye_soc;
    float    byd_w,  byd_soc;
    float    pv_part_w;     /* appended: the partial PV sum, see above */
} modbus_tcp_status_t;

/* A quantity of modbus_tcp_status_t that carries a value right now. */
static inline bool mb_val_ok(float v) { return v == v && v - v == 0.0f; }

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

/* The control value itself, with the two things that decide whether it may be
 * used: WHEN it was received and WHICH configuration it was read under.
 * Pure, so the rules are host-tested (test_mb_grid.c).
 *
 *  - rx_ms is taken the moment the power answer arrives. It used to be taken
 *    after the whole device poll, i.e. after the optional phase block and the
 *    energy counters: a total received at second 0 that waited 3 s for the
 *    counter read started its four seconds at second 3 and was served to the
 *    Deye until second 7.
 *  - gen counts the device configurations. A poll copies the device list,
 *    waits for the network, and comes back; if the list was replaced
 *    meanwhile (another IP in the same slot, the sign flipped) its result
 *    describes a device that is no longer configured. Only a result that
 *    carries the CURRENT generation is accepted -- the control value, and
 *    with the same check phases, counters and the SunSpec layout. */
typedef struct {
    uint32_t gen;      /* configuration generation                        */
    bool     valid;    /* a reading of the active grid meter since then   */
    float    w;        /* W, + import / - export                          */
    uint32_t rx_ms;    /* when that reading was received                  */
} mb_gridctl_t;

/* New configuration (or another meter chosen): nothing read so far counts. */
static inline uint32_t mb_gridctl_reconf(mb_gridctl_t *g)
{
    g->gen++; g->valid = false; g->w = 0.0f;
    return g->gen;
}

/* A reading taken under generation `gen`. False = it belongs to an older
 * configuration and was dropped. */
static inline bool mb_gridctl_publish(mb_gridctl_t *g, uint32_t gen, float w, uint32_t rx_ms)
{
    if (gen != g->gen) return false;
    g->w = w; g->rx_ms = rx_ms; g->valid = true;
    return true;
}

static inline bool mb_gridctl_fresh(const mb_gridctl_t *g, uint32_t now_ms,
                                    uint32_t max_age_ms, float *out_w)
{
    if (!g->valid || (uint32_t)(now_ms - g->rx_ms) > max_age_ms) return false;
    if (out_w) *out_w = g->w;
    return true;
}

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
 * feed the Deye node + house balance; SoC also comes from here.
 * valid = false means "there is no such source (any more)": no master bus, the
 * bus was reconfigured. A poll that FAILED is reported with
 * modbus_tcp_rtu_deye_failed() instead -- the two used to be the same call,
 * and a Deye that stopped answering then went into the house balance as 0 W
 * (2 kW PV + 1 kW grid + 3 kW Deye = 6 kW of load became 3 kW, and the load
 * profile learned it).
 * Power and state of charge are two measurements: `soc` is NAN when the
 * register held no percentage (mb_deye_soc_pct) -- the power still counts,
 * and modbus_tcp_status_t.deye_soc is NAN then. */
void      modbus_tcp_set_rtu_deye(float w, float soc, bool valid);
void      modbus_tcp_rtu_deye_failed(void);

/* The Deye's state-of-charge register (588, over RS485 or over TCP) as a
 * MEASUREMENT: only 0..100 is a percentage. 0xFFFF ("no value") and anything
 * else above 100 is no state of charge, whatever made the inverter answer
 * it. NAN then, never the raw number: the read itself succeeded, so 65535 "%"
 * went on as a valid reading, passed every "above the lower limit" test and
 * released a discharge step (eff_sweep) -- 101 does the same without any
 * overflow. 0 and 100 are real values. Value and validity are separated
 * HERE, at the input, so that nothing behind it has to know the register's
 * special values. Pure (test_mb_grid.c). */
static inline float mb_deye_soc_pct(uint16_t raw)
{
    return raw <= 100 ? (float)raw : NAN;
}

/* Three states that must not be mixed up: not configured, measurement failed,
 * measured (0 W included). */
typedef enum {
    MB_RTU_DEYE_NONE = 0,   /* no master bus reads a Deye                     */
    MB_RTU_DEYE_OK,         /* measured, and recently                         */
    MB_RTU_DEYE_FAILED,     /* a Deye is read, but the poll failed or the last
                             * value has aged out                             */
} mb_rtu_deye_state_t;

typedef struct {
    uint8_t  st;            /* as last reported: mb_rtu_deye_state_t          */
    float    w, soc;        /* the last measurement (st == OK)                */
    uint32_t ms;            /* when it was taken                              */
} mb_rtu_deye_t;

/* The state that counts now: a measurement nobody has refreshed for
 * max_age_ms is a failed one, not a standing value. Pure (test_mb_grid.c). */
static inline mb_rtu_deye_state_t mb_rtu_deye_judge(const mb_rtu_deye_t *d,
                                                    uint32_t now_ms, uint32_t max_age_ms)
{
    if (d->st == MB_RTU_DEYE_OK && (uint32_t)(now_ms - d->ms) > max_age_ms)
        return MB_RTU_DEYE_FAILED;
    return (mb_rtu_deye_state_t)d->st;
}
mb_rtu_deye_state_t modbus_tcp_rtu_deye_state(void);

/* The Deye's term of the house balance (+ discharge / - charge), by source:
 * the AC meter in front of it, else the RS485 reading, else its battery
 * register over TCP. Returns false when there is no value; *missing then says
 * whether that is a HOLE in the balance (a Deye that is read over RS485 and
 * does not answer) or simply no Deye at all. Pure. */
static inline bool mb_deye_term(bool ac_v, float ac_w, bool tcp_v, float tcp_w,
                                mb_rtu_deye_state_t rtu, float rtu_w,
                                float *out, bool *missing)
{
    *missing = false;
    if (ac_v)                  { *out = ac_w;  return true; }
    if (rtu == MB_RTU_DEYE_OK) { *out = rtu_w; return true; }
    if (tcp_v)                 { *out = tcp_w; return true; }
    *missing = (rtu == MB_RTU_DEYE_FAILED);
    return false;
}

/* The balance itself: house = PV + batteries + grid, never below 0. False (no
 * value) while PV or grid is missing or a battery term is a hole. A battery
 * that does not exist is simply left out (byd_v / deye_v false). Pure. */
static inline bool mb_house_balance(bool pv_v, float pv, bool grid_v, float grid,
                                    bool byd_v, float byd_w, bool deye_v, float deye_w,
                                    bool bat_missing, float *house)
{
    if (!pv_v || !grid_v || bat_missing) return false;
    float h = pv + grid + (byd_v ? byd_w : 0.0f) + (deye_v ? deye_w : 0.0f);
    *house = h < 0.0f ? 0.0f : h;
    return true;
}

/* ---------------- several PV sources: full sum, night, or a part ---------
 * Every enabled device that books PV (a Fronius inverter, a production
 * meter) is an EXPECTED source. One that delivers nothing this round -- never
 * read since the start, gone quiet, or answering without a PV value -- used
 * to be skipped, and the others' production stood as the total: East 2 kW +
 * West 3 kW + grid 1 kW = 6 kW of house load became 3 kW when only West's
 * poll failed, and the load profile learned it. A silent source is now one
 * of three things:
 *
 *   NIGHT  provably dark -> it counts as a measured 0 W (a Symo switches off
 *          after sunset and stops answering; that is not a fault)
 *   GAP    there is light, so it produces an unknown amount -> the sum is
 *          only a part (mb_pv_sum_t.partial), no PV value, no house balance
 *   NONE   nothing can be said (no clock or location, never read, no other
 *          source to compare with) -> left out, as before
 *
 * What proves darkness: the sun (clock + location of the PV forecast), the
 * source's own last reading on its way out, and the sources that do answer. */
typedef enum {
    MB_SUN_UNKNOWN = 0,   /* no clock or no location                          */
    MB_SUN_DOWN,          /* below the horizon                                */
    MB_SUN_LOW,           /* up, below MB_SUN_LOW_DEG: inverters start / stop */
    MB_SUN_UP,
} mb_sun_t;
#define MB_SUN_LOW_DEG   8.0f
/* Below this an inverter is on its way to sleep (or just woke up). */
#define MB_PV_SLEEP_W    100.0f

static inline mb_sun_t mb_sun_judge(bool known, float elev_deg)
{
    if (!known)                    return MB_SUN_UNKNOWN;
    if (elev_deg < 0.0f)           return MB_SUN_DOWN;
    return elev_deg < MB_SUN_LOW_DEG ? MB_SUN_LOW : MB_SUN_UP;
}

typedef enum { MB_PV_SRC_NONE = 0, MB_PV_SRC_NIGHT, MB_PV_SRC_GAP } mb_pv_src_state_t;

/* One silent source. had / last_w: it has delivered a PV value in this
 * configuration, and the last one. peers_fresh: at least one OTHER source
 * delivers right now; peers_produce: one of them more than MB_PV_SLEEP_W. */
static inline mb_pv_src_state_t mb_pv_src_judge(mb_sun_t sun, bool had, float last_w,
                                                bool peers_fresh, bool peers_produce)
{
    const bool slept = had && last_w <= MB_PV_SLEEP_W;   /* went out with (next to) nothing */
    if (sun == MB_SUN_DOWN) return MB_PV_SRC_NIGHT;
    /* Dawn and dusk: asleep while a neighbour already (still) trickles. */
    if (sun == MB_SUN_LOW && slept) return MB_PV_SRC_NIGHT;
    /* A dark day (snow on the modules): those that answer produce nothing,
     * and this one did not go out under load. */
    const bool dark = peers_fresh && !peers_produce && (!had || slept);
    if (sun == MB_SUN_LOW || sun == MB_SUN_UP) return dark ? MB_PV_SRC_NIGHT : MB_PV_SRC_GAP;
    /* No sun to go by. */
    if (peers_produce) return MB_PV_SRC_GAP;       /* there is light              */
    if (had && !slept) return MB_PV_SRC_GAP;       /* it stopped while producing  */
    if (dark)          return MB_PV_SRC_NIGHT;
    return MB_PV_SRC_NONE;
}

typedef struct {
    bool  expected;   /* an enabled device that books PV                       */
    bool  fresh;      /* it answered recently (its contribution counts)        */
    bool  pv_v;       /* fresh: this round carried a PV value                  */
    bool  pv_miss;    /* fresh: it produces, how much is unknown (hybrid)      */
    bool  had;        /* it has delivered a PV value in this configuration     */
    float pv;         /* this round's value if fresh && pv_v, else the last one */
} mb_pv_src_t;

typedef struct {
    bool  pv_v;       /* `pv` is the production of ALL sources                 */
    float pv;         /* the sum of what was delivered (a part if `partial`)   */
    bool  partial;    /* at least one source is a hole by day                  */
    uint8_t n_night, n_gap;
} mb_pv_sum_t;

static inline void mb_pv_sum(const mb_pv_src_t *s, int n, mb_sun_t sun, mb_pv_sum_t *o)
{
    memset(o, 0, sizeof(*o));
    bool any = false;
    for (int i = 0; i < n; i++) {
        if (!s[i].expected) continue;
        if (s[i].fresh && s[i].pv_v) { o->pv += s[i].pv; any = true; }
        if (s[i].fresh && s[i].pv_miss) { o->partial = true; o->n_gap++; }
    }
    for (int i = 0; i < n; i++) {
        if (!s[i].expected || (s[i].fresh && (s[i].pv_v || s[i].pv_miss))) continue;
        bool peers_fresh = false, peers_produce = false;
        for (int j = 0; j < n; j++) {
            if (j == i || !s[j].expected || !s[j].fresh || !s[j].pv_v) continue;
            peers_fresh = true;
            if (s[j].pv > MB_PV_SLEEP_W) peers_produce = true;
        }
        switch (mb_pv_src_judge(sun, s[i].had, s[i].pv, peers_fresh, peers_produce)) {
        case MB_PV_SRC_NIGHT: any = true; o->n_night++; break;      /* a measured 0 W */
        case MB_PV_SRC_GAP:   o->partial = true; o->n_gap++; break;
        default: break;
        }
    }
    o->pv_v = any && !o->partial;
}

/* ---------------- Fronius inverter: PV and battery from AC and DC --------
 * On a hybrid, AC (model 101-113) = solar DC (model 160) + battery discharge:
 *     PV      = solar DC
 *     battery = AC - solar DC        (+ discharge / - charge)
 * Whether a unit IS a hybrid used to be decided on every poll by whether the
 * SoC read happened to succeed. One failed SoC read at night then booked 2 kW
 * of battery discharge as 2 kW of solar production. Now it is a property of
 * the device: it carries storage model 124 (has_storage) AND that model has
 * delivered a state of charge at least once since the layout was discovered
 * (bat_proven -- a GEN24 without a battery carries the model too, but never a
 * value). From then on only what can still be shown is booked:
 *     AC and DC there   -> PV and battery as above
 *     DC only           -> PV; the battery power is a hole (bat_missing)
 *     AC only           -> neither: AC alone cannot be told apart
 *                          (pv_missing + bat_missing)
 * A unit with the model but no proof yet is treated as a plain inverter
 * (PV = AC), except that PV never exceeds the solar DC when that is known: an
 * AC clearly above it comes from a battery (bat_missing). And when the unit
 * HAS a DC model (has_dc) whose read failed this round, AC alone proves
 * nothing either -- before the first successful SoC read a discharging
 * battery was still booked as sunshine in exactly that round: pv_missing.
 * A unit with the storage model but no DC model at all stays PV = AC.
 * pv_role = the device has role INVERTER (role BATTERY books no PV). Pure;
 * the caller checks the results for plausibility. */
#define MB_FRO_BAT_MARGIN_W  150.0f
typedef struct {
    bool  pv_v;         float pv;      /* PV production to book (>= 0)        */
    bool  pv_missing;                  /* it produces, but how much is unknown */
    bool  bat_v;        float bat_w;   /* battery power, + discharge          */
    bool  bat_missing;                 /* a battery is there, its power is not */
} mb_fro_split_t;

static inline void mb_fronius_split(bool has_storage, bool bat_proven, bool has_dc,
                                    bool pv_role,
                                    bool have_ac, float ac, bool have_dc, float dc,
                                    mb_fro_split_t *o)
{
    memset(o, 0, sizeof(*o));
    const float dcp = dc < 0.0f ? 0.0f : dc;
    if (has_storage && bat_proven) {
        if (have_ac && have_dc) {
            o->bat_v = true; o->bat_w = ac - dc;
            if (pv_role) { o->pv_v = true; o->pv = dcp; }
        } else {
            o->bat_missing = true;
            if (pv_role) {
                if (have_dc) { o->pv_v = true; o->pv = dcp; }
                else         o->pv_missing = true;
            }
        }
        return;
    }
    if (!pv_role || !have_ac) return;
    if (has_storage && has_dc && !have_dc) { o->pv_missing = true; return; }
    float p = ac < 0.0f ? 0.0f : ac;
    if (has_storage && have_dc) {
        float margin = fmaxf(MB_FRO_BAT_MARGIN_W, 0.10f * p);
        if (p - dcp > margin) { p = dcp; o->bat_missing = true; }
    }
    o->pv_v = true; o->pv = p;
}

/* How old the control value is, for anything that must say "stale" by itself
 * (modbus_rtu_grid_feed_state). True: a reading of the active grid meter
 * exists, *age_ms counts from its reception. False: none since the last
 * (re)configuration or change of the active meter; *age_ms then counts from
 * that moment, i.e. for how long there has been no value at least. */
bool      modbus_tcp_grid_age_ms(uint32_t *age_ms);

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
 * MUST NOT use the values. True only for phases of the SAME measurement as
 * the current total (or a later one) -- see modbus_tcp_grid_split(). */
bool      modbus_tcp_grid_phases_fresh(float p[3], uint32_t max_age_ms);

/* How the three phase values handed to the Deye came about. */
typedef enum {
    MB_SPLIT_EVEN = 0,   /* no usable phases: total / 3                      */
    MB_SPLIT_REAL,       /* phases measured with (or after) the total        */
    MB_SPLIT_EST,        /* ESTIMATED: the previous phases, shifted evenly so
                          * that they add up to the newer total              */
} mb_split_t;

/* The rule. The total is what steers; phases may only refine it. When the
 * phase block of a round is missing (read error, implausible value) the
 * snapshot of the round before is still there and still young enough -- and
 * it used to WIN: its sum was served instead of the newer total, so after a
 * load step the Deye saw the old sum for seconds ("old phases say export, new
 * total says import"). Now:
 *   phases as new as the total       -> REAL, served as measured
 *   phases older, within max_age_ms  -> EST: each phase moved by a third of
 *                                       (total - their sum). The sum is the
 *                                       new total, the imbalance between the
 *                                       phases is the last one measured.
 *   no phases / too old              -> EVEN
 * `total` must already have passed its own freshness check. */
static inline mb_split_t mb_phase_split(float total, uint32_t total_rx_ms,
                                        bool ph_valid, const float ph[3], uint32_t ph_rx_ms,
                                        uint32_t now_ms, uint32_t max_age_ms, float out[3])
{
    if (ph_valid && (uint32_t)(now_ms - ph_rx_ms) <= max_age_ms) {
        if ((int32_t)(ph_rx_ms - total_rx_ms) >= 0) {
            out[0] = ph[0]; out[1] = ph[1]; out[2] = ph[2];
            return MB_SPLIT_REAL;
        }
        float d = (total - (ph[0] + ph[1] + ph[2])) / 3.0f;
        out[0] = ph[0] + d; out[1] = ph[1] + d; out[2] = ph[2] + d;
        return MB_SPLIT_EST;
    }
    out[0] = out[1] = out[2] = total / 3.0f;
    return MB_SPLIT_EVEN;
}

/* Phase values for the control path, by that rule, from the active grid
 * meter. MB_SPLIT_EVEN with p[] untouched when there is no fresh total at all
 * (the caller has checked modbus_tcp_grid_w_fresh() and serves 0 then). */
mb_split_t modbus_tcp_grid_split(float p[3], uint32_t max_age_ms);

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
    uint16_t port;
    uint8_t slave;       /* Modbus slave/unit id */
    uint8_t mfr;         /* mb_mfr_t  */
    uint8_t role;        /* mb_role_t */
    bool    invert;      /* power sign flipped on read (mb_dev_cfg_t.invert) */
    bool    enabled;     /* polled at all (mb_dev_cfg_t.enabled) */
    bool    connected;
    float   pv_w;        /* PV contribution                 */
    float   w;           /* battery or grid power           */
    float   soc;         /* battery SoC %                   */
    /* Appended, and "unknown" rather than "ok" so that a zeroed struct keeps
     * meaning what it did: the device answered, but this quantity could not
     * be determined in its last round (a Fronius hybrid of which only a part
     * answered, mb_fronius_split). pv_w / w are 0 then and are NOT a
     * measurement -- nothing may learn from them (pv_forecast.c). */
    bool    pv_unknown;
    bool    w_unknown;
    /* The unit carries a storage model, but no state of charge came in this
     * round: `soc` is 0 then and is not "0 %". */
    bool    soc_unknown;
    /* What the last round really MEASURED, per field (the device table and
     * the APIs show a value only with its flag -- mb_dev_pv_ok() etc.): a
     * hybrid whose DC read failed answers, and its battery power is still not
     * 0 W; a grid meter has neither PV nor a state of charge. */
    bool    pv_meas;     /* pv_w is a measured PV power (0 W included)      */
    bool    w_meas;      /* w is a measured BATTERY power                   */
    bool    soc_meas;    /* soc is a measured state of charge (0 % included) */
    /* The device HAS a battery (mb_dev_has_battery). Equipment, not
     * measurability: the flags above say whether a value came in the last
     * round, this one whether a battery belongs to the device at all. The two
     * were read off each other -- an empty hybrid at rest (0 W, 0 %, both
     * measured) lost its battery line, and an inverter without storage got
     * an empty one because its two battery fields are "not measured". Stays
     * as it is while the device does not answer. */
    bool    bat_has;
} mb_dev_live_t;

/* Validity per field, for everything that shows a device's values: false
 * means "no value" (JSON flag false, "--" on a page), never 0. */
static inline bool mb_dev_pv_ok(const mb_dev_live_t *l)  { return l->connected && l->pv_meas  && !l->pv_unknown; }
static inline bool mb_dev_bat_ok(const mb_dev_live_t *l) { return l->connected && l->w_meas   && !l->w_unknown; }
static inline bool mb_dev_soc_ok(const mb_dev_live_t *l) { return l->connected && l->soc_meas && !l->soc_unknown; }

/* What the LAST ANSWERED round measured, whether or not the device answers
 * now: bit 0 PV, bit 1 battery power, bit 2 state of charge. The numbers of
 * a device that has gone quiet are kept; this says which of them were
 * measurements, so a page can show them as "last reading" instead of only
 * dashes. 0 before the first answer. */
#define MB_DEV_LAST_PV   0x01
#define MB_DEV_LAST_BAT  0x02
#define MB_DEV_LAST_SOC  0x04
static inline unsigned mb_dev_last_mask(const mb_dev_live_t *l)
{
    return (l->pv_meas  && !l->pv_unknown  ? MB_DEV_LAST_PV  : 0u) |
           (l->w_meas   && !l->w_unknown   ? MB_DEV_LAST_BAT : 0u) |
           (l->soc_meas && !l->soc_unknown ? MB_DEV_LAST_SOC : 0u);
}

/* Battery EQUIPMENT of a device, from what is known about it:
 *   - role "Batterie": the operator configured it as one;
 *   - an inverter (Fronius or Deye): once it has SHOWN a battery (proven) --
 *     a Fronius whose storage model has delivered a state of charge, a Deye
 *     that reports a battery voltage. Not by the storage model alone: a GEN24
 *     without a battery carries it too;
 *   - a meter of any kind: never.
 * Pure (test_mb_grid.c). */
static inline bool mb_dev_has_battery(uint8_t role, bool proven)
{
    if (role == MB_ROLE_BATTERY) return true;
    return role == MB_ROLE_INVERTER && proven;
}

/* A Deye hybrid shows its battery by the battery voltage (register 587, the
 * one modbus_rtu.c scales with 0.01 V): a connected battery carries its
 * voltage at ANY state of charge -- that is what tells an empty battery at
 * rest (0 W, 0 %) from a port with nothing on it. 10 V at that scale; a
 * state of charge above 0 proves it as well. Pure (test_mb_grid.c). */
#define MB_DEYE_BAT_V_MIN_RAW 1000
static inline bool mb_deye_shows_battery(uint16_t v_raw, uint16_t soc_raw)
{
    return v_raw >= MB_DEYE_BAT_V_MIN_RAW || (soc_raw >= 1 && soc_raw <= 100);
}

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

/* True while a forced discharge runs with the SLS export guard switched on
 * but without a grid reading it may steer by: the limit is not watched. */
bool modbus_tcp_sls_blind(void);
/* SLS import guard (forced charge from the grid): no fresh grid reading to
 * steer by / the Deye's charge is at its floor and the worst phase is still
 * over the limit (the BYD or the house alone draw too much). */
bool modbus_tcp_sls_import_blind(void);
bool modbus_tcp_sls_import_at_floor(void);
/* Keep `w` watts of the grid connection free for a minute (a load that is
 * about to start): the import guard throttles the Deye's charge by it. */
void modbus_tcp_sls_import_reserve(int w);

/* ---------------- comparing grid meters side by side --------------------
 * Before another meter is made the one that steers, both can be watched next
 * to each other: every enabled device with role GRID (the first
 * MB_CMP_METERS of them) is polled anyway, and its readings are additionally
 * filed here. Purely an observer -- nothing in here feeds the control value
 * or changes which meter is active.
 *
 * Time is cut into sections of MB_CMP_SLOT_MS; readings of the same section
 * are a pair "taken at the same time" (a meter polled once a second lands in
 * every section, and two meters are never further apart than one section).
 * Several readings of one meter in a section are averaged. The ring holds
 * MB_CMP_SLOTS sections = 10 minutes; older ones are overwritten.
 *
 * The rules are pure (test_mb_grid.c); modbus_tcp.c owns the one instance, in
 * PSRAM, allocated only once two grid meters are configured. */
#define MB_CMP_METERS   3
#define MB_CMP_SLOT_MS  2000
#define MB_CMP_SLOTS    300
/* Below this a reading is "about zero" and has no sign to contradict. */
#define MB_CMP_SIGN_W     100.0f     /* totals */
#define MB_CMP_SIGN_PH_W   50.0f     /* one phase */

typedef struct {
    float   w;          /* sum of the totals filed in this section          */
    float   p[3];       /* sum of the phase powers                          */
    uint8_t n, n_ph;    /* readings behind w / behind p[]                   */
} mb_cmp_cell_t;

typedef struct {
    uint32_t      no;   /* section number: time / MB_CMP_SLOT_MS            */
    mb_cmp_cell_t m[MB_CMP_METERS];
} mb_cmp_slot_t;

typedef struct {
    uint32_t      first;    /* first section that counts (see mb_cmp_reset) */
    mb_cmp_slot_t s[MB_CMP_SLOTS];
} mb_cmp_t;                 /* ~19 kB */

/* Start over (new device list). O(1): sections older than `first` are void,
 * whatever still stands in the ring. The section under way is left out too,
 * it would be a partial one. */
static inline void mb_cmp_reset(mb_cmp_t *c, int64_t now_ms)
{
    c->first = (uint32_t)(now_ms / MB_CMP_SLOT_MS) + 1u;
}

/* File one reading of meter `meter` (0..MB_CMP_METERS-1). p = its three phase
 * powers, NULL when the reading carries none. */
static inline void mb_cmp_feed(mb_cmp_t *c, int meter, int64_t now_ms, float w, const float *p)
{
    if (!c || meter < 0 || meter >= MB_CMP_METERS || now_ms < 0) return;
    uint32_t no = (uint32_t)(now_ms / MB_CMP_SLOT_MS);
    if (no < c->first) return;
    mb_cmp_slot_t *s = &c->s[no % MB_CMP_SLOTS];
    if (s->no != no) { memset(s, 0, sizeof(*s)); s->no = no; }
    mb_cmp_cell_t *m = &s->m[meter];
    if (m->n < 255) { m->w += w; m->n++; }
    if (p && m->n_ph < 255) {
        m->p[0] += p[0]; m->p[1] += p[1]; m->p[2] += p[2];
        m->n_ph++;
    }
}

/* Two values that point in opposite directions, both clearly away from 0. */
static inline bool mb_cmp_sign_clash(float a, float b, float min_w)
{
    return fabsf(a) >= min_w && fabsf(b) >= min_w && (a > 0.0f) != (b > 0.0f);
}

typedef struct {
    uint32_t window_s;      /* time the evaluation covers (<= 10 min)         */
    uint32_t slots;         /* sections in it                                 */
    uint32_t pairs;         /* sections in which BOTH meters delivered a total */
    uint32_t pairs_ph;      /* ...and both their three phases                 */
    uint32_t miss_a, miss_b;/* dropouts: sections without a reading of a / b  */
    float    mean_a_w, mean_b_w;   /* mean total over the pairs               */
    float    diff_w;        /* mean of (b - a) over the pairs, W              */
    float    absdiff_w;     /* mean of |b - a|                                */
    uint32_t sign;          /* pairs whose totals contradict in sign          */
    float    ph_diff_w[3];  /* the same per phase, over pairs_ph              */
    float    ph_absdiff_w[3];
    uint32_t ph_sign[3];
} mb_cmp_result_t;

/* Meter b against meter a over the completed sections of the last 10 minutes
 * (fewer after a reset). The section under way is left out: one of the two
 * may simply not have been polled yet. */
static inline void mb_cmp_eval(const mb_cmp_t *c, int a, int b, int64_t now_ms,
                               mb_cmp_result_t *r)
{
    memset(r, 0, sizeof(*r));
    if (!c || a < 0 || a >= MB_CMP_METERS || b < 0 || b >= MB_CMP_METERS || now_ms < 0) return;
    uint32_t cur  = (uint32_t)(now_ms / MB_CMP_SLOT_MS);
    uint32_t from = cur > MB_CMP_SLOTS - 1u ? cur - (MB_CMP_SLOTS - 1u) : 0u;
    if (from < c->first) from = c->first;
    double sa = 0, sb = 0, sd = 0, sad = 0, pd[3] = { 0, 0, 0 }, pad[3] = { 0, 0, 0 };
    for (uint32_t no = from; no < cur; no++) {
        const mb_cmp_slot_t *s = &c->s[no % MB_CMP_SLOTS];
        const mb_cmp_cell_t *ma = &s->m[a], *mb = &s->m[b];
        bool have = (s->no == no);
        bool ha = have && ma->n, hb = have && mb->n;
        r->slots++;
        if (!ha) r->miss_a++;
        if (!hb) r->miss_b++;
        if (!ha || !hb) continue;
        float wa = ma->w / (float)ma->n, wb = mb->w / (float)mb->n;
        r->pairs++;
        sa += wa; sb += wb; sd += wb - wa; sad += fabsf(wb - wa);
        if (mb_cmp_sign_clash(wa, wb, MB_CMP_SIGN_W)) r->sign++;
        if (!ma->n_ph || !mb->n_ph) continue;
        r->pairs_ph++;
        for (int k = 0; k < 3; k++) {
            float xa = ma->p[k] / (float)ma->n_ph, xb = mb->p[k] / (float)mb->n_ph;
            pd[k] += xb - xa; pad[k] += fabsf(xb - xa);
            if (mb_cmp_sign_clash(xa, xb, MB_CMP_SIGN_PH_W)) r->ph_sign[k]++;
        }
    }
    r->window_s = r->slots * (MB_CMP_SLOT_MS / 1000u);
    if (r->pairs) {
        r->mean_a_w  = (float)(sa  / r->pairs);
        r->mean_b_w  = (float)(sb  / r->pairs);
        r->diff_w    = (float)(sd  / r->pairs);
        r->absdiff_w = (float)(sad / r->pairs);
    }
    for (int k = 0; k < 3 && r->pairs_ph; k++) {
        r->ph_diff_w[k]    = (float)(pd[k]  / r->pairs_ph);
        r->ph_absdiff_w[k] = (float)(pad[k] / r->pairs_ph);
    }
}

/* The device slots being compared, in ring order (index = the `meter` of
 * mb_cmp_eval). Returns their number; fewer than two = nothing to compare. */
int       modbus_tcp_cmp_meters(uint8_t slot[MB_CMP_METERS]);
/* A copy of the ring for evaluation, with the time to evaluate it at. From
 * PSRAM; the caller free()s it. NULL: fewer than two grid meters, or no
 * memory. */
mb_cmp_t *modbus_tcp_cmp_snapshot(int64_t *now_ms);

#ifdef __cplusplus
}
#endif
