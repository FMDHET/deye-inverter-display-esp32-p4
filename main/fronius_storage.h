#pragma once

/* BYD battery behind a Fronius Symo Hybrid: read and (carefully) control it
 * over Modbus TCP, SunSpec model 124 "Storage".
 *
 * Why control at all: the BYD is the household's last-resort reserve. While
 * the energy manager charges the Deye battery from the grid, the Fronius would
 * otherwise cover that charging power from the BYD -- energy moved from one
 * battery into the other at a loss. A discharge block (OutWRte = 0 %) stops
 * that for the duration.
 *
 * Safety rules this module keeps:
 *  - nothing is ever written unless fronius_storage_block_discharge(),
 *    fronius_storage_force() or fronius_storage_set_reserve() asked for it;
 *  - every write is read back and compared -- an inverter that answers "ok"
 *    and keeps its old value is an error, not a success;
 *  - a block always carries the inverter's revert timer (InOutWRte_RvrtTms),
 *    refreshed while the block is wanted: if the display dies, the Fronius
 *    returns to its own limits by itself -- where it has one; the Symo Hybrid
 *    here does not (see no_revert), so the state is kept in NVS instead and
 *    put back after a restart;
 *  - a forced charge or discharge (the operator's, from the web page) always
 *    has an end kept by this module: a time and a SoC. It is never resumed
 *    after a restart of the display.
 *
 * Device: the first enabled Modbus-TCP device with manufacturer Fronius and
 * role inverter whose SunSpec model 124 delivers a state of charge; one that
 * only carries the model (no battery attached) is taken when no other
 * candidate has more. Each operation batch
 * borrows the connection the Modbus-TCP poll keeps to that address
 * (modbus_tcp_borrow) -- one client per datalogger, no second socket. */

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Revert time bounds for a discharge block (s). Below the minimum the 10-s
 * tick could not refresh in time; above the maximum a dead display would keep
 * the house battery locked for longer than anyone would accept. */
#define FRONIUS_STORAGE_RVRT_MIN_S   120
#define FRONIUS_STORAGE_RVRT_MAX_S   7200
#define FRONIUS_STORAGE_RVRT_DEF_S   1800

/* Forced operation of the BYD, set by the operator. */
typedef enum {
    FRONIUS_FORCE_OFF       = 0,
    FRONIUS_FORCE_CHARGE    = 1,   /* charge with exactly w, also from the grid */
    FRONIUS_FORCE_DISCHARGE = 2,   /* discharge with exactly w                  */
} fronius_force_t;

/* Who asked for a forced mode -- shown next to the order number. */
typedef enum {
    FRONIUS_SRC_UNKNOWN   = 0,     /* the old call without a source          */
    FRONIUS_SRC_PLAN      = 1,     /* energy manager, planned grid charge    */
    FRONIUS_SRC_THRESHOLD = 2,     /* energy manager, price threshold        */
    FRONIUS_SRC_WEB       = 3,
    FRONIUS_SRC_MQTT      = 4,
    FRONIUS_SRC_DISPLAY   = 5,
} fronius_src_t;

#define FRONIUS_FORCE_MIN_W      100
#define FRONIUS_FORCE_MAX_W      10000   /* clamped to WChaMax as well       */
#define FRONIUS_FORCE_DEF_MIN    60
#define FRONIUS_FORCE_MAX_MIN    720

/* A restore that failed this many times in a row (one attempt per status
 * read, every 30 s) may be given up by the operator -- never by the module
 * itself. See status.can_discard. */
#define FRONIUS_RESTORE_DISCARD_TRIES  3

