#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Deye battery operating mode selectable from the dashboard popup. */
typedef enum {
    DEYE_MODE_NORMAL = 0,       /* inverter regulates normally               */
    DEYE_MODE_FORCE_CHARGE,     /* force the battery to charge   at power_w   */
    DEYE_MODE_FORCE_DISCHARGE,  /* force the battery to discharge at power_w   */
    DEYE_MODE_COUNT,
} deye_mode_t;

/* A forced mode is a standing intervention in the inverter's own control, so it
 * must not be able to outlive the display: after this long deye_ctrl falls back
 * to Normal on its own (and a restart resets it, see deye_ctrl_start). */
#define DEYE_FORCE_MAX_S  (2 * 60 * 60)
/* The energy manager may set a longer window for its own blocks (a cheap
 * night), but never longer than this. */
#define DEYE_AUTO_MAX_S   (12 * 60 * 60)

/* Power range deye_ctrl_apply() accepts (W). One definition for the LCD slider,
 * the HA discovery payload and the MQTT command parser -- the slider used to
 * offer 0..22000 while the backend silently clamped to this. */
#define DEYE_POWER_MIN  1000
#define DEYE_POWER_MAX  20000
/* Lowest power the efficiency sweep may set (deye_ctrl_apply_sweep, retune).
 * The inverter takes it -- 143 is plain watts, 128 is 5 A at 250 W -- but the
 * user-facing range stays at DEYE_POWER_MIN: a Normal apply with 0 W from the
 * display would otherwise leave a 250 W user setpoint behind for the next
 * forced mode from Home Assistant. */
#define DEYE_POWER_FLOOR 250

/* Who gave the order in force. Mode and watts alone cannot tell two orders
 * apart (the plan and a person may both ask for 3 kW of charge), so every
 * order carries its source and a running number; whoever started a session
 * ends it by that number and can never end someone else's. */
typedef enum {
    DEYE_SRC_NONE = 0,          /* nothing ordered since boot                 */
    DEYE_SRC_DISPLAY,           /* the touch display                          */
    DEYE_SRC_MQTT,              /* classic MQTT select / number               */
    DEYE_SRC_WEB,               /* forced mode of the web page / HA (deye_force) */
    DEYE_SRC_THRESHOLD,         /* energy manager: charge below X ct          */
    DEYE_SRC_PLAN,              /* energy manager: the plan                   */
    DEYE_SRC_SWEEP,             /* efficiency sweep                           */
    DEYE_SRC_SYSTEM,            /* time limit, restart undo                   */
    DEYE_SRC_COUNT,
} deye_src_t;

/* True for the sources a person stands behind. The automation (threshold,
 * plan) keeps its hands off while one of these holds a forced mode. */
static inline int deye_src_is_manual(deye_src_t s)
{
    return s == DEYE_SRC_DISPLAY || s == DEYE_SRC_MQTT || s == DEYE_SRC_WEB || s == DEYE_SRC_SWEEP;
}

/* ---- why an order was refused at acceptance: one code per cause (F16) ----
 * "No usable SoC" (deye_force) and "no control bus" (deye_ctrl) both came
 * back as ESP_ERR_NOT_FOUND, and whichever a caller asked about first won: a
 * CHARGE without a bus was answered with "kein aktueller Ladestand". The same
 * went for ESP_ERR_INVALID_STATE (clock not set / undo owed to another device
 * / not the order in force). Every cause has its own value now -- the switch
 * in deye_ctrl_refusal_de() would not compile with two alike -- and web, MQTT
 * and the display take their text from that ONE table. */
