#pragma once

/* The operator's forced charge/discharge of the Deye battery from the web
 * page (or Home Assistant): power, a time, and a SoC at which it ends --
 * like the BYD's (fronius_storage_force).
 *
 * Runs through deye_ctrl_apply_timed(): the inverter itself falls back to
 * Normal when the time is up (deye_ctrl), and a forced CHARGE also has its
 * target SoC in the inverter's time-of-use registers. A forced DISCHARGE has
 * no such register: this module watches the SoC and ends it -- and the
 * writer (deye_ctrl) watches the same floor, carried in the order.
 *
 * Someone else changing the Deye in between (the display, the MQTT mode
 * select, the efficiency sweep) ends the session here without a write -- the
 * newer wish wins. Not kept over a restart: deye_ctrl undoes a forced mode it
 * finds in the inverter after a boot. The energy manager keeps out while a
 * forced mode is in force that is not its own. */

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "deye_ctrl.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { DEYE_FORCE_OFF = 0, DEYE_FORCE_CHARGE = 1, DEYE_FORCE_DISCHARGE = 2 } deye_force_mode_t;

#define DEYE_FORCE_MIN_W    250
#define DEYE_FORCE_MAX_MIN  720          /* deye_ctrl's DEYE_AUTO_MAX_S */

typedef struct {
    uint8_t  mode;                       /* deye_force_mode_t, OFF = none   */
    uint16_t w;
    int64_t  until;                      /* unix                            */
    uint8_t  soc;                        /* charge: >=, discharge: <=       */
    bool     active;                     /* deye_ctrl runs it right now     */
    char     end[48];                    /* why the last one ended, German  */
    uint32_t seq;                        /* deye_ctrl's number of our order */
    int64_t  soc_seen;                   /* unix, last usable SoC           */
    uint8_t  src;                        /* deye_src_t: WEB or MQTT         */
    uint8_t  bus, slave;                 /* the device the order is locked to */
} deye_force_t;

/* A forced DISCHARGE needs a SoC it can watch (see deye_force_set). One code
 * per cause, shared with deye_ctrl (F16): "no SoC" used to be
 * ESP_ERR_NOT_FOUND like "no control bus", and the first test won. */
#define DEYE_FORCE_ERR_NO_SOC   DEYE_ERR_NO_SOC        /* no usable SoC from the Deye     */
#define DEYE_FORCE_ERR_SOC_LOW  DEYE_ERR_SOC_LOW       /* SoC already at or below the floor */
/* How long a running discharge rides out a missing SoC before it ends. */
#define DEYE_FORCE_SOC_LOST_S   DEYE_SOC_LOST_S
/* A SoC older than this is not a measurement any more (the RTU master reads
 * the battery every few seconds). */
#define DEYE_FORCE_SOC_FRESH_MS DEYE_SOC_FRESH_MS
/* The session is watched by deye_force_tick() on the energy manager's task
 * (every 10 s). A round older than this: that task stands still (F03). */
#define DEYE_FORCE_EM_STALE_S   60

/* Start (w DEYE_FORCE_MIN_W..DEYE_POWER_MAX, minutes 1..DEYE_FORCE_MAX_MIN,
 * 0 = 60; soc 10..100) or end (OFF). ESP_ERR_INVALID_ARG out of range,
 * DEYE_ERR_NO_CLOCK without a set clock, DEYE_ERR_NO_MONITOR while the
 * energy manager's task (which runs deye_force_tick) does not run or stands
 * still, DEYE_FORCE_ERR_NO_SOC / DEYE_FORCE_ERR_SOC_LOW for a discharge
 * without a usable SoC above its floor, or the error of deye_ctrl
 * (DEYE_ERR_NO_BUS, DEYE_ERR_NO_WRITER, ...; deye_ctrl_refusal_de() has the
 * text for every one). OFF is always taken.
 *
 * Order, SoC check and the session are ONE step (F05): deye_ctrl checks the
 * SoC of the device it has just locked, places the order, and this module
 * takes it over (seq, floor, end, device) before any other order can be
 * placed. The floor also travels with the order: the writer ends the
 * discharge on its own when this module's task is gone. */
esp_err_t deye_force_set(deye_force_mode_t mode, uint16_t w, uint16_t minutes, uint8_t soc, int64_t now);

/* The same with its source (DEYE_SRC_WEB or DEYE_SRC_MQTT), so "Wer regelt
 * gerade?" names where a timed order came from. */
esp_err_t deye_force_set_from(deye_src_t src, deye_force_mode_t mode, uint16_t w, uint16_t minutes, uint8_t soc,
                              int64_t now);

/* Every ~10 s from the energy manager task: SoC target, time, takeover. */
void      deye_force_tick(int64_t now);

void      deye_force_get(deye_force_t *out);

#ifdef __cplusplus
}
#endif
