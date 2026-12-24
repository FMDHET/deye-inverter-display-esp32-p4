#pragma once

/* SLS export guard -- the decision, without the I/O.
 *
 * During a forced discharge the Deye sells at the user's setpoint regardless
 * of what the house is doing, so the export can climb past what the house
 * connection fuse (SLS switch) is rated for. The guard lowers the inverter's
 * sell-power register until it fits.
 *
 * This lives apart from modbus_tcp.c on purpose. It steers an inverter that
 * hangs on the house installation, its interesting cases are "export has had
 * headroom for a minute" and "the correction is still not enough", and none
 * of that is something anyone wants to reproduce by standing in front of a
 * fuse box. As a pure function of (measurement, state, clock) it is testable
 * on the host; modbus_tcp.c keeps the reading of the meter, the mode and the
 * configuration, and calls in here for the answer.
 *
 * No floats leave this header's arithmetic beyond the measurement itself, no
 * allocation, no globals: the caller owns the state.
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Granularity of a correction. Rounding every target to a step is also the
 * dead band: a change smaller than one step cannot produce a new target, so
 * meter noise on its own never reaches the inverter's EEPROM. */
#define SLS_STEP_W           500
/* Headroom the export must have before the guard gives power back ... */
#define SLS_HYST_W          1000
/* ... and how long it must keep that headroom. */
#define SLS_RESTORE_HOLD_S    60
/* Minimum gap between two guard writes. Registers 142/143 live in the
 * inverter's EEPROM, so every correction costs a write cycle. */
#define SLS_MIN_WRITE_MS   10000
/* An excess this large ignores that gap: the protective direction must never
 * wait on a rate limit. */
#define SLS_URGENT_W        2000
/* How long a throttle step may stay unconfirmed by the inverter before the
 * guard stops waiting for it (see sls_guard_decide_fb). deye_ctrl retries an
 * unconfirmed sell power on its 10-s tick: this is one such retry plus the
 * time the bus needs. A fuse of this kind trips thermally, over minutes at
 * the overloads in question -- a quarter of a minute of waiting is affordable,
 * an open-ended wait is not. */
#define SLS_CONFIRM_WAIT_MS 15000

/* Caller-owned, zero-initialised. */
typedef struct {
    uint32_t below_ms;   /* when the export last started having headroom */
    uint32_t write_ms;   /* when the guard last wrote                    */
    bool     written;    /* ... whether it ever did                      */
    bool     unconf;     /* the requested power is waiting for its read-back */
    uint32_t unconf_ms;  /* ... since when                                */
    uint32_t seq;        /* the order (deye_ctrl seq) all of the above belongs to */
} sls_guard_state_t;

/* The state belongs to ONE order (F08). A new order -- also a second one of
 * the same mode and watts -- starts from a clean state: a wait for the old
 * order's read-back, its restore hold or its rate limit says nothing about
 * the new one. Call with the order's number before every decision. */
static inline void sls_guard_bind(sls_guard_state_t *st, uint32_t seq)
{
    if (st->seq == seq) return;
    sls_guard_state_t z = { 0 };
    z.seq = seq;
    *st = z;
}

typedef struct {
    bool  write;         /* true -> apply target_w                        */
    int   target_w;      /* new sell power (only meaningful when write)   */
    bool  urgent;        /* the rate limit was bypassed                   */
    float excess_w;      /* how far over the limit (0 when restoring)     */
    /* sls_guard_decide_fb only -- why nothing was decided this time: */
    bool  waiting;       /* the last step is not confirmed yet            */
    bool  old_sample;    /* the meter sample predates the confirmation    */
    bool  gave_up;       /* unconfirmed for too long: decided as before   */
} sls_decision_t;

/* Decide what to do with the sell power.
 *
 *   export_w      measured export (positive = feeding the grid)
 *   max_export_w  what the fuse allows
 *   applied_w     what the inverter is set to right now
 *   user_w        what the user asked for -- never exceeded, and the cap a
 *                 restore walks back up to
 *   now_ms        monotonic clock
 *   power_min_w   the inverter's lowest accepted sell power
 *
 * The correction is taken from applied_w, NOT from user_w. Measuring the error
 * against a setpoint the inverter is not currently following is what made the
 * original oscillate: it restored to user_w the moment the export fell under
 * the limit -- which it only had because of the throttle -- and it could even
 * raise the power while still over the limit (applied 9235 W, 500 W over,
 * "user_w - excess" = 9500 W). From applied_w the loop converges.
 *
 * Down is prompt, up is slow: the two directions are not equally urgent.
 * `st` is updated in place; a write is only reported when the caller should
 * actually perform it. */
