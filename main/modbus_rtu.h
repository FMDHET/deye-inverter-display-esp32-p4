#pragma once

/* Modbus-RTU over two RS485 buses (auto-direction transceivers).
 *
 * Each bus is independently configurable as MASTER or SLAVE:
 *   - SLAVE  -> emulate an Eastron SDM630. The Deye polls this bus and the ESP
 *              answers with the real grid power obtained over Modbus-TCP from
 *              the Fronius smart meter (modbus_tcp_get_status().grid_w).
 *   - MASTER -> read the Deye inverter (battery power + SoC) and feed it into
 *              the energy-flow model via modbus_tcp_set_rtu_deye(); the same
 *              poll also caches the inverter's own live measurements (PV,
 *              output, load, grid) -- see mb_deye_live_t.
 *
 * Bus 0 = UART1 (board pins A), bus 1 = UART2 (board pins B). Config is stored
 * in NVS and edited in the "Mod RTU" settings tab. Pins are fixed in the board
 * header.
 */

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MB_RTU_BUSES 2

typedef enum {
    MB_RTU_MASTER = 0,   /* read the Deye               */
    MB_RTU_SLAVE  = 1,   /* emulate an Eastron SDM630   */
    MB_RTU_ROLE_COUNT
} mb_rtu_role_t;

typedef struct {
    uint8_t  enabled;
    uint8_t  role;       /* mb_rtu_role_t                                  */
    uint8_t  slave_id;   /* master: Deye id to poll; slave: id we answer to */
    uint32_t baud;       /* default 9600                                   */
} mb_rtu_bus_cfg_t;

/* NOTE: fields are APPENDED AT TOP LEVEL (never inside mb_rtu_bus_cfg_t, whose
 * size is the stride of bus[] -- growing it would shift bus[1] and silently
 * corrupt every stored config). nvs_store_get_mb_rtu() accepts a shorter blob
 * and the caller pre-zeroes, so an old 16-byte record migrates in place with
 * the new fields reading 0 -> defaults below. */
typedef struct {
    mb_rtu_bus_cfg_t bus[MB_RTU_BUSES];      /* 2 x 8 = 16 B (frozen layout) */

    /* ---- Modbus-TCP <-> RTU bridge (appended) ---- */
    uint8_t  gw_enabled;      /* 0/1 master switch for the TCP server        */
    uint8_t  gw_bus_mask;     /* bit i set -> bus i is reachable via TCP     */
    uint16_t gw_port;         /* listen port (0 -> MB_GW_DEFAULT_PORT)       */
    uint16_t gw_timeout_ms;   /* RTU response timeout (0 -> default 800)     */
    uint8_t  gw_max_clients;  /* concurrent TCP clients (0 -> default 4)     */
    /* How long the meter emulation keeps answering 0 W after the grid reading
     * has gone stale, before it stops answering at all. Takes over the byte
     * that used to be `_rsv` -- stored as 0 on every existing device, which is
     * exactly "use the default" here, so no layout change and no migration.
     * 0 = default (MB_SLAVE_HOLD_DEFAULT_S), 255 = never go quiet, else seconds. */
    uint8_t  slave_hold_s;

    /* ---- the Deye as a Fronius producer meter (appended, fronius_meter.h) --
     * Served by the TCP bridge's listener, so it uses gw_port; the bridge's
     * own on/off only governs the forwarding to RS485. */
    uint8_t  frm_enabled;     /* 0/1                                         */
    uint8_t  frm_unit;        /* unit id it answers (0 -> FRM_DEFAULT_UNIT)  */
    uint8_t  _rsv2[2];        /* the struct pads to 28 anyway -- say so      */
    /* Serial number it reports (appended). The NUMBER (registers 20487/20488)
     * is what the Fronius compares and shows; the TEXT (20480..20486, one
     * character per register) goes along with it. 0 / "" -> the defaults in
     * fronius_meter.h. */
    uint32_t frm_serial;
    char     frm_serial_txt[8];   /* exactly FRM_SERIAL_TXT_LEN chars + NUL */
} mb_rtu_cfg_t;

/* A stale reading is a dead sensor in the inverter's control loop. 0 W keeps
 * the meter alive and gives the Deye nothing to chase -- right for a hiccup,
 * wrong for ten minutes: the Deye then holds its last power regardless of the
 * real load. After the bridge the emulation goes SILENT, so the Deye reports a
 * meter failure and falls back to its own CT, i.e. to a real measurement. */
#define MB_SLAVE_HOLD_DEFAULT_S   60
#define MB_SLAVE_HOLD_FOREVER     255