#define DEYE_ERR_NO_BUS      ESP_ERR_NOT_FOUND                /* no RTU master: no device to send it to    */
#define DEYE_ERR_BASE        0x20D00                          /* our own, outside the ranges the IDF uses  */
#define DEYE_ERR_UNDO_OWED   ((esp_err_t)(DEYE_ERR_BASE + 1)) /* Normal is still owed to ANOTHER device    */
#define DEYE_ERR_NO_SOC      ((esp_err_t)(DEYE_ERR_BASE + 2)) /* discharge with a floor: no fresh, valid SoC */
#define DEYE_ERR_SOC_LOW     ((esp_err_t)(DEYE_ERR_BASE + 3)) /* ... SoC already at or below the floor      */
#define DEYE_ERR_NO_WRITER   ((esp_err_t)(DEYE_ERR_BASE + 4)) /* the writer task does not run / stands still */
#define DEYE_ERR_NO_MONITOR  ((esp_err_t)(DEYE_ERR_BASE + 5)) /* deye_force: the task watching the session
                                                               * (energy manager) does not run / stands still */
#define DEYE_ERR_NO_CLOCK    ((esp_err_t)(DEYE_ERR_BASE + 6)) /* deye_force: the clock is not set           */

/* German, for the operator; never NULL. Inline, so that a module which only
 * shows the text (MQTT, web, display) needs nothing of deye_ctrl.c for it. */
static inline const char *deye_ctrl_refusal_de(esp_err_t e)
{
    switch (e) {
    case DEYE_ERR_NO_BUS:       return "kein Steuerbus (RS485-Master) eingerichtet";
    case DEYE_ERR_UNDO_OWED:    return "die R\xc3\xbc" "cknahme am fr\xc3\xbcher eingestellten Ger\xc3\xa4t steht noch aus";
    case DEYE_ERR_NO_SOC:       return "kein aktueller Ladestand vom Deye";
    case DEYE_ERR_SOC_LOW:      return "Ladestand schon an der Untergrenze";
    case DEYE_ERR_NO_WRITER:    return "die Deye-Steuerung (Schreibaufgabe) l\xc3\xa4uft nicht";
    case DEYE_ERR_NO_MONITOR:   return "die \xc3\x9c" "berwachung (Energiemanager) l\xc3\xa4uft nicht";
    case DEYE_ERR_NO_CLOCK:     return "Uhrzeit noch nicht gestellt";
    case ESP_ERR_INVALID_ARG:   return "Wert au\xc3\x9f" "erhalb des Bereichs";
    case ESP_ERR_INVALID_STATE: return "Steuerung derzeit nicht m\xc3\xb6glich";
    case ESP_FAIL:              return "der Auftrag konnte nicht gespeichert werden";
    default:                    return "Deye hat nicht \xc3\xbc" "bernommen";
    }
}

/* A SoC older than this is not a measurement any more (the RTU master reads
 * the battery every few seconds), and a running discharge with a floor rides
 * out a missing SoC for this long before it ends. One definition for
 * deye_force (the session) and the writer (the same floor, watched again). */
#define DEYE_SOC_FRESH_MS  30000u
#define DEYE_SOC_LOST_S    120

/* Start the async writer task. Call once, AFTER modbus_rtu_start(). */
void        deye_ctrl_start(void);
/* False when the task could not be created (ota.c: such a firmware must not
 * be confirmed as working). */
int         deye_ctrl_started(void);

/* Current mode + power. get_user_power() = what the user set via slider/MQTT;
 * get_power() may be lower when the SLS grid guard throttles the discharge. */
deye_mode_t deye_ctrl_get_mode(void);
int         deye_ctrl_get_power(void);
int         deye_ctrl_get_user_power(void);
/* Running number and source of the order in force. */
uint32_t    deye_ctrl_get_seq(void);
deye_src_t  deye_ctrl_get_source(void);

const char *deye_ctrl_mode_name(deye_mode_t m);
const char *deye_ctrl_src_name(deye_src_t s);      /* German, for the UI */

/* What the last apply actually achieved, for the UI and the web page: a forced
 * mode whose register writes silently failed used to look identical to one that
 * worked. Every register of a mode is read back (in blocks, see deye_ctrl.c);
 * `failed` counts those that did not hold the value we wanted. */