static inline sls_decision_t sls_guard_decide(float export_w, float max_export_w,
                                              int applied_w, int user_w,
                                              uint32_t now_ms, int power_min_w,
                                              sls_guard_state_t *st)
{
    sls_decision_t d = { .write = false, .target_w = applied_w,
                         .urgent = false, .excess_w = 0 };
    int target = applied_w;

    if (export_w > max_export_w) {
        d.excess_w = export_w - max_export_w;
        target     = applied_w - (int)d.excess_w;
        d.urgent   = d.excess_w > SLS_URGENT_W;
        st->below_ms = 0;
    } else if (export_w < max_export_w - SLS_HYST_W && applied_w < user_w) {
        if (st->below_ms == 0) st->below_ms = now_ms;
        if ((uint32_t)(now_ms - st->below_ms) < (uint32_t)SLS_RESTORE_HOLD_S * 1000u)
            return d;
        target = applied_w + SLS_STEP_W;
    } else {
        st->below_ms = 0;    /* inside the hysteresis band: leave it alone */
        return d;
    }

    /* Round DOWN to a step -- the safe direction in both cases -- then clamp.
     * A second clamp used to sit in front of the rounding; a mutation test
     * showed it could not change any outcome. `%` truncates toward zero, so
     * rounding a target that is below the minimum lands at 500 W at most (or
     * at 0 from a negative one), and the clamp below catches every one of
     * them. The user's setpoint caps LAST, so a restore can land exactly on
     * it even when that value is not a multiple of the step. */
    target -= target % SLS_STEP_W;
    if (target < power_min_w) target = power_min_w;
    if (target > user_w)      target = user_w;
    if (target == applied_w)  return d;

    if (!d.urgent && st->written &&
        (uint32_t)(now_ms - st->write_ms) < SLS_MIN_WRITE_MS)
        return d;

    st->write_ms = now_ms;
    st->written  = true;
    st->below_ms = 0;                 /* a restore step restarts the hold */

    d.write    = true;
    d.target_w = target;
    return d;
}

/* What is known about the inverter and the meter beyond the request (D4). */
typedef struct {
    bool     confirmed;      /* the power requested NOW has been read back   */
    int      confirmed_w;    /* power last read back, < 0 = none             */
    uint32_t conf_age_ms;    /* since that read-back                         */
    uint32_t sample_age_ms;  /* age of the meter sample behind export_w      */
} sls_feedback_t;

/* The decision with the inverter's confirmation taken into account.
 *
 * sls_guard_decide() treats the requested power as applied. When a step from
 * 8 to 6 kW has not reached the inverter and the meter shows the same 2 kW
 * excess again, it asks for 4 kW: the same excess corrected twice. Three
 * things are kept apart here -- requested, read back, and when the meter
 * sample was taken:
 *
 *  - Confirmed, but the sample is OLDER than the confirmation: it shows the
 *    export from before the step. No decision on it (old_sample); the next
 *    sample is seconds away.
 *  - Confirmed and a newer sample: sls_guard_decide(), as ever.
 *  - Not confirmed: the inverter is taken to be still at the power it last
 *    read back, so the SAME excess is not corrected a second time
 *    (waiting). An excess that has GROWN past what the pending step covers
 *    is still answered at once -- measured from the confirmed power, where
 *    it was observed: target = confirmed_w - excess, written only when that
 *    is below the request. The request is never raised while waiting.
 *  - Not confirmed for SLS_CONFIRM_WAIT_MS: the wait ends and the decision is taken from the REQUESTED power again
 *    (gave_up) -- the behaviour before D4. Of the two ways out this is the
 *    one for a fuse guard: reducing from the last confirmed value could only
 *    ever ask for MORE power than stacking does, and "not confirmed" also
 *    covers a write that landed while its read-back failed -- then the
 *    excess still measured is real and needs the further step. Over-
 *    throttling costs some feed-in until the slow restore; the other error
 *    costs the fuse. */
static inline sls_decision_t sls_guard_decide_fb(float export_w, float max_export_w,
                                                 int requested_w, int user_w,
                                                 uint32_t now_ms, int power_min_w,
                                                 sls_guard_state_t *st, const sls_feedback_t *fb)
{
    sls_decision_t d = { .write = false, .target_w = requested_w };

    if (fb->confirmed) {
        st->unconf = false;
        if (fb->sample_age_ms >= fb->conf_age_ms) { d.old_sample = true; return d; }
        d = sls_guard_decide(export_w, max_export_w, requested_w, user_w, now_ms, power_min_w, st);
        /* The wait for this step's confirmation runs from the step itself. */
        if (d.write) { st->unconf = true; st->unconf_ms = now_ms; }
        return d;
    }

    if (!st->unconf) { st->unconf = true; st->unconf_ms = now_ms; }
    if ((uint32_t)(now_ms - st->unconf_ms) >= SLS_CONFIRM_WAIT_MS) {
        d = sls_guard_decide(export_w, max_export_w, requested_w, user_w, now_ms, power_min_w, st);
        d.gave_up = true;
        return d;
    }

    d.waiting = true;
    if (!(export_w > max_export_w)) return d;      /* no restore on an unconfirmed step */
    if (fb->confirmed_w < 0) return d;             /* a start still being written: nothing
                                                    * of this order is in the inverter yet */
    d.excess_w   = export_w - max_export_w;
    d.urgent     = d.excess_w > SLS_URGENT_W;
    st->below_ms = 0;
    int target = fb->confirmed_w - (int)d.excess_w;
    target -= target % SLS_STEP_W;
    if (target < power_min_w) target = power_min_w;
    if (target > user_w)      target = user_w;
    if (target >= requested_w) return d;           /* the pending step covers it */
    if (!d.urgent && st->written && (uint32_t)(now_ms - st->write_ms) < SLS_MIN_WRITE_MS)
        return d;
    st->write_ms = now_ms;
    st->written  = true;
    d.write    = true;
    d.target_w = target;
    return d;
}


