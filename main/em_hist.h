#pragma once

/* What actually happened, per quarter hour: the Deye's SoC at the end of the
 * slot, the BYD's, the mean powers, the price, and what the energy manager
 * had planned (and whether it carried it out). The page draws it in the past
 * part of "Preise & Plan" -- the plan itself always starts at the current
 * quarter hour, so without this record the morning's SoC curve and the
 * charge blocks already served were gone from the chart.
 *
 * Record layout: the 32 bytes are full, so what was added later lives in
 * bits older firmware always wrote as zero -- flags bits 2..3 (confirmation)
 * and 4..7 (source of the order), the upper six bits of the mode byte (time
 * covered by measurements). Older records therefore read as "not recorded",
 * never as wrong values, and the version byte did not have to change.
 *
 * What no longer fits at all -- the BYD order, the time measured PER
 * quantity, grid import and export kept apart -- goes into a second record
 * per quarter hour in an area of its own (em_side.h), found by the slot's
 * time. The main record does not change for it, so an older firmware reads
 * exactly what it always read; slots from before the second record existed
 * (or written while an older firmware ran) read `side` = false.
 *
 * The two records are written one after the other, and the same slot time
 * can be recorded twice (clock set back). So the second record names the
 * main record it was written with (the low 16 bits of its write order) and
 * is only read together with THAT one: a main record whose own second record
 * never made it to flash reads `side` = false, not the second record of the
 * earlier writing.
 *
 * Time: a sample stands for the time from its own timestamp to the next
 * tick's (see EH_COV_GAP_S) -- powers, energies and the votes on plan and
 * orders are all weighted with those seconds, and a stretch that crosses the
 * quarter-hour boundary is split between the two slots. A tick with the same
 * timestamp as the one before is the same instant seen again and adds no
 * time: the manager is also woken on request, and a quarter hour must not
 * gain energy from that.
 *
 * Storage: an append-only ring of 32-byte records in a 1 MB flash area of
 * its own (label "emhist", data subtype 0x41, at 0xB00000; registered at
 * runtime on devices that only ever got OTA, like load_hist). One record per
 * quarter hour, written when the slot ends: ~340 days fit, a 4 kB sector is
 * erased every ~32 h. Nothing is kept in RAM across a restart -- the slot
 * running at the time is lost, every slot before it is in flash.
 *
 * The energy manager task calls em_hist_tick() every ~10 s; the web server
 * reads with em_hist_range(). One lock around both. */

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define EH_ACT_NONE   0xFF      /* no plan for that slot                     */

#define EH_F_ACTING   0x01      /* the PLAN was active (AUTO, not paused) for
                                 * most of the slot. Not "carried out": an
                                 * order the Deye refused sets it too -- see
                                 * src/conf below for what was in force.     */
#define EH_F_PAUSED   0x02      /* the user had taken over                   */

/* Recorded since the record learnt them; older records read back as 0.
 * The source of the Deye order in force (most of the slot) ...             */
#define EH_SRC_UNKNOWN   0      /* not recorded (older record)               */
#define EH_SRC_NONE      1      /* nobody: plain normal operation            */
#define EH_SRC_DISPLAY   2
#define EH_SRC_MQTT      3
#define EH_SRC_WEB       4
#define EH_SRC_THRESHOLD 5      /* charge below X ct                         */
#define EH_SRC_PLAN      6
#define EH_SRC_SWEEP     7
#define EH_SRC_SYSTEM    8      /* time limit, restart undo                  */
#define EH_SRC_MAX       15
/* The values above are deye_ctrl.h's DEYE_SRC_* plus one. */
#define EH_SRC_OF_DEYE(src) ((uint8_t)((src) + 1))
/* ... and whether the inverter confirmed it.                                */
#define EH_CONF_UNKNOWN  0      /* not recorded                              */
#define EH_CONF_OK       1      /* registers read back as ordered            */
#define EH_CONF_PENDING  2      /* being written / not confirmed yet         */
#define EH_CONF_FAILED   3      /* refused, or the write failed              */

/* How long a sample stands for (whole seconds of unix time):
 *   - from its own timestamp to the next tick's, when that is at most
 *     EH_COV_GAP_S later;
 *   - EH_COV_TICK_S when the next tick comes later than that (a stalled task,
 *     a restart of the feeds, the clock set forward): a silence is a gap, not
 *     a measurement;
 *   - nothing when the next tick has the SAME timestamp (the two are one
 *     sample: the later values replace the earlier ones) or an EARLIER one
 *     (clock set back -- how long it stood is not known);
 *   - nothing for the last sample before a restart: it never sees a next
 *     tick, and the running quarter hour is lost with the restart anyway.
 * The first sample after a start so needs no rule of its own: nothing is
 * counted before it, and it counts like every other one once the second tick
 * arrives. A slot never holds more than its 900 seconds.
 * Seconds count as covered (cov_s) when grid, PV and house power were all
 * known in the sample, as a quantity's own (cov_q) when that one was. */
#define EH_COV_TICK_S    10
#define EH_COV_GAP_S     60