typedef struct {
    deye_mode_t mode;
    int      power_w;        /* requested (may be throttled by the SLS guard) */
    int      user_power_w;   /* what the user asked for                     */
    uint32_t age_s;          /* since the mode was applied                  */
    uint32_t left_s;         /* until the automatic fallback (0 = Normal)   */
    uint8_t  checked;        /* registers read back on the last round       */
    uint8_t  failed;         /* of those, how many did not match            */
    /* Register writes since boot. The Deye holds its settings in EEPROM, so
     * this is a wear counter, not a statistic. Visible in /api/deye/live. */
    uint32_t writes;
    uint8_t  charge_soc;     /* SoC a forced charge stops at (99 manual) */
    /* --- who regulates, and did the inverter take it --- */
    uint8_t  src;            /* deye_src_t of the order in force            */
    uint32_t seq;            /* its running number                          */
    uint8_t  confirmed;      /* the last round for THIS order read back ok  */
    uint8_t  pending;        /* the order has not been written yet          */
    int      confirmed_w;    /* power the inverter last confirmed, -1 = none */
    uint16_t fail_reg;       /* first register that did not hold, 0 = none  */
    /* The order's number stays for the whole session; every change of its
     * set-points (retune, throttle) raises `rev`. `state` and `confirmed`
     * refer to the set-points NOW asked for, never to the ones before. */
    uint8_t  state;          /* deye_state_t                                */
    uint32_t rev;
    uint8_t  confirmed_soc;  /* target SoC read back with the confirmation, 0 = none */
    uint16_t retry_tries;    /* attempts to complete an unconfirmed forced mode */
    /* The device the intervention belongs to (RTU bus, slave id; 0xFF =
     * unknown). target_moved: Normal is owed to a device that is no longer
     * the configured control target -- nothing is sent on our own until the
     * setting is put back or a person orders Normal. */
    uint8_t  target_moved, tgt_bus, tgt_slave;
    /* --- Normal is owed: asked for, but the inverter has not confirmed it.
     * Kept in NVS (the stored forced mode) until it does, retried on its own. */
    uint8_t  owed;
    uint8_t  owed_mode;      /* the forced mode that may still be in force  */
    uint16_t owed_tries;
    uint32_t owed_s;         /* for how long                                */
    uint32_t retry_in_s;     /* next attempt                                */
    /* --- Normal was asked for, but is NOT being written (F02) ---
     * Every Normal belongs to ONE device: the one of the forced mode it takes
     * back, or -- with nothing of ours in any inverter -- the control target
     * at the moment it was given. Given without a target it only ends the
     * local request; a target that has gone or changed since is not written
     * to either. unchecked != 0 (deye_unchk_t) says so and why: what the
     * inverter holds is then UNKNOWN, not "Normal". Only a new Normal by hand
     * goes to the device configured then. */
    uint8_t  unchecked;
    uint8_t  nb_bus, nb_slave;   /* the device Normal may be written to (0xFF = none) */
    /* --- the discharge floor and the writer itself (F03) --- */
    uint8_t  floor_soc;      /* SoC at which the forced discharge in force
                              * ends, watched by the writer (0 = none)      */
    uint8_t  writer_ok;      /* the writer task runs and came round lately;
                              * 0: new forced orders are refused            */
    uint32_t end_seq;        /* the last order the writer ended ON ITS OWN  */
    uint8_t  end_why;        /* ... and why (deye_end_t)                    */
} deye_ctrl_status_t;
void        deye_ctrl_get_status(deye_ctrl_status_t *out);
typedef enum {
    DEYE_ST_NONE = 0,        /* nothing ordered since boot                  */
    DEYE_ST_WAITING,         /* queued, the writer has not started          */
    DEYE_ST_WRITING,         /* on the bus right now                        */
    DEYE_ST_CONFIRMED,       /* every register read back as asked           */
    DEYE_ST_FAILED,          /* not confirmed (fail_reg); retried           */
    DEYE_ST_UNCHECKED,       /* Normal asked for but not written: there is
                              * no device it may go to (status.unchecked)   */
} deye_state_t;

