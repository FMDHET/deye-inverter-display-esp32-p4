#pragma once

/* Settings of the energy manager: where the house is, which PV planes it has,
 * how big the batteries are, and the Tibber token for the price feed.
 * Entered on the "Energie" tab of /deye; nothing here steers anything yet --
 * the price feed, the PV forecast and the planner read it.
 *
 * Stored as one NVS blob (namespace "em", key "cfg") and part of the settings
 * backup like every other blob. Fields are only ever appended. */

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define EM_MAX_PLANES     6
#define EM_CFG_VER        1
#define EM_TOKEN_MAX      96       /* Tibber tokens are ~43 chars */

/* Which measurement belongs to a plane, for calibrating its forecast. */
#define EM_METER_NONE     (-1)     /* not measured on its own            */
#define EM_METER_DEYE     99       /* the Deye's own PV strings          */
                                   /* 0..7: index of a Modbus-TCP device */

#define EM_PLANE_AC_MAX_W 60000

typedef struct {
    char     name[16];
    float    kwp;          /* peak power, kWp                              */
    int16_t  tilt;         /* degrees from horizontal, 0..90               */
    int16_t  azimuth;      /* compass degrees: 0 N, 90 E, 180 S, 270 W     */
    int8_t   meter;        /* EM_METER_*                                   */
    uint8_t  _rsv;
    uint16_t ac_w;         /* inverter AC limit, W; 0 = none. In what used to
                            * be reserved bytes: the record keeps its size and
                            * older firmware reads the plane unchanged.      */
} em_plane_t;
_Static_assert(sizeof(em_plane_t) == 28, "em_plane_t is stored in NVS");

typedef struct {
    uint16_t   ver;                     /* EM_CFG_VER                          */
    uint8_t    nplanes;                 /* 0..EM_MAX_PLANES                    */
    uint8_t    _rsv0;
    float      lat, lon;                /* degrees; both 0 = not set           */
    em_plane_t plane[EM_MAX_PLANES];
    float      deye_kwh, byd_kwh;       /* usable capacity, 0 = unknown        */
    uint8_t    byd_reserve_pct;         /* never discharge the BYD below this  */
    uint8_t    byd_max_soc;             /* upper charge limit of the BYD, enforced by
                                         * the ESP (fronius_storage); 0 = off. In a
                                         * byte that used to be reserved: older
                                         * records read as "off".                 */
    uint8_t    _rsv1[2];
    char       tibber_token[EM_TOKEN_MAX];   /* "" = none; never sent out      */

    /* ---- planner (em_planner.h) ---- */
    float      charge_kw;               /* grid-charge power of the Deye, kW   */
    float      min_spread_ct;           /* advantage a charge must bring, ct/kWh
                                         * after losses and cycle cost          */
    float      cycle_cost_ct;           /* battery wear per kWh cycled, ct      */
    uint8_t    soc_min_pct;             /* Deye: never planned below this       */
    uint8_t    soc_max_pct;             /* Deye: grid charge never above this   */
    uint8_t    mode;                    /* EM_MODE_*                            */
    uint8_t    byd_ctrl;                /* 1 = may block the BYD's discharge    */

    /* ---- price of the stored energy (bat_cost.h) ---- appended in build 382;
     * a record from before reads them as 0 (off / default). */
    float      feedin_ct;               /* feed-in tariff, ct/kWh; 0 = not set, no
                                         * accounting                          */
    uint8_t    byd_eff_pct;             /* BYD round trip efficiency, %; the Deye's
                                         * is measured, the BYD's is not         */
    /* In what were three reserved bytes (record size unchanged): */
    uint8_t    feedin_neg0;             /* 1 = no feed-in pay while the exchange price
                                         * is negative (§ 51 EEG, newer plants)   */
    uint8_t    win_hours;               /* length of the "cheapest window" signal
                                         * for Home Assistant, h; 0 = default     */
    uint8_t    byd_plan;                /* 1 = keep the BYD's energy for the dearest
                                         * hours (needs byd_ctrl)                 */

    /* ---- six-day horizon (build 403, 2026-12-01) ---- appended. A record
     * from before reads them as 0; v2 tells the two apart, so a 0 the
     * operator chose is not mistaken for "never set". */
    uint8_t    v2;                      /* 1 = the fields below were written    */
    uint8_t    epex_off;                /* 1 = no EPEX Predictor forecast: the plan
                                         * ends where the known prices end      */
    uint8_t    byd_grid;                /* 1 = charge the BYD from the grid in the
                                         * cheapest quarter hours, before the Deye
                                         * (needs byd_ctrl)                      */
    uint8_t    fc_margin_ct;            /* extra advantage (ct/kWh) a move must
                                         * bring when it serves a FORECAST price */
    uint16_t   byd_grid_w;              /* the BYD's grid-charge power, W        */
    uint16_t   _rsv2;
    float      max_chg_ct;              /* no grid charge (Deye or BYD) above this
                                         * end price, ct/kWh; 0 = no limit       */

    /* ---- "charge below X ct" per battery (build 406, em_thr.h) ---- appended;
     * v3 tells a record from before (all 0) from one with these set. Index
     * EM_THR_DEYE / EM_THR_BYD. Works in every mode; max_chg_ct does not
     * apply (the operator's own threshold is the limit). */
    uint8_t    v3;
    uint8_t    thr_on[2];               /* 1 = charge while the end price < thr_ct */
    uint8_t    thr_soc[2];              /* ... up to this SoC, %                  */
    uint8_t    _rsv3[3];
    float      thr_ct[2];               /* ct/kWh, end price; may be negative     */
    uint16_t   thr_w[2];                /* charge power, W                        */

    /* ---- what each battery cost and how long it lasts (build 410) ----
     * Appended; a record from before reads 0 = not set. With both set, the
     * wear per kWh is inv / (capacity x cycles) (em_cfg_wear_ct) and, for the
     * Deye, replaces cycle_cost_ct in the planner. [EM_THR_DEYE], [EM_THR_BYD]. */
    float      inv_eur[2];              /* purchase price, EUR; 0 = not set     */
    uint16_t   cycles[2];               /* full cycles it is rated for; 0 = not set */
} em_cfg_t;