#define MB_GW_DEFAULT_PORT       502
#define MB_GW_DEFAULT_TIMEOUT_MS 800
/* Client slots are LWIP sockets out of a pool (CONFIG_LWIP_MAX_SOCKETS = 16)
 * shared with two HTTP servers, DNS, MQTT, WireGuard and the Modbus-TCP poll
 * workers -- so the bridge stays frugal: off by default, and even fully loaded
 * it takes at most 1 listener + 4 clients. That costs nothing in practice,
 * because RS485 is serial and extra clients would only queue behind each other.
 * Growing the pool is possible but untested on this board (see the note in
 * sdkconfig.defaults); sizing the bridge to fit avoids the question. */
/* 4 since the socket budget was fixed: the :80 server gave back 3 slots and the
 * DNS hijack no longer holds one outside AP mode, so the bridge can afford the
 * full ceiling. NOTE this is still a shared, oversubscribed pool -- if the HTTP
 * servers, the per-IP Modbus-TCP poll sockets and 4 bridge clients ever peak at
 * once it is tight again. Drop this back to 2 if `Abgew.` starts counting. */
#define MB_GW_DEFAULT_CLIENTS    4
#define MB_GW_MAX_CLIENTS        4      /* hard ceiling for gw_max_clients   */

typedef struct {
    bool     running;
    uint8_t  role;
    bool     online;     /* master: Deye responded                         */
    uint32_t polls;      /* master: ok reads; slave: requests served       */
    uint32_t errs;
    float    a, b;       /* master: deye_w, deye_soc; slave: grid_w served.
                          * deye_soc is NAN while register 588 holds no
                          * percentage (mb_deye_live_t.bat_soc_ok)          */
} mb_rtu_bus_status_t;

typedef struct {
    mb_rtu_bus_status_t bus[MB_RTU_BUSES];
    int8_t deye_bus;     /* the Deye control bus (modbus_rtu_deye_bus), -1 = none */
} mb_rtu_status_t;

esp_err_t   modbus_rtu_start(void);
/* True only when modbus_rtu_start() created EVERYTHING the module needs
 * locally: the mutex for Deye register requests, both bridge slots and both
 * bus tasks. The request mutex used to go unchecked -- without it every
 * modbus_rtu_deye_read/_write ends at once with -101, and the start still
 * reported success. For the start-up check (OTA confirmation). */
bool        modbus_rtu_started(void);
void        modbus_rtu_get_status(mb_rtu_status_t *out);

/* ---------------- which bus is "the Deye" ------------------------------
 * Both buses may be MASTER. Everything that means THE Deye -- the register
 * access behind /deye and deye_ctrl (modbus_rtu_deye_read/_write), the live
 * values, the battery reading for the energy flow -- belongs to exactly ONE
 * of them, the control bus: the enabled master with the lowest index. Both
 * bus tasks used to serve the one global request with their own slave id, so
 * a write could go out on bus 0 and its read-back on bus 1, and the live
 * values alternated between two inverters.
 * A second master stays what it is useful for: a bus for the TCP bridge. It
 * is not polled on our own and never sees a Deye write. */
static inline int mb_rtu_deye_bus_of(const mb_rtu_cfg_t *c)
{
    for (int i = 0; i < MB_RTU_BUSES; i++)
        if (c->bus[i].enabled && c->bus[i].role == MB_RTU_MASTER) return i;
    return -1;
}
int         modbus_rtu_deye_bus(void);       /* -1 = no enabled master bus */

/* ---------------- the control target, bound to an intervention ---------
 * A forced mode is written to ONE inverter: the control bus and the slave id
 * of that moment. Taking it back must reach the same device. The
 * configuration could be changed in between -- a second master enabled below
 * the control bus, another slave id -- and "Normal" then went to a different
 * device and was booked as done.
 *
 * modbus_rtu_deye_target() names the device every Deye access goes to right
 * now (bus -1 / slave 0 = none). While the target is LOCKED (deye_ctrl: a
 * forced mode is in force or Normal is still owed), modbus_rtu_set_cfg() and
 * the settings import refuse every change that would move it
 * (ESP_ERR_INVALID_STATE): another control bus, another slave id or baud rate
 * on it, its role or its switch, or enabling a master with a lower index that
 * would take over. Everything else -- the other bus, the bridge, the hold
 * window -- stays changeable. With no target at all (no enabled master)
 * nothing is bound to a device and nothing is refused.
 * The lock lives in RAM: after a restart the owner sets it again. */