/* Why a Normal is not written (deye_ctrl_status_t.unchecked). */
typedef enum {
    DEYE_UNCHK_NONE = 0,
    DEYE_UNCHK_NO_BUS,       /* given without a control target (no RTU master) */
    DEYE_UNCHK_GONE,         /* the target it was given for is gone (no master now) */
    DEYE_UNCHK_OTHER,        /* the control target is another device now       */
    DEYE_UNCHK_MOVED,        /* owed to the device of an earlier forced mode
                              * (target_moved)                                 */
} deye_unchk_t;
/* German, for the UI; "" for DEYE_UNCHK_NONE. */
static inline const char *deye_ctrl_unchecked_de(uint8_t why)
{
    switch (why) {
    case DEYE_UNCHK_NO_BUS: return "Normal wurde ohne Steuerbus gegeben und NICHT geschrieben \xe2\x80\x93 "
                                   "Zustand des Wechselrichters ungepr\xc3\xbc" "ft";
    case DEYE_UNCHK_GONE:   return "Normal wird nicht geschrieben: der Steuerbus, f\xc3\xbcr den es gegeben wurde, "
                                   "ist nicht mehr eingerichtet \xe2\x80\x93 Zustand des Wechselrichters ungepr\xc3\xbc" "ft";
    case DEYE_UNCHK_OTHER:  return "Normal wird nicht geschrieben: das Steuerziel ist jetzt ein anderes Ger\xc3\xa4t "
                                   "\xe2\x80\x93 Zustand des Wechselrichters ungepr\xc3\xbc" "ft";
    case DEYE_UNCHK_MOVED:  return "die R\xc3\xbc" "cknahme geh\xc3\xb6rt zu einem fr\xc3\xbcher eingestellten Ger\xc3\xa4t";
    default:                return "";
    }
}

/* Why the writer ended a forced mode on its own (deye_ctrl_end_reason). */
typedef enum {
    DEYE_END_NONE = 0,       /* it did not (someone gave another order)     */
    DEYE_END_TIME,           /* the order's time limit                      */
    DEYE_END_FLOOR,          /* discharge: the SoC reached the floor        */
    DEYE_END_SOC_LOST,       /* discharge: no valid SoC for DEYE_SOC_LOST_S */
} deye_end_t;

/* Apply a battery mode (user action: sets both user setpoint and applied
 * power). Without a source it counts as the display's.
 *
 * A forced mode is refused -- nothing stored, no order placed -- with
 *   ESP_FAIL             its marker cannot be stored (the marker is what lets
 *                        a restart undo it);
 *   DEYE_ERR_NO_BUS      there is no RTU master bus and so no device to send
 *                        it to (it used to wait for one and start there);
 *   DEYE_ERR_UNDO_OWED   Normal is still owed to another device;
 *   DEYE_ERR_NO_WRITER   the writer task was never created or has not come
 *                        round for two minutes (F03): nobody would write the
 *                        order, end it at its time limit or watch its floor.
 * Normal itself is always accepted -- stopping must work in every state --
 * and is written to ONE device only (deye_ctrl_status_t.unchecked). Normal
 * never clears the marker by itself -- the writer task does, once the
 * inverter has confirmed Normal. */
esp_err_t deye_ctrl_apply(deye_mode_t mode, int power_w);
/* The same with its source; *seq (may be NULL) receives the order's number. */
esp_err_t deye_ctrl_apply_from(deye_src_t src, deye_mode_t mode, int power_w, uint32_t *seq);

/* For the energy manager and the web page's forced mode: a forced charge stops
 * at target_soc (written into the inverter's time-of-use SoC registers, so it
 * holds even without us), and the mode may last limit_s (<= DEYE_AUTO_MAX_S)
 * instead of the 2 h of a manual one. Power floor as for the sweep. */
esp_err_t   deye_ctrl_apply_auto_from(deye_src_t src, deye_mode_t mode, int power_w, int target_soc,
                                      uint32_t limit_s, uint32_t *seq);