#define EM_THR_DEYE 0
#define EM_THR_BYD  1

/* Wear per kWh taken out of battery b, ct: the purchase price spread over
 * what it can move in its life (capacity x rated full cycles). NAN when the
 * price, the cycles or the capacity is missing. Calendar ageing is not in
 * it: a battery that never reaches its cycles is worn less per kWh than this
 * says, never more. */
static inline float em_cfg_wear_ct(const em_cfg_t *c, int b)
{
    float kwh = b == EM_THR_BYD ? c->byd_kwh : c->deye_kwh;
    if (!(c->inv_eur[b] > 0.0f) || !c->cycles[b] || !(kwh > 0.0f)) return NAN;
    return c->inv_eur[b] * 100.0f / (kwh * (float)c->cycles[b]);
}

/* The wear the planner uses for the Deye: computed when possible, else the
 * value entered by hand. */
static inline float em_cfg_deye_wear_ct(const em_cfg_t *c)
{
    float w = em_cfg_wear_ct(c, EM_THR_DEYE);
    return isfinite(w) ? w : c->cycle_cost_ct;
}

/* Size of the record before the feed-in fields: a backup from such a
 * firmware is still taken (config_web.c), the new fields start at 0. */
#define EM_CFG_SIZE_V1  304
/* ... and before the six-day horizon (builds 382-402). */
#define EM_CFG_SIZE_V2  312
/* ... and before the price thresholds (build 405). */
#define EM_CFG_SIZE_V3  324
/* ... and before the battery prices (builds 406-409). */
#define EM_CFG_SIZE_V4  344

/* What the energy manager does with its plan. */
#define EM_MODE_OFF     0   /* nothing: no plan, no action                      */
#define EM_MODE_SHADOW  1   /* plan and show what it would do, act on nothing   */
#define EM_MODE_AUTO    2   /* act on the plan                                   */

/* Defaults for a record that never set them (all 0). */
#define EM_DEF_CHARGE_KW     3.0f
#define EM_DEF_MIN_SPREAD    3.0f
#define EM_DEF_CYCLE_COST    2.0f
#define EM_DEF_SOC_MIN       15
#define EM_DEF_SOC_MAX       95
#define EM_DEF_BYD_EFF       90
#define EM_DEF_WIN_HOURS     3
#define EM_DEF_FC_MARGIN     3      /* ct: a forecast price may be off by that */
#define EM_DEF_BYD_GRID_W    2000   /* W: the BYD's own charge limit in the Fronius */

/* Load from NVS. Call once at start. */
void      em_cfg_init(void);

/* Current settings (a copy). */
void      em_cfg_get(em_cfg_t *out);

/* Validate, store and take over everything EXCEPT the token, which keeps its
 * value (it comes in separately, see em_cfg_set_token). On refusal nothing
 * changes and err holds the reason, in German, for the page. */
esp_err_t em_cfg_set(const em_cfg_t *in, char *err, size_t errlen);

/* Store the Tibber token; "" deletes it. Only token characters are taken. */
esp_err_t em_cfg_set_token(const char *tok, char *err, size_t errlen);

bool      em_cfg_has_token(void);