void        modbus_rtu_deye_target(int *bus, uint8_t *slave);
void        modbus_rtu_deye_target_lock(bool on);
bool        modbus_rtu_deye_target_locked(void);

/* Pick the control target AND lock it, in one step. Reading the target and
 * setting the lock as two calls left a gap: a configuration change in between
 * moved the target, and the order was then bound to a device it was never
 * meant for. This runs under the same lock as modbus_rtu_set_cfg(), which
 * holds it from its target check until the new configuration is in force --
 * so a change either happens completely before (the new target is returned
 * and locked) or is refused afterwards.
 * ESP_OK: *bus / *slave name the target and it is locked (it stays locked if
 * it already was). ESP_ERR_NOT_FOUND: no enabled master, nothing to bind an
 * order to; NOTHING was locked, *bus = -1, *slave = 0 -- the caller must
 * refuse the order instead of storing it for a device configured later.
 * Release with modbus_rtu_deye_target_lock(false). */
esp_err_t   modbus_rtu_deye_target_acquire(int *bus, uint8_t *slave);

/* The rule, pure: would going from `cur` to `next` move the control target?
 * Both configurations as they are stored (defaults filled in). */
static inline bool mb_rtu_target_moves(const mb_rtu_cfg_t *cur, const mb_rtu_cfg_t *next)
{
    int cb = mb_rtu_deye_bus_of(cur), nb = mb_rtu_deye_bus_of(next);
    if (cb < 0) return false;            /* nothing is bound to a device      */
    if (nb != cb) return true;           /* gone, or another bus takes over   */
    return cur->bus[cb].slave_id != next->bus[cb].slave_id ||
           cur->bus[cb].baud     != next->bus[cb].baud;
}

/* What modbus_rtu_set_cfg() would say to `next`, without storing anything:
 * ESP_ERR_INVALID_STATE while the target is locked and `next` moves it, else
 * ESP_OK. For writers that store the blob themselves (the settings import). */
esp_err_t   modbus_rtu_cfg_check(const mb_rtu_cfg_t *next);

/* Grid setpoint (W) for the zero-export trick: the SLAVE emulation reports
 * (real grid - setpoint) to the Deye, so the Deye drives the real grid point to
 * the setpoint. Set from the main-screen slider; persisted in NVS. */
int         modbus_rtu_get_grid_setpoint(void);
void        modbus_rtu_set_grid_setpoint(int w);

/* ---------------- per-phase manipulation of the served meter ------------
 * The SDM630 emulation normally forwards the real grid power (minus the
 * setpoint). For commissioning and for tricking a Deye that balances per phase,
 * each phase can be overridden independently. The result is what the inverter
 * sees as "the grid" -- it WILL regulate against it, so this is deliberately a
 * separate NVS blob with its own master switch that defaults to OFF. */
typedef enum {
    MB_PH_OFF = 0,    /* pass the real phase through            */
    MB_PH_OFFSET,     /* served = real + value        (W)       */
    MB_PH_ABS,        /* served = value               (W)       */
    MB_PH_SCALE,      /* served = real * value / 100  (%)       */
    MB_PH_MODE_COUNT
} mb_phase_mode_t;

typedef struct {
    uint8_t mode;     /* mb_phase_mode_t */
    uint8_t _rsv[3];
    float   value;    /* W for OFFSET/ABS, percent for SCALE */
} mb_phase_cfg_t;     /* 8 B */

typedef struct {
    uint8_t        enabled;   /* master switch; 0 -> ph[] is ignored entirely */
    uint8_t        _rsv[3];
    mb_phase_cfg_t ph[3];     /* L1..L3 */
} mb_manip_cfg_t;