/* ------------------------------------------------------------------------
 * Import side (2026-12-24): a forced CHARGE from the grid. Its own rule,
 * because what was right for the export throttled a night charge from 10 kW
 * down to 1.5 kW with 20 A left on every phase, and then crept back up at
 * 500 W a minute:
 *  - The Deye ramps for seconds after a write. Until it has, the meter still
 *    shows the old import -- the export rule stacked a second and a third
 *    step on the same excess. Here the charge that is still going away
 *    (measured above requested) is taken off the import first.
 *  - Up in ONE step to what the worst phase has room for, once there has
 *    been room for SLS_IMP_HOLD_S, the inverter has arrived at what was
 *    asked and nothing was written for SLS_IMP_MIN_WRITE_MS -- not 500 W a
 *    minute.
 * Per phase: worst_ph_w and limit_ph_w are the busiest phase's import and
 * what one phase may carry; the Deye charges on all three, so a phase over
 * by X costs 3 X of charge power. measured_w: the charge the Deye runs now
 * (W, >= 0), NAN unknown. */
#define SLS_IMP_HYST_PH_W     300    /* headroom a phase keeps after a step up  */
#define SLS_IMP_HOLD_S         30
#define SLS_IMP_SETTLE_W      600    /* "arrived": measured within this of requested */
#define SLS_IMP_MIN_WRITE_MS 5000

typedef struct {
    uint32_t write_ms;   /* when it last wrote                       */
    bool     written;
    uint32_t room_ms;    /* since when there has been room, 0 = none */
    uint32_t seq;        /* the order it belongs to                  */
} sls_imp_state_t;

static inline void sls_imp_bind(sls_imp_state_t *st, uint32_t seq)
{
    if (st->seq == seq) return;
    sls_imp_state_t z = { 0 };
    z.seq = seq;
    *st = z;
}

static inline sls_decision_t sls_import_decide(float worst_ph_w, float limit_ph_w, int requested_w, int user_w,
                                               float measured_w, uint32_t now_ms, int floor_w,
                                               sls_imp_state_t *st)
{
    sls_decision_t d = { .write = false, .target_w = requested_w };
    bool  known   = measured_w == measured_w;                  /* not NAN */
    float going   = known && measured_w > requested_w ? measured_w - requested_w : 0.0f;
    float eff     = worst_ph_w - going / 3.0f;                  /* after the ramp has ended */
    bool  recent  = st->written && (uint32_t)(now_ms - st->write_ms) < SLS_IMP_MIN_WRITE_MS;
    if (eff > limit_ph_w) {
        st->room_ms = 0;
        d.excess_w  = 3.0f * (eff - limit_ph_w);
        d.urgent    = d.excess_w > SLS_URGENT_W;
        int target  = requested_w - (int)(d.excess_w + 0.999f);
        if (target > 0) target -= target % SLS_STEP_W;
        if (target < floor_w) target = floor_w;
        if (target >= requested_w) return d;                    /* at the floor already */
        if (recent && !d.urgent) return d;
        d.write = true; d.target_w = target;
        st->write_ms = now_ms; st->written = true;
        return d;
    }
    float room = limit_ph_w - SLS_IMP_HYST_PH_W - eff;
    bool  arrived = !known || measured_w >= requested_w - SLS_IMP_SETTLE_W;
    if (requested_w >= user_w || room <= 0 || !arrived || recent) {
        if (requested_w >= user_w || room <= 0) st->room_ms = 0;
        return d;
    }
    if (!st->room_ms) st->room_ms = now_ms ? now_ms : 1;
    if ((uint32_t)(now_ms - st->room_ms) < (uint32_t)SLS_IMP_HOLD_S * 1000u) return d;
    int target = requested_w + (int)(3.0f * room);
    target -= target % SLS_STEP_W;
    if (target > user_w) target = user_w;
    if (target <= requested_w) return d;
    d.write = true; d.target_w = target;
    st->write_ms = now_ms; st->written = true; st->room_ms = 0;
    return d;
}

#ifdef __cplusplus
}
#endif
