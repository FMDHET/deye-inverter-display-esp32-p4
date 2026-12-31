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
#define EM_ENTSOE_MAX     40       /* ENTSO-E security tokens are UUIDs, 36 chars */

/* Which measurement belongs to a plane, for calibrating its forecast. */
#define EM_METER_NONE     (-1)     /* not measured on its own            */
#define EM_METER_DEYE     99       /* the Deye's own PV strings          */
                                   /* 0..7: index of a Modbus-TCP device */
#define EM_MAX_DEVS       8        /* = MB_MAX_DEVICES (settings_web.c)  */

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

    /* ---- a one-time reserve with a deadline (em_planner.h, em_rsv_plan) ----
     * "Tomorrow at 07:00 I need at least 60 % in the BYD." Appended; a record
     * from before reads 0 = none. Not a standing setting: it lapses at its
     * deadline (em_cfg_rsv_expired, em_cfg_rsv_clear). BYD only -- the Deye
     * is planned by the cost simulation, which has no such constraint. */
    uint32_t   rsv_until;               /* deadline, unix seconds; 0 = none     */
    uint8_t    rsv_on;                  /* 1 = the reserve is wanted            */
    uint8_t    rsv_soc;                 /* at least this SoC at the deadline, % */
    uint8_t    _rsv4[2];

    /* ---- the device each plane is measured by ---- appended; v7 tells a
     * record from before. plane[].meter is only the device's PLACE in the
     * Modbus-TCP list and follows it (em_cfg_devs_changed). */
    uint32_t   mkey[EM_MAX_PLANES];     /* mb_dev_id() of the device; 0 = none (or
                                         * not known yet). With meter == NONE: the
                                         * device is missing from the list.      */
    int8_t     mtag[EM_MAX_PLANES];     /* names the MEASUREMENT for pv_forecast: stays
                                         * while the device stays, wherever it is in
                                         * the list; another device gets another tag.
                                         * Starts as the index, so factors learnt
                                         * before this field existed stay valid.  */
    uint8_t    v7;                      /* 1 = the two fields above were written */
    uint8_t    _rsv5;

    /* ---- ENTSO-E Transparency Platform (price_feed.h) ---- appended; a
     * record from before reads "" = none. The "security token" of the
     * operator's account there, a UUID. Like the Tibber token it never leaves
     * the device except in the settings backup. */
    char       entsoe_token[EM_ENTSOE_MAX];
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
/* ... and before the one-time reserve. */
#define EM_CFG_SIZE_V5  356
/* ... and before the planes remembered their device (up to build 455). */
#define EM_CFG_SIZE_V6  364
/* ... and before the ENTSO-E key (builds 457-459). */
#define EM_CFG_SIZE_V7  396

/* The one-time reserve: its target, and how far ahead its deadline may lie
 * (the longest horizon the planner ever has: six days of quarter hours). */
#define EM_RSV_SOC_MIN      10
#define EM_RSV_MAX_AHEAD_S  (6 * 86400)
/* A clock before this (2023) is not set: nothing is judged by it. */
#define EM_RSV_CLOCK_OK     1700000000LL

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

/* The settings and the token as ONE save (the web form sends both): every
 * field of `in` and the token are validated first, then stored with a single
 * write and taken over together. tok NULL = keep the stored token, "" =
 * delete it. On refusal NOTHING changes -- em_cfg_set() followed by
 * em_cfg_set_token() left the settings saved when the token was refused. */
esp_err_t em_cfg_set_all(const em_cfg_t *in, const char *tok, char *err, size_t errlen);

/* The same with the ENTSO-E key as a third part of the one save: entsoe NULL =
 * keep the stored key, "" = delete it. em_cfg_set_all() keeps it. */
esp_err_t em_cfg_set_all2(const em_cfg_t *in, const char *tok, const char *entsoe, char *err, size_t errlen);

bool      em_cfg_has_token(void);
bool      em_cfg_has_entsoe(void);

/* A PV plane remembers its measuring DEVICE (mkey = mb_dev_id(): IP, port and
 * unit). The place in the Modbus-TCP list (plane.meter) is what the readers
 * use; it is looked up again whenever the list changes. Without that, a list
 * in another order left "Ost" measured by the grid meter, and the calibration
 * learnt on the wrong device without noticing (same index, valid data).
 *
 * What the planes and the known list were, to go back should saving the
 * device list fail afterwards. */
typedef struct {
    int8_t   meter[EM_MAX_PLANES];
    uint32_t mkey[EM_MAX_PLANES];
    uint32_t dev[EM_MAX_DEVS];
    int      ndev;
} em_meters_t;

/* The device list is (about to be) key[0..n-1]. `edited` = the entry whose
 * address was edited in place, its planes follow it; -1 = none. Call BEFORE
 * the list is saved, and once at start after em_cfg_init(). A plane whose
 * device is gone gets EM_METER_NONE but keeps the key: when the device comes
 * back, so does the measurement, with its factor. Returns how many planes lost
 * their device by this change, -1 when the write failed (nothing changed).
 * Writes only when something changed. `old` may be NULL. */
int       em_cfg_devs_changed(const uint32_t *key, int n, int edited, em_meters_t *old);
esp_err_t em_cfg_devs_restore(const em_meters_t *old);

/* Place of a device in the list as last announced, -1 = not in it. */
int       em_cfg_dev_find(uint32_t key);

/* ---- the one-time reserve ---- */

/* Has the reserve in `c` lapsed at `now`? From the deadline on it is ignored
 * (em_rsv_plan says EM_RSV_EXPIRED) and may be deleted. Never with a clock
 * that is not set: a restart without NTP must not eat tomorrow's reserve. */
static inline bool em_cfg_rsv_expired(const em_cfg_t *c, int64_t now)
{
    return c->rsv_on && now >= EM_RSV_CLOCK_OK && now >= (int64_t)c->rsv_until;
}

/* What em_cfg_set cannot know without a clock: is the reserve in `c` one that
 * can be taken NOW? To be called where it is entered (the web form), before
 * em_cfg_set. ESP_OK when the reserve is off. Refused, with the reason in
 * German: the clock is not set, the deadline is past or more than
 * EM_RSV_MAX_AHEAD_S ahead, the BYD has no capacity or may not be controlled
 * (byd_ctrl), or the target lies above the BYD's upper charge limit. Pure. */
esp_err_t em_cfg_rsv_check(const em_cfg_t *c, int64_t now, char *err, size_t errlen);

/* Delete the reserve (rsv_on = 0, rsv_until = 0; the target stays as the
 * form's next suggestion) and store. ESP_OK also when there was none
 * (nothing is written then). */
esp_err_t em_cfg_rsv_clear(void);