/* Every value the emulation currently answers with, for the /meter page. */
typedef struct {
    bool     fresh;           /* grid reading fresh -> real values forwarded  */
    bool     per_phase;       /* real per-phase data (Eltako) vs. total/3     */
    float    real_p[3];       /* meter side, before setpoint + manipulation   */
    float    real_total;
    int      setpoint;        /* W, split evenly over the three phases        */
    float    served_p[3];     /* active power the Deye is told, per phase     */
    float    served_total;
    float    served_v[3];     /* voltage / current the emulation synthesises  */
    float    served_i[3];
    /* What the Deye ASKS and what we ANSWER are counted apart. `requests`
     * used to count answers only, so an emulation that had gone silent on
     * purpose (grid reading stale, bridge over) looked exactly like a Deye
     * that had stopped asking -- and after five minutes the display told the
     * operator to cut the power. */
    uint32_t requests;        /* valid SDM630 requests RECEIVED since boot
                               * (our id, FC03/04, CRC ok) -- answered or not */
    uint32_t age_ms;          /* since the last such request (0 = never)      */
    uint32_t answered;        /* ...of which we sent an answer                */
    uint32_t answer_age_ms;   /* since the last answer sent (0 = never)       */
    uint32_t skipped;         /* ...of which we deliberately left unanswered
                               * (quiet, see below)                           */
    bool     slave_running;   /* a bus is actually in SDM630-slave mode       */
    bool     quiet;           /* bridge over: emulation is not answering      */
    uint16_t hold_s;          /* the bridge window in force (0 = never quiet) */
    uint32_t stale_s;         /* seconds the grid reading has been stale      */
    bool     phase_est;       /* served phases are ESTIMATED: the previous
                               * phase split shifted to the newer total
                               * (MB_SPLIT_EST, modbus_tcp.h)                 */
    /* Everything above `requests` is a PREVIEW, recomputed at the moment of
     * the call. This is the last answer that really went out on the wire --
     * the last one that CARRIED power registers: an answer to a voltage or
     * frequency request tells the Deye nothing about the grid. */
    bool     sent_valid;      /* such an answer has been sent since boot      */
    bool     sent_fresh;      /* it carried a real reading (false = 0 W bridge) */
    float    sent_p[3];
    float    sent_total;
} mb_served_t;

void        modbus_rtu_get_served(mb_served_t *out);
void        modbus_rtu_get_manip(mb_manip_cfg_t *out);

/* ---------------- is the Deye fed a real grid reading? -----------------
 * For the alarm "Regelzaehler veraltet". It used to look at mb_served_t.quiet
 * -- the emulation's silence -- which is only updated when the Deye asks, and
 * is never reached at all with unbounded bridging (slave_hold_s = 255): a
 * meter dead for hours raised nothing. This goes by the AGE of the control
 * value itself, whoever asks, and names bridging and deliberate silence as
 * states of their own:
 *   NONE     no grid meter is configured -- nothing that could be stale
 *   FRESH    the reading is younger than MB_CTRL_MAX_AGE_MS
 *   BRIDGED  stale; a meter bus answers 0 W (inside the bridge window, or
 *            for good with unbounded bridging)
 *   SILENT   stale for longer than the bridge window; the meter bus stays
 *            silent on purpose, the Deye falls back to its own CT
 *   STALE    stale, and no bus emulates a meter: nothing regulates on it
 * Everything except NONE and FRESH means "the grid meter is stale".
 * *age_ms (optional): age of the last reading, UINT32_MAX when there has
 * been none since the meter was configured or chosen. */
typedef enum {
    MB_GRID_FEED_NONE = 0,
    MB_GRID_FEED_FRESH,
    MB_GRID_FEED_BRIDGED,
    MB_GRID_FEED_SILENT,
    MB_GRID_FEED_STALE,
} mb_grid_feed_t;
mb_grid_feed_t modbus_rtu_grid_feed_state(uint32_t *age_ms);
const char    *modbus_rtu_grid_feed_text(mb_grid_feed_t st);   /* German, "" for NONE/FRESH */

/* A standing intervention must not outlive the person who started it: phase
 * manipulation switches itself off after this long, and a restart switches it
 * off outright (it lives only in us, so resuming it after an unattended reboot
 * would mean quietly lying to the inverter again). Same reasoning as
 * DEYE_FORCE_MAX_S in deye_ctrl.h, same duration. */
#define MB_MANIP_MAX_S  (2 * 60 * 60)

/* Seconds until that automatic switch-off; 0 when manipulation is off. */
uint32_t    modbus_rtu_manip_left_s(void);
esp_err_t   modbus_rtu_set_manip(const mb_manip_cfg_t *cfg);
const char *modbus_rtu_phase_mode_name(uint8_t mode);

/* ---------------- live values the Deye reports about itself ------------
 * The MASTER bus polls the inverter's own measurements alongside the battery
 * read that feeds the energy-flow model, and caches them here for /api/deye/live
 * (the "Was der Deye daraus macht" cards on the /deye page). Everything is
 * already scaled to its physical unit, so consumers never touch raw registers.
 *
 * Read in four FC03 blocks; `blocks` says which of them answered in the last
 * round, so one failing range (a model without a generator port, say) leaves
 * the other values usable instead of blanking the whole struct. */
