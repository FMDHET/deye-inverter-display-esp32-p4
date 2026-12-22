#pragma once

/* "Who regulates right now?" -- one line per battery for the main screen and
 * a sentence of detail behind it, built in ONE place so the touch display,
 * the web page and the API say the same thing.
 *
 * Planbegründung, Schreibstatistik and the notice line existed; what was
 * missing is the SOURCE of the order actually in force and whether the
 * inverter confirmed it. */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { CTL_WHO_INFO = 0, CTL_WHO_WARN = 1, CTL_WHO_ERR = 2 } ctl_who_level_t;

typedef struct {
    bool    show;            /* something other than plain normal operation */
    uint8_t level;           /* ctl_who_level_t                             */
    char    line[96];        /* "Deye · Display · Entladen bis 18:30"       */
    char    detail[280];     /* what was asked, confirmed and measured      */
} ctl_who_t;

void ctl_who_deye(ctl_who_t *out);
void ctl_who_byd(ctl_who_t *out);
/* Does the Deye battery do what the confirmed order says? Fed by
 * ctl_who_effect_tick() (every ~10 s, energy manager task). */
typedef enum {
    CTL_FX_NONE = 0,       /* Normal, or nothing confirmed                 */
    CTL_FX_SETTLING,       /* within the settle time after a change        */
    CTL_FX_UNKNOWN,        /* no fresh measurement: effect unknown         */
    CTL_FX_OK,
    CTL_FX_WRONG,          /* the battery runs in the opposite direction   */
} ctl_fx_t;
void    ctl_who_effect_tick(void);
/* since_s: for how long it has been wrong; w: last battery power, + = discharge. */
uint8_t ctl_who_effect(uint32_t *since_s, float *w);
/* The same for the BYD (fed by the same tick): its confirmed forced charge
 * or discharge, or our discharge block in force, against the battery power
 * of the regular poll (+ = discharge). CTL_FX_UNKNOWN without a fresh value.
 * since_s / w as above. */
uint8_t ctl_who_effect_byd(uint32_t *since_s, float *w);

/* The automation as a whole: off but a price rule active, paused, ... */
void ctl_who_auto(ctl_who_t *out);

/* ---- the facts behind a battery's line, side by side -------------------
 * For the web page ("Wer regelt gerade?") and /api/em/who: which device the
 * orders go to, the last VALID state of charge and how old it is, what is
 * requested against what the inverter confirmed, and why an undo is still
 * open. Several of the review's cases (a moved target, a swapped Fronius, a
 * SoC register that reads nonsense) look alike on the one-line summary and
 * apart here. Not for the touch display's line (ctl_who_t.line stays short)
 * and kept out of ctl_who_t so the display's static copies do not grow. */
typedef enum {
    CTL_UNDO_NONE = 0,
    CTL_UNDO_DEYE_OWED,       /* Normal asked for, not confirmed yet; retried       */
    CTL_UNDO_DEYE_MOVED,      /* Normal owed to a device that is no longer the
                               * control target: nothing is sent on our own        */
    CTL_UNDO_DEYE_UNCHECKED,  /* Normal given but not written (no / other target) */
    CTL_UNDO_STORE,           /* settings store unreadable: whether anything of
                               * ours is still in the inverter is unknown          */
    CTL_UNDO_BYD_DUE,         /* restore owed, not confirmed yet (or unreachable)  */
    CTL_UNDO_BYD_FAILED,      /* the last restore attempt failed; retried          */
    CTL_UNDO_BYD_DEV,         /* the device with our settings left the list        */
    CTL_UNDO_BYD_SWAPPED,     /* another inverter answers at that address (other
                               * serial number): nothing is written, the operator
                               * decides                                           */
} ctl_undo_t;

/* What is requested / confirmed (req, conf). */
#define CTL_REQ_NONE      0
#define CTL_REQ_CHARGE    1
#define CTL_REQ_DISCHARGE 2
#define CTL_REQ_BLOCK     3   /* BYD: discharge block (no power of its own)       */

typedef struct {
    char     dev[128];        /* the device the orders go to, German             */
    float    soc_pct;         /* last valid SoC (0..100), NAN = none since start  */
    uint32_t soc_age_s;       /* its age, UINT32_MAX = none                       */
    uint8_t  req;             /* CTL_REQ_*: requested now                          */
    int32_t  req_w;           /* its power, 0 = none                               */
    uint8_t  conf;            /* CTL_REQ_*: last confirmed by read-back            */
    int32_t  conf_w;          /* its power, -1 = none                              */
    uint32_t conf_age_s;      /* since that read-back, UINT32_MAX = unknown       */
    bool     confirmed;       /* the request in force NOW is the one confirmed     */
    uint8_t  undo;            /* ctl_undo_t                                        */
    char     undo_txt[320];   /* German, "" = none                                 */
} ctl_who_facts_t;

void ctl_who_facts_deye(ctl_who_facts_t *out);
void ctl_who_facts_byd(ctl_who_facts_t *out);

#ifdef __cplusplus
}
#endif