/* What an accepted order was bound to. Handed to the caller's `placed` hook. */
typedef struct {
    uint32_t seq;            /* the order's number                           */
    uint8_t  bus, slave;     /* the device it is locked to                   */
    bool     soc_checked;    /* a floor was asked for: soc / soc_age_ms are
                              * the measurement it was checked against       */
    float    soc;
    uint32_t soc_age_ms;
} deye_placed_t;
typedef void (*deye_placed_fn)(const deye_placed_t *p, void *arg);

/* A timed order with everything that belongs to it, accepted in ONE step
 * (F05). floor_soc (1..100, 0 = none) only counts for a forced DISCHARGE: the
 * SoC at which it ends. The inverter has no register for that, so
 *  - the order is only accepted with a SoC that is fresh (DEYE_SOC_FRESH_MS),
 *    a percentage and ABOVE the floor -- read after the control target has
 *    been picked and locked, so it is the SoC of the device the order goes to
 *    (modbus_rtu forgets the SoC when the control bus is reconfigured, and
 *    refuses to move a locked target): DEYE_ERR_NO_SOC / DEYE_ERR_SOC_LOW;
 *  - the order carries its floor, and the writer task ends it -- Normal,
 *    logged -- when the SoC reaches the floor or no valid SoC has been seen
 *    for DEYE_SOC_LOST_S (F03). That holds without any other task.
 * `placed` (may be NULL) is called once for an accepted order, in the step
 * that places it and BEFORE any other order can be placed (under the placing
 * lock): whoever keeps a session around the order takes it over there, and
 * two sources can no longer leave one watching another's order. It must be
 * short and must not call back into deye_ctrl_apply*() / _release(). */
esp_err_t   deye_ctrl_apply_timed(deye_src_t src, deye_mode_t mode, int power_w, int target_soc, int floor_soc,
                                  uint32_t limit_s, deye_placed_fn placed, void *arg, uint32_t *seq);
/* Did the writer end order `seq` on its own, and why (deye_end_t)?
 * DEYE_END_NONE for any other order and for 0. */
uint8_t     deye_ctrl_end_reason(uint32_t seq);

/* deye_ctrl_apply() for the efficiency sweep: the same, but the power may go
 * down to DEYE_POWER_FLOOR. */
esp_err_t   deye_ctrl_apply_sweep(deye_mode_t mode, int power_w);
/* The same, returning the order's number: the sweep recognises its own step
 * by it -- a person taking over the same step at the same watts is someone
 * else's order. */
esp_err_t   deye_ctrl_apply_sweep_seq(deye_mode_t mode, int power_w, uint32_t *seq);

/* Back to Normal -- but only if order `seq` is still the one in force. An
 * expired session can so end itself and nothing else.
 * ESP_ERR_INVALID_STATE when someone else has given an order since.
 * A release is never "a person saying Normal", whatever its source: it does
 * not send an owed Normal to another device than the one it belongs to (only
 * deye_ctrl_apply*() with Normal from display, MQTT or web does that). */
esp_err_t   deye_ctrl_release(uint32_t seq, deye_src_t src);

/* Change the power of the forced mode in force without rewriting the mode:
 * register 143 alone when discharging, 126/128 when charging. Sets the user
 * setpoint like an apply, but does NOT restart the 2-hour clock -- a sequence
 * of retunes (eff_sweep) must not be able to stretch a forced mode forever.
 * Clamped to DEYE_POWER_FLOOR..MAX. ESP_ERR_INVALID_STATE in Normal. */
esp_err_t   deye_ctrl_retune(int power_w);
/* The same for a running forced CHARGE with its target SoC: the plan changes
 * power or target inside one block. Neither the clock nor the order number
 * changes. ESP_ERR_INVALID_STATE unless a forced charge is in force. */