#define MB_DEYE_BLK_BAT   0x01   /* 586..592  battery                       */
#define MB_DEYE_BLK_GRID  0x02   /* 598..625  grid side, incl. external CT  */
#define MB_DEYE_BLK_OUT   0x04   /* 627..655  inverter output + load        */
#define MB_DEYE_BLK_PV    0x08   /* 672..683  PV strings                    */
#define MB_DEYE_BLK_ALL   0x0F

/* Long-term conversion energy (Wh), see mb_deye_live_t. Stored as an NVS blob,
 * so fields are only ever appended. `start` is the unix time of the first
 * counted round, 0 while the clock was not set yet. */
typedef struct {
    double  dis_dc, dis_ac, chg_ac, chg_dc;
    int64_t start;
} mb_deye_eff_lt_t;

typedef struct {
    bool     valid;        /* at least one block has ever been read        */
    bool     online;       /* the last poll round answered -- and it is not
                            * older than MB_DEYE_ONLINE_MAX_AGE_MS: a round
                            * that never comes (requests jumping the queue,
                            * a stuck task) used to leave this true for ever */
    uint8_t  blocks;       /* MB_DEYE_BLK_* that answered last round       */
    uint32_t age_ms;       /* since the last successful round (0 = never)  */

    /* Battery (586..592). p is + discharge / - charge, like the RTU status.
     *
     * The state of charge has its own validity, apart from the block's: the
     * read can succeed and register 588 still hold 0xFFFF or a number above
     * 100. bat_soc is NAN then -- never the raw 65535, which passed every
     * "above the lower limit" test -- and bat_soc_ok is false, while power,
     * voltage, current and temperature of the same answer stay measurements
     * (MB_DEYE_BLK_BAT stays set). 0 % and 100 % are valid values.
     *   bat_soc_ok  bat_soc was MEASURED, as a percentage, in a round that
     *               still counts (true implies online and MB_DEYE_BLK_BAT).
     *               False: the register held no percentage, the battery read
     *               failed, or the record has aged out -- bat_soc is then NAN
     *               or an older value, and nothing may act on it.
     * A consumer that watches a limit goes by modbus_rtu_deye_soc() as
     * before: the last GOOD value with the age of its measurement. */
    float bat_temp, bat_v, bat_soc, bat_p, bat_i;
    bool  bat_soc_ok;

    /* Grid side (598..625). Sign follows the meter convention: + = import.
     * `inner` is the inverter's internal transformer measurement, `ct` the
     * external CT/meter input -- that is the one our SDM630 emulation feeds,
     * so it is what the manipulation shows up in. */
    float grid_v[3], grid_freq;
    float grid_inner_p[3], grid_inner_total;
    float grid_ct_p[3], grid_ct_total;
    float grid_p[3], grid_total;

    /* Inverter output + load (627..655).
     *
     * inv_p/inv_total are NEGATED against the raw register (see poll_deye) so
     * they follow the same rule as bat_p: + = power flows INTO the inverter at
     * this port. Concretely:
     *     +  draws on the AC side   (charging the battery)
     *     -  delivers on the AC side (feeding house/grid)
     * load_p and ups_p are raw. On an installation with nothing on the backup
     * port they mirror the AC flow (they track inv_p to within a few watts),
     * so they carry the Deye's own sign, not this one. */
    float inv_v[3], inv_i[3], inv_p[3], inv_total, inv_freq;
    float ups_p[3], ups_total;                    /* backup (UPS) output   */
    float load_v[3], load_i[3], load_p[3], load_total, load_freq;

    /* PV strings (672..683). pv_total is the sum of the four string powers.
     * Like every block: a measurement of THIS round only while
     * (blocks & MB_DEYE_BLK_PV) is set -- otherwise the numbers are those of
     * an earlier round, carried over (pv_forecast.c leaves a gap then). */
    float pv_p[4], pv_v[4], pv_i[4], pv_total;

    /* Conversion energy in Wh, integrated by poll_deye over the rounds in
     * which battery, output and PV all answered and the power was steady. The
     * DC side is the battery PLUS PV: with the sun up the inverter is fed from
     * both, and only the sum balances against its AC output.
     *     e_dis_dc -> e_dis_ac   battery discharges: DC in, AC out
     *     e_chg_ac -> e_chg_dc   battery charges from the AC side
     * e_dis_ac / e_dis_dc is the discharge efficiency, e_chg_dc / e_chg_ac the
     * charge one. Double, because a float stops resolving 2 s steps of a few
     * Wh once the sum reaches the MWh range.
     *
     * The short-term sums start at boot and on modbus_rtu_reset_deye_eff();
     * the discharge pair ALSO restarts once the battery has sat at 100 % SoC
     * for an hour, so it always describes the discharge since the last full
     * charge. `lt` runs alongside, lives in NVS and is never reset. */
    double   e_dis_dc, e_dis_ac, e_chg_ac, e_chg_dc;
    uint32_t eff_s;          /* seconds the charge pair covers               */
    uint32_t eff_dis_s;      /* seconds the discharge pair covers            */
    bool     eff_dis_full;   /* discharge pair was restarted by a full battery */
    uint32_t full_s;         /* how long the SoC has sat at 100 % (0 = not)  */
    bool     eff_ok;         /* this round was steady and plausible, so it
                              * counted -- only then is a momentary
                              * efficiency worth showing                      */
    mb_deye_eff_lt_t lt;
    uint32_t rounds;         /* poll rounds since boot: a consumer sampling
                              * faster than the 2 s cadence (eff_sweep) uses
                              * it to take each round exactly once            */

    /* The Deye's own battery counters (516..519, 0.1 kWh, low word first):
     * energy charged / discharged since commissioning, for Home Assistant's
     * energy dashboard. Read every MB_DEYE_ECTR_POLL_MS; a reading that runs
     * backwards or jumps is dropped (energy_ctr.h). */
    bool     ectr_ok;        /* both counters read at least once since boot  */
    uint32_t ectr_age_ms;    /* since the older of the two was last accepted */
    double   bat_chg_kwh, bat_dis_kwh;
} mb_deye_live_t;