/* The BYD (Fronius storage) order, in the second record. Who asked ...      */
#define EH_BSRC_UNKNOWN   0     /* not recorded                              */
#define EH_BSRC_NONE      1     /* nobody: the Fronius runs on its own       */
#define EH_BSRC_PLAN      2     /* energy manager, plan                      */
#define EH_BSRC_THRESHOLD 3     /* energy manager, charge below X ct         */
#define EH_BSRC_WEB       4
#define EH_BSRC_MQTT      5
#define EH_BSRC_DISPLAY   6
#define EH_BSRC_LOCK      7     /* the operator's discharge lock (bat_lock)  */
#define EH_BSRC_SYSTEM    8     /* taking our own settings back              */
#define EH_BSRC_OTHER     9     /* a forced mode without a named source      */
#define EH_BSRC_MAX       15
/* ... for what (confirmation: EH_CONF_* as for the Deye) ...               */
#define EH_BKIND_NONE      0
#define EH_BKIND_BLOCK     1    /* discharge blocked                         */
#define EH_BKIND_CHARGE    2    /* forced charge                             */
#define EH_BKIND_DISCHARGE 3    /* forced discharge                          */

/* The quantities with a measured time of their own (eh_slot_t.cov_q). */
#define EH_Q_GRID   0
#define EH_Q_PV     1
#define EH_Q_HOUSE  2
#define EH_Q_BAT    3           /* the Deye's battery power                  */
#define EH_Q_N      4

/* One tick's view, from the energy manager. NAN = unknown. */
typedef struct {
    float   deye_soc, byd_soc;      /* %                                     */
    float   deye_bat_w;             /* Deye battery, + = discharging         */
    float   grid_w;                 /* + = import                            */
    float   pv_w, house_w;
    float   price_ct;               /* end price valid AT THIS SAMPLE'S TIME,
                                     * NAN = none known for it. Never the price
                                     * of an earlier time: a quarter hour whose
                                     * samples all say NAN is stored unpriced. */
    uint8_t act;                    /* EM_ACT_* planned now, EH_ACT_NONE     */
    uint8_t mode;                   /* EM_MODE_*                             */
    bool    acting, paused;
} eh_sample_t;

/* A stored quarter hour. valid = false: nothing recorded for it. */
typedef struct {
    bool    valid;
    uint8_t act, mode, flags;
    float   deye_soc, byd_soc;      /* at the end of the slot, NAN unknown   */
    float   deye_bat_w, grid_w, pv_w, house_w;   /* means over each one's own
                                                  * measured time, NAN unknown */
    float   price_ct;               /* NAN: no price was known for this slot */
    /* Newer records only (0 / false on older ones): */
    uint8_t  src, conf;             /* EH_SRC_*, EH_CONF_*                   */
    bool     cov_known;             /* cov_s is recorded                     */
    uint16_t cov_s;                 /* seconds of the 900 in which grid, PV
                                     * and house were all measured (15 s steps) */
    /* From the second record (em_side.h); side = false: there is none for
     * this slot, everything below is "not recorded" (0 / NAN). */
    bool     side;
    uint8_t  byd_src, byd_conf, byd_kind;   /* EH_BSRC_*, EH_CONF_*, EH_BKIND_* */
    uint16_t cov_q[EH_Q_N];         /* seconds each quantity was measured
                                     * (15 s steps), by EH_Q_*               */
    uint16_t rec_id;                /* the main record's write order, low 16
                                     * bits: what its second record must name
                                     * to be read with it. Internal.         */
    /* Energy in Wh, integrated tick by tick -- so a quarter hour of 2 kW in
     * and then 2 kW out is 250 Wh each way, not a mean of nothing. NAN = not
     * measured at all.
     *   imp/exp    the grid over ITS OWN measured time (cov_q[EH_Q_GRID])
     *   jimp/jexp  the grid over the time grid, PV and house were ALL
     *              measured (cov_s), and over that same time
     *   def/sur    house minus PV where positive / where negative: what a
     *              house without batteries would have bought / fed in.      */
    float    imp_wh, exp_wh, jimp_wh, jexp_wh, def_wh, sur_wh;
} eh_slot_t;

/* Find or register the flash area and the newest record. */
esp_err_t em_hist_init(void);

/* Feed one sample at unix time `now`. It closes the stretch of time the
 * sample before stood for (rules at EH_COV_GAP_S) and waits for the next tick
 * itself. When `now` lies in a new quarter hour the previous one is written.
 * Calling it again with the same `now` adds no time and no energy. s = NULL:
 * nothing is known from `now` on (the sample before still counts up to it). */
void em_hist_tick(int64_t now, const eh_sample_t *s);

/* The Deye order in force right now and its confirmation (EH_SRC_*,
 * EH_CONF_*), from the energy manager before em_hist_tick(). Stays until set
 * again; never called: recorded as unknown. Out-of-range values count as
 * unknown. */
void em_hist_set_order(uint8_t src, uint8_t conf);

/* The same for the BYD: who asked (EH_BSRC_*), whether the Fronius confirmed
 * it (EH_CONF_*) and what (EH_BKIND_*) -- see em_byd_order.h for how the
 * energy manager derives the three. Never called: not recorded. */
void em_hist_set_byd_order(uint8_t src, uint8_t conf, uint8_t kind);

/* The quarter hours t0, t0 + 900, ... (n of them, t0 rounded down). Returns
 * how many were found. Any stored range can be asked for, however old: a
 * per-sector time index (built by the start scan) leads to the sectors that
 * hold it, so a read costs one 4 kB flash read per 128 slots. Slots nothing
 * was recorded for come back with valid = false; of a slot recorded twice
 * (clock set back) the later writing counts. */
int em_hist_range(int64_t t0, int n, eh_slot_t *out);

/* Records stored, and the oldest slot's start (0 = none). */
int em_hist_count(int64_t *oldest);

#ifdef __cplusplus
}
#endif