typedef struct {
    bool     ok;                 /* last read succeeded                     */
    char     ip[32];
    uint16_t addr;               /* model 124 start, 0 = not found          */
    float    soc_pct, reserve_pct, wchamax_w;
    float    out_rte_pct, in_rte_pct;   /* discharge / charge limits, %     */
    uint16_t ctl_mod, rvrt_s, cha_st, grid_charge;
    bool     blocked;            /* our discharge block is in force         */
    int64_t  read_at;            /* unix */
    char     err[80];            /* German, "" = none                       */
    /* The inverter ignores InOutWRte_RvrtTms (reads 0xFFFF = "not
     * implemented"): a block does NOT lift itself if this display dies --
     * only our own release (also after a restart, see `owed`) does. Known
     * per device (address, unit, serial number): false again for another
     * inverter until that one has shown the same. */
    bool     no_revert;
    bool     owed;               /* a setting of ours still has to be undone */
    /* forced operation */
    /* forcing: the order that is requested NOW (force, force_w, force_seq)
     * was read back from the inverter, direction and power, under its own
     * number. False from the moment another order is started until the tick
     * has written and read back that one -- also when the previous order was
     * confirmed and is, for these seconds, still what the registers hold
     * (see force_conf*), and also for a renewed order with unchanged values.
     * False when nothing is requested. */
    bool     forcing;
    uint8_t  force;              /* requested: fronius_force_t              */
    uint16_t force_w;
    int64_t  force_until;        /* unix, 0 = none                          */
    float    force_soc;          /* ends at this SoC (charge >=, discharge <=) */
    char     force_end[48];      /* why the last one ended, German          */
    /* While a setting of ours is in force: the operator's own values that
     * come back when it ends (raw registers, rates in % x 100 at the
     * device's scale -2; base_in 0xFFFF = not known). */
    uint8_t  cap_pct;            /* upper charge limit asked for, 0 = off   */
    bool     lock_req;           /* the operator's discharge lock is asked for */
    bool     cap_on;             /* charging held at the cap now (verified) */
    bool     base_known;
    uint16_t base_ctl, base_out, base_in;
    /* The forced mode as an ORDER: every start gets a number of its own
     * (never 0, counted from the start of the display). Mode and end time do
     * not identify an order -- two equally long ones started in the same
     * second have both in common. */
    uint32_t force_seq;          /* the running order, 0 = none             */
    uint8_t  force_src;          /* fronius_src_t of the running order      */
    uint32_t force_end_seq;      /* the order force_end is about, 0 = none  */
    /* The MEASURED state of charge. soc_valid: the last read gave a usable
     * value (0..100 %; "not implemented" or out of range is none, 0 % is
     * one). A forced discharge needs it: without one it is not started
     * (force_end says so), and a running one that loses it is held untouched
     * -- force_soc_lost, to be ended at force_soc_until (unix) unless the
     * value comes back -- and then taken back (restore_needed until
     * confirmed). force_note: the same in German for the pages, "" = none. */
    bool     soc_valid;
    bool     force_soc_lost;
    int64_t  force_soc_until;
    char     force_note[72];
    /* The states apart. `ok` only says that the model could be READ; a
     * restore whose write or read-back failed leaves it true. Whoever warns
     * about an open restore has to look at these instead:
     *   readable          = ok
     *   own_active        a setting of ours is in force, verified
     *   restore_needed    ours is (or may be) in the inverter and nothing
     *                     asks for it any more: it has to be put back
     *   restore_failed    the last attempt at that failed (connection,
     *                     write, read-back); stays until one is confirmed or
     *                     a setting of ours is wanted and in force again
     *   restore_confirmed the last restore was written AND read back, and
     *                     nothing of ours is in the inverter since
     * restore_needed without restore_failed = due, not tried yet. */
    bool     readable;
    bool     own_active;
    bool     restore_needed;
    bool     restore_failed;
    bool     restore_confirmed;
    /* The inverter that carries our settings is no longer a storage device
     * in the device list (removed, replaced, re-addressed) -- or another
     * inverter answers at its address (dev_swapped below). Until the
     * restore THERE is confirmed only that restore goes out: no block, no
     * forced mode, no change by hand -- neither to the old device nor to a
     * new one. fronius_storage_force_start() and fronius_storage_set()
     * refuse meanwhile; a requested block or cap waits and then applies to
     * the new device. */
    bool     dev_pending;
    /* The record in NVS does not match what is in force (a write to NVS
     * failed, e.g. the marker of a confirmed restore could not be cleared).
     * Retried with every tick; see fronius_storage_owed(). */
    bool     nvs_pending;
    int16_t  restore_rc;         /* internal code of the last failed attempt, 0 = none */
    uint16_t restore_tries;      /* failed attempts in a row                */
    int64_t  restore_last;       /* unix, last attempt (failed or not), 0 = never */
    int64_t  restore_ok_at;      /* unix, last confirmed restore, 0 = never */
    char     restore_err[80];    /* German, why the last attempt failed, "" = none */
    /* (everything below was appended: older readers of this struct in the
     * firmware are compiled with it, nothing of it is stored) */
    /* Requested against confirmed. force/force_w/force_seq above are the
     * newest REQUEST; these three are what the inverter last confirmed by
     * read-back: the order's number (0 = no forced mode is confirmed), its
     * direction (fronius_force_t) and its power as written, i.e. clamped to
     * WChaMax. forcing == (force != OFF && force_conf_seq == force_seq).
     * After a stop or a new request they keep naming the order that is
     * still in the registers until the next session writes something else;
     * a failed write or a setting found gone clears them (0). */
    uint32_t force_conf_seq;
    uint8_t  force_conf;
    uint16_t force_conf_w;
    /* The order the last session of the tick worked on (0 = none). An `err`
     * belongs to the requested order only if this equals force_seq: until
     * then that order has not been tried, it is neither confirmed nor
     * refused. */
    uint32_t force_try_seq;
    /* The last usable state of charge and when it was read (unix, 0 = never
     * since the start): soc_pct itself turns NaN when a read gives none. */
    float    soc_last_pct;
    int64_t  soc_last_at;
    /* WHOSE originals are on record, against WHO answers at that address.
     * ident (fronius_ident_t) compares the two serial numbers; restore_sn is
     * the one stored with the originals ("" = none stored), dev_sn the one
     * the inverter at the address gave last ("" = none / not read yet).
     *
     * dev_swapped: both are known and differ -- a proven exchange. Nothing
     * is written to the newcomer then, neither a setting of ours nor the
     * originals of the old device; the restore stays open (owed,
     * restore_needed, dev_pending -- NOT restore_failed, no attempt is
     * made) until the old device answers there again or the operator
     * decides: fronius_storage_restore_discard() / _adopt().
     * can_discard: the open restore may be given up -- after a swap, or
     * after FRONIUS_RESTORE_DISCARD_TRIES failed attempts in a row (the old
     * device is gone or refuses).
     * can_adopt: the originals on record may be written to the newcomer. */
    uint8_t  ident;
    bool     dev_swapped;
    bool     can_discard;
    bool     can_adopt;
    char     restore_sn[32];
    char     dev_sn[32];
    /* The device the module addresses now, with `ip` above (0 = none yet). */
    uint16_t port;
    uint8_t  unit;
} fronius_storage_status_t;