#define MB_DEYE_ECTR_POLL_MS 30000

/* Past this age of the last successful battery read the Deye no longer counts
 * as online (5 poll intervals). */
#define MB_DEYE_ONLINE_MAX_AGE_MS 10000

/* The Deye's state of charge together with the age of its MEASUREMENT.
 * The age counts on a monotonic clock from the moment register 588 was last
 * read successfully -- it grows through failed reads, through rounds that
 * never happen and through anything else that does not deliver a new value,
 * and nothing but a new measurement resets it. A consumer that watches a
 * limit must go by this age, not by `online`/`valid`: a formally valid value
 * from three minutes ago is no basis for "still above the limit".
 *   modbus_rtu_deye_soc_age_ms()  UINT32_MAX = never measured (since boot or
 *                                 since the control bus was reconfigured)
 *   modbus_rtu_deye_soc()         false = never measured; else *soc (%) and
 *                                 *age_ms, either may be NULL */
uint32_t    modbus_rtu_deye_soc_age_ms(void);
bool        modbus_rtu_deye_soc(float *soc, uint32_t *age_ms);

/* ---------------- efficiency by power (the curve) ----------------------
 * Every round that counts for the sums above also lands in a power bin, so
 * the efficiency can be read per power range instead of as one average.
 * The bin is chosen by the AC side in both directions -- delivered power when
 * discharging, drawn power when charging -- so both curves share one x axis.
 * 250 W bins from 1 to 5 kW, the range the house actually runs in and the
 * sweep's default steps; coarser above.
 *
 * Rounds with less than MB_EFF_IDLE_W on the AC side go to `idle` instead:
 * the battery then feeds the inverter's own consumption and nothing else,
 * which is the fixed loss in watts (idle.in / hours), not a point of the
 * curve.
 *
 * Floats, not doubles: the record (~0.7 kB) lives in a 24 KB NVS partition
 * next to every setting of the device. A float sum resolves a 2 s round of 100 W
 * (0.06 Wh) until the bin holds about 1 MWh. */
#define MB_EFF_BINS    29
#define MB_EFF_IDLE_W  50.0f
#define MB_EFF_CURVE_VER 1
extern const uint16_t MB_EFF_BIN_LO[MB_EFF_BINS];   /* lower edge in W */

typedef struct {
    float    in_wh, out_wh;  /* efficiency = out / in, both directions        */
    uint32_t s;              /* seconds counted                               */
} mb_eff_bin_t;

typedef struct {
    uint16_t     ver;        /* MB_EFF_CURVE_VER                              */
    uint16_t     nbins;      /* MB_EFF_BINS -- another layout is discarded    */
    uint32_t     start;      /* unix time of the first counted round, 0 = n/a */
    mb_eff_bin_t dis[MB_EFF_BINS];   /* discharge: in = bat+PV, out = AC     */
    mb_eff_bin_t chg[MB_EFF_BINS];   /* charge:    in = AC,     out = bat+PV */
    mb_eff_bin_t idle;               /* discharging, AC below MB_EFF_IDLE_W  */
} mb_eff_curve_t;