esp_err_t   deye_ctrl_retune_charge(int power_w, int target_soc);
/* The same, but only for order `seq`: the number is compared in the same
 * step that changes the set-points. ESP_ERR_INVALID_STATE, nothing changed,
 * when another order is in force by now (or it is no forced charge) -- the
 * energy manager's retune can so never land on a charge someone else started
 * after it last looked. A retune the inverter does not confirm is retried by
 * the writer on its 10-s tick for as long as this order and these values
 * stand; only the registers that still differ are written. */
esp_err_t   deye_ctrl_retune_charge_seq(uint32_t seq, int power_w, int target_soc);
/* Requested versus confirmed power of the forced mode in force (D4).
 * Returns true when the power asked for NOW (deye_ctrl_get_power) has been
 * read back from the inverter; false while that is still to come, has failed,
 * or in Normal. *w = the power last read back for this order (-1 = none yet),
 * *age_ms = since that read-back (UINT32_MAX = none). Either may be NULL.
 * With false and *w >= 0 the inverter is, as far as anyone knows, still at
 * *w and not at the requested value. */
bool        deye_ctrl_get_power_confirmed(int *w, uint32_t *age_ms);
/* Only the power preset for the NEXT forced mode (DEYE_POWER_MIN..MAX); no
 * register is written and no clock restarted. */
esp_err_t   deye_ctrl_set_preset(int power_w);

/* Everything the SLS export guard needs to know about the order in force,
 * read in ONE step (F08): which order, which version of its set-points, what
 * is requested, what the user wants, what the inverter has read back. Read
 * one by one, a new order could slip in between the values. */
typedef struct {
    deye_mode_t mode;
    uint32_t    seq, rev;        /* the order and the version of its set-points */
    int         power_w;         /* requested now (may be throttled)             */
    int         user_power_w;    /* what the user asked for                      */
    bool        confirmed;       /* power_w has been read back (as
                                  * deye_ctrl_get_power_confirmed)               */
    int         confirmed_w;     /* power last read back for this order, -1 = none */
    uint32_t    conf_age_ms;     /* since that read-back, UINT32_MAX = none      */
} deye_power_snap_t;
void        deye_ctrl_power_snapshot(deye_power_snap_t *out);

/* Throttle the discharge power -- or, since 2026-12-24, the power of a
 * forced CHARGE (SLS import guard; written as the charge values, floor
 * DEYE_POWER_FLOOR) -- without changing the user setpoint.
 * Called exclusively by the SLS guards in modbus_tcp.c.
 * Writes the sell-power register ALONE -- the work mode is already what it
 * should be, and register 142 lives in the inverter's EEPROM like 143 does.
 * A mode change requested in parallel still wins and writes both. A throttle
 * the inverter did not confirm is retried on the writer's 10-s tick.
 *
 * seq / rev name the order and the version of its set-points the correction
 * was computed FOR (deye_ctrl_power_snapshot). It is taken only while both
 * still stand -- compared in the step that changes the power -- and is cut
 * to the user's wish of that moment. A correction worked out from 10 kW can
 * so never land on a 2-kW discharge ordered in between, be it a new order
 * (another seq, also for the same mode) or a retune (another rev).
 * ESP_ERR_INVALID_STATE, nothing changed, otherwise. */
esp_err_t deye_ctrl_set_throttled(uint32_t seq, uint32_t rev, int power_w);

/* The power a charge from the grid may START with (and be renewed or retuned
 * to): fn gets the wish and returns what the grid connection has free now.
 * NULL (the default): the wish. Called outside the placing lock. */
void deye_ctrl_set_charge_cap(int (*fn)(int user_w));

/* Read-only comparison "what is in the inverter now" against "what Normal
 * will write" (the profile that applies NOW -- the operator's own one when
 * its binding matches, else the fixed one: 142, 143, 126-128, 166-177).
 * Blocks on the RTU bus for up to a few seconds; writes nothing. Returns the
 * number of rows (DEYE_NORMAL_ROWS), or -1 when the registers could not be
 * read. `known` is 0 for a row whose register did not answer. */