/* status.ident */
typedef enum {
    FRONIUS_IDENT_NONE       = 0,  /* nothing of ours on record                 */
    FRONIUS_IDENT_SAME       = 1,  /* the inverter the originals were read from */
    FRONIUS_IDENT_UNVERIFIED = 2,  /* a serial number is missing on one side (older
                                    * record, device gives none, read refused, not
                                    * asked yet): known by its address alone     */
    FRONIUS_IDENT_OTHER      = 3,  /* another serial number: see dev_swapped     */
} fronius_ident_t;

/* The operator's settings the Fronius card can change by hand. */
typedef enum {
    FRONIUS_REG_RESERVE = 0,     /* MinRsvPct, 0..100 %                     */
    FRONIUS_REG_OUT,             /* OutWRte, discharge limit 0..100 %       */
    FRONIUS_REG_IN,              /* InWRte, charge limit 0..100 %           */
    FRONIUS_REG_CTL,             /* StorCtl_Mod, 0..3 (bit0 charge, bit1 discharge limit on) */
    FRONIUS_REG_GRID,            /* ChaGriSet, 0 = PV only, 1 = grid too    */
} fronius_reg_t;

/* Call every ~10 s from the energy manager task (`now` = unix seconds). Reads
 * the status every 30 s, applies a changed block request at once and refreshes
 * an active block's revert timer. Blocks for up to a few seconds (network). */
void      fronius_storage_tick(int64_t now);

/* Copy of the last status (spinlock, never blocks). */
void      fronius_storage_get(fronius_storage_status_t *out);

/* Request a discharge block (on) or its release (off). Applied and verified in
 * the next tick; the outcome shows in status.blocked / status.err. revert_s is
 * clamped to [FRONIUS_STORAGE_RVRT_MIN_S, FRONIUS_STORAGE_RVRT_MAX_S]
 * (0 = default); ignored for off. */
esp_err_t fronius_storage_block_discharge(bool on, uint16_t revert_s);

/* Start a forced charge/discharge with `w` watts for `minutes` (0 = default)
 * or until the BYD reaches `soc_pct`, whichever comes first; OFF ends one.
 * A discharge is only started with a measured state of charge above
 * `soc_pct`, and ended when that measurement stays away for 120 s.
 * Wins over the discharge block while it runs; afterwards the block (if the
 * energy manager still wants it) or the originals come back. Applied and
 * verified in the next tick. ESP_ERR_INVALID_ARG for values out of range. */
esp_err_t fronius_storage_force(fronius_force_t mode, uint16_t w, uint16_t minutes,
                                float soc_pct, int64_t now);