/* Bin of an AC power (W, >= 0). */
int         mb_eff_bin_of(float ac_w);
void        modbus_rtu_get_eff_curve(mb_eff_curve_t *out);

/* Energy manager HOLD: the Deye must not discharge (it may still charge from
 * a surplus) -- done through the meter emulation, no register writes. Lasts
 * for_s seconds (<= 3600) and must be renewed; 0 ends it at once. Expiry is
 * the safety net: a stalled energy manager cannot leave the battery parked. */
void        modbus_rtu_set_hold(uint32_t for_s);
bool        modbus_rtu_hold_active(void);
/* The operator's lock of the Deye battery (deye_lock.h): the same hold, a
 * second source with the same rules -- the battery is held while either is
 * in force, and neither lifts the other. */
void        modbus_rtu_set_lock(uint32_t for_s);
bool        modbus_rtu_lock_active(void);

/* What has become of a hold/lock. A running timer alone (hold_active /
 * lock_active) only says that it was ASKED for. The hold works through the
 * meter emulation and needs three more things: a fresh grid reading, a fresh
 * output reading of the Deye, and a Deye that actually polls our slave bus.
 * Without any one of them nothing is corrected and the battery keeps
 * discharging behind a display that says "gesperrt".
 *   requested  a hold or lock timer is running
 *   sent       the last answer with POWER registers that went out on the
 *              UART (not older than MB_HOLD_SENT_MAX_MS) carried the hold
 *              correction. An answer to a voltage or frequency request, or
 *              one the UART did not take, does not count: nothing of the
 *              correction reached the Deye with it.
 *   effect     MB_HOLD_EFFECT_*: measured at the battery register
 *   violated   the battery has been discharging for longer than
 *              MB_HOLD_TOL_S although a hold is requested */
#define MB_HOLD_SENT_MAX_MS   10000
#define MB_HOLD_TOL_S         90      /* the Deye ramps down over some seconds */
#define MB_HOLD_TOL_W         150.0f  /* standby + register noise              */
enum {
    MB_HOLD_EFFECT_UNKNOWN = 0,   /* no fresh battery reading                 */
    MB_HOLD_EFFECT_OK,            /* battery is not discharging               */
    MB_HOLD_EFFECT_PENDING,       /* still discharging, inside the tolerance  */
    MB_HOLD_EFFECT_NONE,          /* still discharging past it -> violated    */
};
enum {
    MB_HOLD_WHY_OK = 0,
    MB_HOLD_WHY_NO_SLAVE,         /* no bus in meter (slave) mode             */
    MB_HOLD_WHY_NOT_POLLED,       /* the Deye does not ask / we stay silent   */
    MB_HOLD_WHY_GRID_STALE,       /* no fresh grid reading: 0 W is served     */
    MB_HOLD_WHY_NO_OUTPUT,        /* no fresh Deye output reading             */
};
typedef struct {
    bool     requested;
    bool     sent;
    uint8_t  why;            /* MB_HOLD_WHY_*: why nothing is sent (requested && !sent) */
    uint8_t  effect;         /* MB_HOLD_EFFECT_* (UNKNOWN when not requested)  */
    bool     violated;
    uint32_t discharge_s;    /* how long the battery has been discharging under the hold */
    float    bat_w;          /* battery power, + discharge (NAN = unknown)     */
} mb_hold_state_t;
void        modbus_rtu_get_hold_state(mb_hold_state_t *out);
const char *modbus_rtu_hold_why_text(uint8_t why);   /* German, "" for OK */
/* Start the curve over (user action). Saved to NVS right away. */
void        modbus_rtu_reset_eff_curve(void);

void        modbus_rtu_get_deye_live(mb_deye_live_t *out);
/* Zero the short-term conversion-energy sums (user action from the /deye
 * page). The long-term sums are deliberately not reachable from here. */
void        modbus_rtu_reset_deye_eff(void);

/* On-demand Deye holding-register access for the /deye web page, served by the
 * Deye-master bus task between polls (no UART contention). Read up to 64 regs
 * (FC03) or write one (FC06). Return 0 on success, negative on error/timeout.
 *
 * Every request is bound to its target when it is queued: the control bus and
 * its slave id (modbus_rtu_deye_target) together with the bus configuration
 * they were read from, and a running request number. It is sent only while
 * that configuration is still in force, to the slave id it carries, and its
 * answer is handed to that request number alone. If the bus configuration
 * changes while it waits or while its answer is on the way, it ends with
 * MB_DEYE_REQ_ERR_TARGET: it is not re-addressed to the device configured
 * now, and a write is then NOT confirmed (it may or may not have reached the
 * old device) -- read back before assuming anything.
 *   -100  bad arguments            -101  module not started
 *   -102  another request did not finish in time
 *   -103  no control bus (at once), or the bus task did not come round (3 s)
 *   MB_DEYE_REQ_ERR_TARGET  see above; from the _at variants also: the device
 *                            named is not the control target
 *   -1..-4, -10  the exchange itself (timeout, wrong id/function, CRC, echo)
 * The _at variants name the device the caller means -- the one it locked
 * with modbus_rtu_deye_target_acquire(), say: nothing is sent unless exactly
 * that (bus, slave) is the control target. */