typedef struct {
    uint16_t reg;
    uint16_t have;       /* value in the inverter now                  */
    uint16_t normal;     /* value after a return to Normal             */
    uint8_t  known;
} deye_normal_row_t;
#define DEYE_NORMAL_ROWS 17
int         deye_ctrl_normal_preview(deye_normal_row_t *rows, int max);
/* The same; *why (may be NULL) receives which profile the column `normal`
 * shows and why (deye_nprof_why_t). */
int         deye_ctrl_normal_preview_why(deye_normal_row_t *rows, int max, uint8_t *why);

/* ------------------- the operator's own Normal profile -------------------
 * "Normal" writes a fixed profile unless the operator has taken over the 17
 * registers of ONE inverter: bound to the control target (RTU bus, slave id)
 * and, where the inverter answers registers 3-7, its serial number. It can
 * only be created from a complete read of the device while nothing of ours
 * is in it (no forced mode, no Normal owed, target not moved), and is stored
 * only when the operator confirms exactly that read (token).
 *
 * Value order everywhere: 142, 143, 126, 127, 128, 166..171, 172..177 (the
 * rows of the preview). Accepted ranges, the whole profile is refused when
 * one register is outside:
 *   142      2 only (Zero Export to CT -- the one work mode this firmware
 *            knows as normal operation; a profile can never hold a forcing mode)
 *   143      0..20000 W        126  0..20000 W      127  0..100
 *   128      0..400 A          166-171  5..100 %
 *   172-177  0 or 1 in the device; ALWAYS stored as 0 -- a profile never
 *            switches grid charging on. */
#define DEYE_NPROF_SN_LEN 10
typedef struct {
    uint8_t  bus, slave;                    /* the binding                     */
    char     sn[DEYE_NPROF_SN_LEN + 1];     /* "" = serial was not readable    */
    uint16_t val[DEYE_NORMAL_ROWS];
} deye_nprof_t;

/* Which profile a Normal takes, and why. */
typedef enum {
    DEYE_NP_NONE = 0,        /* fixed: no own profile stored                  */
    DEYE_NP_PERSONAL,        /* the own profile                               */
    DEYE_NP_BINDING,         /* fixed: stored for another bus / slave id      */
    DEYE_NP_DEGRADED,        /* fixed: settings store in its recovery state   */
    DEYE_NP_SERIAL,          /* fixed: the device answers another serial      */
    DEYE_NP_SERIAL_UNREAD,   /* fixed: serial stored, but not readable now    */
    DEYE_NP_UNKNOWN,         /* fixed: stored record of an unknown version or
                              * with a value outside its range (left in NVS)  */
} deye_nprof_why_t;
const char *deye_ctrl_nprof_why_de(uint8_t why);       /* German, for the UI */

typedef enum {
    DEYE_NPE_OK = 0,
    DEYE_NPE_DEGRADED,       /* settings store unreadable                     */
    DEYE_NPE_NO_BUS,         /* no RTU master, no control target              */
    DEYE_NPE_FORCED,         /* a forced mode is in force                     */
    DEYE_NPE_OWED,           /* Normal is owed                                */
    DEYE_NPE_MOVED,          /* Normal is owed to another device              */
    DEYE_NPE_PENDING,        /* Normal ordered, not yet confirmed             */
    DEYE_NPE_READ,           /* a register did not answer                     */
    DEYE_NPE_RANGE,          /* a value is outside its range                  */
    DEYE_NPE_CHANGED,        /* an order arrived while reading / since        */
    DEYE_NPE_TOKEN,          /* not the read that was shown (or none)         */
    DEYE_NPE_STALE,          /* that read is too old                          */
    DEYE_NPE_STORE,          /* NVS write failed                              */
    DEYE_NPE_BINDING,        /* import: belongs to another control target     */
} deye_nprof_err_t;
const char *deye_ctrl_nprof_err_de(int err);           /* German, for the UI */