/* The same as an order with a number: *seq (may be NULL) receives the number
 * of the order just started, `src` says who asked. A new start replaces a
 * running order (which then cannot be ended by its old number any more).
 * ESP_ERR_INVALID_ARG as above (also for FRONIUS_FORCE_OFF);
 * ESP_ERR_INVALID_STATE while status.dev_pending -- nothing is taken then. */
esp_err_t fronius_storage_force_start(fronius_force_t mode, uint16_t w, uint16_t minutes,
                                      float soc_pct, int64_t now, fronius_src_t src,
                                      uint32_t *seq);

/* End the forced mode with the number `seq`, and only that one: false (and
 * nothing changes) when another order runs by now, none runs, or seq is 0.
 * `why` is shown as force_end (German, NULL = "beendet"). */
bool      fronius_storage_force_release(uint32_t seq, const char *why);

/* German name of a fronius_src_t for the pages ("" for unknown). */
const char *fronius_storage_src_name(uint8_t src);

/* The operator's discharge lock (bat_lock.c keeps its duration): a second
 * request source next to the energy manager's block -- the BYD is blocked
 * while either asks, and neither lifts the other's. */
void      fronius_storage_lock_discharge(bool on);

/* Upper charge limit of the BYD, enforced by this module: at max_soc_pct
 * charging is held (InWRte 0 %), 2 points below it released (0 or >= 100 =
 * off). SunSpec model 124 has no maximum SoC of its own. A forced mode is
 * not capped -- it has its own SoC target. */
void      fronius_storage_set_charge_cap(uint8_t max_soc_pct);

/* End a forced mode, with the reason shown as force_end (German). No-op when
 * none runs. Ends WHATEVER runs -- for "stop" by the operator; a caller that
 * only means its own order uses fronius_storage_force_release(). */
void      fronius_storage_force_stop(const char *why);

/* Set one of the operator's settings and verify it by read-back
 * (synchronous, a few seconds). While a block or forced mode of ours drives
 * that register, the value is stored as the base value restored when ours
 * ends instead (*as_base = true). Rates are 0..100 % here: negative ones are
 * forced operation, see fronius_storage_force(). */
esp_err_t fronius_storage_set(fronius_reg_t reg, float val, bool *as_base);

/* Write the minimum reserve (MinRsvPct, 0..100 %) and verify it by read-back.
 * Synchronous (network, up to a few seconds). ESP_ERR_INVALID_STATE before the
 * first tick. */
esp_err_t fronius_storage_set_reserve(float pct);

/* A setting of ours is still in the inverter, or a forced mode or the
 * charge cap is requested (also one that survived a restart
 * of the display: the state lives in NVS). The energy manager keeps ticking
 * the module while this is true, so the release goes out without anyone
 * looking at the page. Also true while the NVS record still has to be
 * rewritten (status.nvs_pending). */
bool      fronius_storage_owed(void);

/* False while InWRte is ours (a forced mode ran and is not put back yet):
 * firmware from before forced modes would release the block bits but leave
 * InWRte at the forced value. The OTA rollback refuses until then. */
bool      fronius_storage_rollback_safe(void);

/* The operator's decision about a restore that cannot go on by itself (see
 * status.dev_swapped / can_discard / can_adopt). Both are for an explicit,
 * confirmed request of the operator only, never for an automatism. Short:
 * no network, they only wait for a tick that is running.
 *
 * _discard: give the open restore up. The originals on record are forgotten
 * and NOTHING is written -- what the old inverter holds stays in it as it
 * is. From the next tick on the storage inverter is looked up in the device
 * list anew and whatever is requested applies to that one.
 *
 * _adopt: declare the originals on record valid for the inverter that
 * answers now. `sn` must be its serial number as the status showed it
 * (dev_sn): the decision cannot hit a device the operator has not seen. The
 * next tick asks for the serial number once more and then writes the
 * originals there with the usual read-back (restore_confirmed tells), or
 * keeps them as the base of a block that is still asked for. The revert
 * timer is not part of it: the newcomer keeps its own.
 *
 * ESP_ERR_INVALID_STATE: not on offer right now (can_discard / can_adopt is
 * false, or no tick ran yet). ESP_ERR_INVALID_ARG (adopt): sn is empty or
 * not the inverter that answers now. ESP_ERR_TIMEOUT: the module was busy.
 * ESP_FAIL: the decision could not be saved -- nothing has changed then. */
esp_err_t fronius_storage_restore_discard(void);
esp_err_t fronius_storage_restore_adopt(const char *sn);

#ifdef __cplusplus
}
#endif