#define MB_DEYE_REQ_ERR_TARGET (-110)
int         modbus_rtu_deye_read(uint16_t addr, uint16_t count, uint16_t *out);
int         modbus_rtu_deye_write(uint16_t addr, uint16_t val);
int         modbus_rtu_deye_read_at(int bus, uint8_t slave, uint16_t addr,
                                    uint16_t count, uint16_t *out);
int         modbus_rtu_deye_write_at(int bus, uint8_t slave, uint16_t addr, uint16_t val);
void        modbus_rtu_get_cfg(mb_rtu_cfg_t *out);
esp_err_t   modbus_rtu_set_cfg(const mb_rtu_cfg_t *cfg);
const char *modbus_rtu_role_name(uint8_t role);

/* ---------------- TCP <-> RTU bridge back-end -------------------------
 * modbus_gw.c accepts Modbus-TCP clients and hands each request here. The
 * RS485 UART stays owned by its bus task: a request is parked in a per-bus
 * slot, the bus task runs it between its own polls, and the caller blocks on
 * a semaphore. That keeps the timing-critical Eastron emulation and the Deye
 * control writes on their existing path -- the bridge only borrows the bus. */

#define MB_RTU_ADU_MAX 256   /* RTU frame incl. CRC */

/* Run one raw RTU transaction on `bus`.
 *   req  = [slave id][PDU...]   WITHOUT CRC (it is appended here)
 *   resp = [slave id][PDU...]   WITHOUT CRC (it is verified and stripped)
 * Returns the response length (>0) or a negative error. Only buses that
 * modbus_rtu_bus_can_gateway() accepts are served -- and that is checked
 * again when the frame is sent: a frame parked under a bus configuration
 * that has changed since, or for a bus that is no bridge bus any more, ends
 * with MB_RTU_TXN_ERR_CFG and nothing goes onto the wire. */
#define MB_RTU_TXN_ERR_CFG (-109)
int  modbus_rtu_txn(int bus, const uint8_t *req, int req_len,
                    uint8_t *resp, int resp_max, uint32_t timeout_ms);

/* True when `bus` may carry bridge traffic: the bridge is on, the bus is
 * flagged in gw_bus_mask, and the bus is an ENABLED MASTER. A SLAVE bus is
 * refused on purpose -- there the Deye is the master and our injected request
 * would collide with its polling. */
bool modbus_rtu_bus_can_gateway(int bus);

/* Map a Modbus-TCP unit id onto a bus, or -1 if nothing serves it:
 *   1. a gateway bus whose configured slave_id equals `unit` wins, so two
 *      buses can be addressed side by side (multi-RTU);
 *   2. otherwise, if exactly ONE bus is gateway-enabled, it takes every unit
 *      id, which lets a multi-drop RS485 segment be reached transparently. */
int  modbus_rtu_gw_route(uint8_t unit);

/* Self-test: physically connect bus A and bus B RS485 lines together
 * (A-TX→B-RX, A-RX→B-TX), then call modbus_rtu_selftest_start().
 * Bus B (master UART) sends an FC03 request addressed to bus A's slave_id;
 * bus A's slave task responds; bus B verifies the response.
 * Poll modbus_rtu_selftest_result() for the outcome. */
typedef enum {
    MB_RTU_SELFTEST_IDLE    = 0,
    MB_RTU_SELFTEST_PENDING,    /* request queued, not yet running  */
    MB_RTU_SELFTEST_PASS,
    MB_RTU_SELFTEST_FAIL,
} mb_rtu_selftest_state_t;

typedef struct {
    mb_rtu_selftest_state_t state;
    int32_t latency_ms;         /* round-trip time; -1 if not measured */
    char    error[80];
} mb_rtu_selftest_result_t;

void                     modbus_rtu_selftest_start(void);
mb_rtu_selftest_result_t modbus_rtu_selftest_result(void);

#ifdef __cplusplus
}
#endif