typedef struct {
    uint8_t      stored;     /* an own profile exists                         */
    uint8_t      why;        /* deye_nprof_why_t by binding and store; the
                              * serial is compared at the Normal itself       */
    deye_nprof_t prof;       /* valid when stored                             */
    int          cur_bus;    /* the control target now (-1 = none)            */
    uint8_t      cur_slave;
    uint8_t      last_valid; /* a Normal round ran since boot                 */
    uint8_t      last_why;   /* what that round wrote (deye_nprof_why_t)      */
    uint16_t     reg[DEYE_NORMAL_ROWS], fixed[DEYE_NORMAL_ROWS];
} deye_nprof_status_t;
void        deye_ctrl_nprof_status(deye_nprof_status_t *out);

typedef enum {
    DEYE_NPV_OK = 0,
    DEYE_NPV_UNREAD,         /* register did not answer                       */
    DEYE_NPV_RANGE,          /* outside lo..hi: the profile is refused        */
    DEYE_NPV_FORCED_OFF,     /* grid charge is on in the device, stored as 0  */
} deye_nprof_verdict_t;
typedef struct {
    uint16_t reg, have, store, fixed, lo, hi;
    uint8_t  known, verdict;
} deye_nprof_row_t;
typedef struct {
    deye_nprof_row_t row[DEYE_NORMAL_ROWS];
    uint8_t  n;              /* rows filled (0 when the read did not start)   */
    uint8_t  bus, slave;
    char     sn[DEYE_NPROF_SN_LEN + 1];
    uint32_t token;          /* != 0 only for a read that may be saved        */
} deye_nprof_read_t;
#define DEYE_NPROF_TOKEN_MAX_S 600
/* Read the 17 registers (and the serial) from the device. Stores NOTHING;
 * a read with every verdict OK / FORCED_OFF is kept in RAM as the candidate
 * that deye_ctrl_nprof_save(token) may store within DEYE_NPROF_TOKEN_MAX_S.
 * Blocks on the RTU bus. Returns a deye_nprof_err_t. */
int         deye_ctrl_nprof_read(deye_nprof_read_t *out);
/* Store the candidate of exactly that read. Refused (nothing stored) when the
 * token is another one, the read is too old, any order was placed since, or
 * the state no longer allows a take-over. Returns a deye_nprof_err_t. */
int         deye_ctrl_nprof_save(uint32_t token);
/* Back to the fixed profile. Allowed at any time, also during a forced mode
 * (takes effect at the next Normal round). Returns a deye_nprof_err_t. */
int         deye_ctrl_nprof_delete(void);
/* For the settings backup: the stored profile WITH its binding (false = none),
 * and its way back. */
bool        deye_ctrl_nprof_export(deye_nprof_t *out);
/* The control target a restored profile is judged against: the one the RTU
 * configuration IN NVS names, i.e. the target after the next restart. That is
 * the running target, except after a settings import -- it stores the
 * backup's RTU record for the restart and leaves the running configuration
 * alone (config_web.c), and the profile in the same backup belongs to the
 * device that record names (F17: compared with the running target, the
 * profile of a backup for inverter B was skipped when restored on A, on the
 * very device that controls B after the restart).
 * *bus = -1 / *slave = 0: no enabled master is stored. *pending (may be NULL):
 * that target is not the running one, only a restart brings it. */
void        deye_ctrl_nprof_import_target(int *bus, uint8_t *slave, bool *pending);
/* Store a profile from a backup -- only when its values are in range and its
 * binding is the control target (tgt_bus, tgt_slave) the caller names: the
 * settings import passes deye_ctrl_nprof_import_target(), asked AFTER it has
 * written the RTU record of the same file. DEYE_NPE_BINDING / _RANGE
 * otherwise, nothing stored and a profile already stored stays as it is.
 * Storing is not applying: every Normal still compares the binding with the
 * target running then, and the serial number with the device (np_pick).
 * `check` asks the same without storing. Returns a deye_nprof_err_t. */
int         deye_ctrl_nprof_import(const deye_nprof_t *in, int tgt_bus, uint8_t tgt_slave, bool check);

#ifdef __cplusplus
}
#endif
