#include "em_savings.h"
#include "em_hist.h"
#include "em_side.h"
#include "em_types.h"
#include "bat_cost.h"

#include <math.h>
#include <string.h>
#include <time.h>

#ifndef MALLOC_CAP_SPIRAM          /* the host suite brings its own */
#include "esp_heap_caps.h"
#endif
#include "esp_attr.h"     /* EXT_RAM_BSS_ATTR */
#include "esp_log.h"
#include "freertos/FreeRTOS.h"

static const char *TAG = "em_sav";

static portMUX_TYPE  s_mux = portMUX_INITIALIZER_UNLOCKED;
static EXT_RAM_BSS_ATTR em_sav_day_t s_days[EM_SAV_DAYS];
static int           s_n;
static em_sav_basis_t s_basis = { NAN, NAN, 0.0f, false };
static int64_t       s_done_slot = -1;
static eh_slot_t    *s_buf;              /* EM_SAV_DAYS x 100 slots, PSRAM (~140 kB) */
#define BUF_SLOTS    (EM_SAV_DAYS * 100)

static int64_t local_midnight(int64_t t)
{
    time_t tt = (time_t)t;
    struct tm tm;
    localtime_r(&tt, &tm);
    tm.tm_hour = tm.tm_min = tm.tm_sec = 0;
    tm.tm_isdst = -1;
    return (int64_t)mktime(&tm);
}

/* Midnight of the day after the one starting at m (23, 24 or 25 h later). */
static int64_t next_midnight(int64_t m) { return local_midnight(m + 26 * 3600); }

/* ------------------- the result of a closed day, stored ------------------
 * Payload of an ES_RING_DAY record (em_side.h), version 1. 96 of the 112
 * bytes; what a later firmware adds goes behind it and reads 0 here. A
 * layout that cannot be read this way gets a new version, which this reader
 * skips (the day is then simply recomputed). */
#define SAV_DAY_PVER 1
typedef struct {
    uint16_t slots, exp_slots, part_slots, skip_slots, nocov_slots, split_slots;
    uint8_t  flags;              /* EM_SAV_F_SOC_GAP                          */
    uint8_t  feedin_neg0;
    uint16_t noprice_slots;      /* newer than build 439, which wrote 0 here (rsv) */
    uint32_t cov_s, cov_grid_s, cov_pv_s, cov_house_s, cov_bat_s;
    uint32_t closed_at;
    float    cost_ct, base_ct, stored_ct, imp_ct, rev_ct;
    float    imp_kwh, exp_kwh, pv_kwh, house_kwh;
    float    v_deye_ct, v_byd_ct, feedin_ct;
    float    deye_kwh, byd_kwh;
} sav_day_rec_t;
_Static_assert(sizeof(sav_day_rec_t) == 96 && sizeof(sav_day_rec_t) <= ES_DAY_PAYLOAD, "day result fits its record");

static void day_to_rec(const em_sav_day_t *d, sav_day_rec_t *r, int64_t now)
{
    memset(r, 0, sizeof(*r));
    r->slots = d->slots; r->exp_slots = d->exp_slots; r->part_slots = d->part_slots;
    r->skip_slots = d->skip_slots; r->nocov_slots = d->nocov_slots; r->split_slots = d->split_slots;
    r->flags = d->flags & EM_SAV_F_SOC_GAP;
    r->feedin_neg0 = d->feedin_neg0;
    r->noprice_slots = d->noprice_slots;
    r->cov_s = d->cov_s; r->cov_grid_s = d->cov_grid_s; r->cov_pv_s = d->cov_pv_s;
    r->cov_house_s = d->cov_house_s; r->cov_bat_s = d->cov_bat_s;
    r->closed_at = (uint32_t)now;
    r->cost_ct = d->cost_ct; r->base_ct = d->base_ct; r->stored_ct = d->stored_ct;
    r->imp_ct = d->imp_ct; r->rev_ct = d->rev_ct;
    r->imp_kwh = d->imp_kwh; r->exp_kwh = d->exp_kwh; r->pv_kwh = d->pv_kwh; r->house_kwh = d->house_kwh;
    r->v_deye_ct = d->v_deye_ct; r->v_byd_ct = d->v_byd_ct; r->feedin_ct = d->feedin_ct;
    r->deye_kwh = d->deye_kwh; r->byd_kwh = d->byd_kwh;
}

/* The stored result takes the day's place; what was just recomputed stays
 * in now_* (set before this is called). t0, exp_slots and due_slots are the
 * calendar's and stay as computed. */
static void rec_to_day(const sav_day_rec_t *r, em_sav_day_t *d)
{
    d->slots = r->slots; d->part_slots = r->part_slots; d->skip_slots = r->skip_slots;
    d->nocov_slots = r->nocov_slots; d->split_slots = r->split_slots;
    d->flags = (uint8_t)((r->flags & EM_SAV_F_SOC_GAP) | EM_SAV_F_STORED);
    d->feedin_neg0 = r->feedin_neg0 != 0;
    d->noprice_slots = r->noprice_slots;
    d->cov_s = r->cov_s; d->cov_grid_s = r->cov_grid_s; d->cov_pv_s = r->cov_pv_s;
    d->cov_house_s = r->cov_house_s; d->cov_bat_s = r->cov_bat_s;
    d->closed_at = r->closed_at;
    d->cost_ct = r->cost_ct; d->base_ct = r->base_ct; d->stored_ct = r->stored_ct;
    d->imp_ct = r->imp_ct; d->rev_ct = r->rev_ct;
    d->imp_kwh = r->imp_kwh; d->exp_kwh = r->exp_kwh; d->pv_kwh = r->pv_kwh; d->house_kwh = r->house_kwh;
    d->v_deye_ct = r->v_deye_ct; d->v_byd_ct = r->v_byd_ct; d->feedin_ct = r->feedin_ct;
    d->deye_kwh = r->deye_kwh; d->byd_kwh = r->byd_kwh;
}

typedef struct { em_sav_day_t *days; int n; } sav_ctx_t;

/* em_side_each(): newest first, so a day stored twice keeps the later one. */
static void stored_cb(int64_t t, uint8_t pver, const uint8_t *payload, void *ctx)
{
    const sav_ctx_t *c = ctx;
    if (pver != SAV_DAY_PVER) return;
    for (int i = 0; i < c->n; i++) {
        em_sav_day_t *d = &c->days[i];
        if (d->t0 != t || (d->flags & EM_SAV_F_STORED)) continue;
        sav_day_rec_t r;
        memcpy(&r, payload, sizeof(r));
        rec_to_day(&r, d);
        return;
    }
}

void em_savings_tick(int64_t now, const em_cfg_t *c)
{
    int64_t slot = em_slot_floor(now);
    if (slot == s_done_slot) return;
    if (!s_buf) s_buf = heap_caps_malloc(sizeof(eh_slot_t) * BUF_SLOTS, MALLOC_CAP_SPIRAM);
    if (!s_buf) return;
    s_done_slot = slot;

    /* the oldest day's midnight */
    int64_t m = local_midnight(now);
    for (int k = 1; k < EM_SAV_DAYS; k++) m = local_midnight(m - 12 * 3600);
    int64_t start = m;
    /* The buffer begins one slot before it: the SoC the oldest day started with. */
    int64_t base = start - EM_SLOT_S;
    int total = (int)((slot - base) / EM_SLOT_S);      /* up to the last slot that is over */
    if (total > BUF_SLOTS) total = BUF_SLOTS;
    if (total < 1) return;
    em_hist_range(base, total, s_buf);

    /* the value of a DC kWh in each battery today (bat_cost) */
    bat_cost_status_t bc;
    bat_cost_get(&bc);
    float v_deye = bc.deye.valid ? bc.deye.out_ct * bc.deye.eta_d : NAN;
    float v_byd  = bc.byd.valid  ? bc.byd.out_ct  * bc.byd.eta_d  : NAN;

    static EXT_RAM_BSS_ATTR em_sav_day_t days[EM_SAV_DAYS];
    static bool tail_ok[EM_SAV_DAYS];    /* the day's last quarter hour is in the record */
    int nd = 0;
    for (int64_t d0 = start; d0 <= now && nd < EM_SAV_DAYS; d0 = next_midnight(d0)) {
        em_sav_day_t *o = &days[nd++];
        memset(o, 0, sizeof(*o));
        o->t0 = d0;
        o->v_deye_ct = v_deye; o->v_byd_ct = v_byd;
        o->feedin_ct = c->feedin_ct; o->feedin_neg0 = c->feedin_neg0 != 0;
        o->deye_kwh = c->deye_kwh; o->byd_kwh = c->byd_kwh;
        tail_ok[nd - 1] = false;
        int64_t d1 = next_midnight(d0);
        /* 92, 96 or 100: the two local midnights are 23, 24 or 25 h apart */
        o->exp_slots = (uint16_t)((d1 - d0) / EM_SLOT_S);
        int i0 = (int)((d0 - base) / EM_SLOT_S), i1 = (int)((d1 - base) / EM_SLOT_S);
        if (i1 > total) i1 = total;
        if (i1 < i0) i1 = i0;
        o->due_slots = (uint16_t)(i1 - i0);
        if (i1 == i0) continue;                       /* today, first quarter hour still running */
        tail_ok[nd - 1] = s_buf[i1 - 1].valid;
        /* SoC of the Deye [0] and the BYD [1]: at the end of the slot before
         * the day (adjacent, so nothing of the first quarter hour is lost)
         * and at the end of the day's last slot. */
        float s0[2] = { NAN, NAN }, s1[2] = { NAN, NAN };
        bool  adj0[2] = { false, false };
        const eh_slot_t *pv = &s_buf[i0 - 1];         /* i0 >= 1: the buffer starts a slot early */
        if (pv->valid) {
            if (isfinite(pv->deye_soc)) { s0[0] = pv->deye_soc; adj0[0] = true; }
            if (isfinite(pv->byd_soc))  { s0[1] = pv->byd_soc;  adj0[1] = true; }
        }
        int last[2] = { -1, -1 };
        for (int i = i0; i < i1; i++) {
            const eh_slot_t *s = &s_buf[i];
            if (!s->valid) continue;
            if (isfinite(s->deye_soc)) { if (isnan(s0[0])) s0[0] = s->deye_soc; s1[0] = s->deye_soc; last[0] = i; }
            if (isfinite(s->byd_soc))  { if (isnan(s0[1])) s0[1] = s->byd_soc;  s1[1] = s->byd_soc;  last[1] = i; }
            /* F11: no price known for this quarter hour (the record keeps
             * none rather than the one of the quarter hour before): it is
             * left out of all money sums and counted apart, never valued
             * with a price from elsewhere. */
            if (!isfinite(s->price_ct)) { o->noprice_slots++; continue; }
            float fi = (c->feedin_neg0 && s->price_ct < 0) ? 0.0f : c->feedin_ct;
            if (s->side) {
                /* Second record: energy by direction and each quantity's own
                 * measured time (em_savings.h). Nothing is extrapolated. */
                o->cov_pv_s    += s->cov_q[EH_Q_PV];
                o->cov_house_s += s->cov_q[EH_Q_HOUSE];
                o->cov_bat_s   += s->cov_q[EH_Q_BAT];
                if (isfinite(s->pv_w) && s->pv_w > 0)
                    o->pv_kwh += s->pv_w / 1000.0f * (float)s->cov_q[EH_Q_PV] / 3600.0f;
                if (isfinite(s->house_w) && s->house_w > 0)
                    o->house_kwh += s->house_w / 1000.0f * (float)s->cov_q[EH_Q_HOUSE] / 3600.0f;
                if (isfinite(s->imp_wh) && isfinite(s->exp_wh)) {
                    o->cov_grid_s += s->cov_q[EH_Q_GRID];
                    o->imp_kwh += s->imp_wh / 1000.0f;
                    o->exp_kwh += s->exp_wh / 1000.0f;
                    o->imp_ct  += s->imp_wh / 1000.0f * s->price_ct;
                    o->rev_ct  += s->exp_wh / 1000.0f * fi;
                }
                if (isfinite(s->jimp_wh) && isfinite(s->jexp_wh) && isfinite(s->def_wh) && isfinite(s->sur_wh)) {
                    o->cost_ct += (s->jimp_wh * s->price_ct - s->jexp_wh * fi) / 1000.0f;
                    o->base_ct += (s->def_wh * s->price_ct - s->sur_wh * fi) / 1000.0f;
                    o->cov_s   += s->cov_s;
                    if (s->cov_s < EM_SAV_COV_FULL_S) o->part_slots++;
                    o->split_slots++;
                    o->slots++;
                } else {
                    o->skip_slots++;      /* grid, PV and house never at the same time */
                }
                continue;
            }
            if (!isfinite(s->grid_w) || !isfinite(s->pv_w) || !isfinite(s->house_w)) continue;
            /* The time the means stand for (em_savings.h, "Coverage"). */
            uint32_t sec = EM_SLOT_S;
            if (!s->cov_known) {
                o->nocov_slots++;
            } else if (s->cov_s < EM_SAV_COV_MIN_S) {
                o->skip_slots++;
                continue;
            } else if (s->cov_s < EM_SAV_COV_FULL_S) {
                sec = s->cov_s;
                o->part_slots++;
            }
            float h  = (float)sec / 3600.0f;
            float g = s->grid_w / 1000.0f, nb = (s->house_w - s->pv_w) / 1000.0f;
            if (g > 0) o->imp_ct += g * s->price_ct * h; else o->rev_ct -= g * fi * h;
            o->cov_grid_s += sec; o->cov_pv_s += sec; o->cov_house_s += sec;
            o->cost_ct += (g > 0 ? g * s->price_ct : g * fi) * h;
            o->base_ct += (nb > 0 ? nb * s->price_ct : nb * fi) * h;
            if (g > 0) o->imp_kwh += g * h; else o->exp_kwh -= g * h;
            o->pv_kwh    += (s->pv_w > 0 ? s->pv_w : 0) / 1000.0f * h;
            o->house_kwh += (s->house_w > 0 ? s->house_w : 0) / 1000.0f * h;
            o->cov_s += sec;
            o->slots++;
        }
        /* The change of stored energy, at what it cost. A battery that is
         * set up and priced but has no SoC right at one of the two ends:
         * the nearest value inside the day stands in (none: left out), and
         * the day says so. */
        const float kwh[2] = { c->deye_kwh, c->byd_kwh }, val[2] = { v_deye, v_byd };
        for (int b = 0; b < 2; b++) {
            if (!(kwh[b] > 0) || !isfinite(val[b])) continue;
            if (!adj0[b] || last[b] != i1 - 1) o->flags |= EM_SAV_F_SOC_GAP;
            if (isfinite(s0[b]) && isfinite(s1[b]))
                o->stored_ct += (s1[b] - s0[b]) / 100.0f * kwh[b] * val[b];
        }
        o->now_cost_ct = o->cost_ct; o->now_base_ct = o->base_ct; o->now_stored_ct = o->stored_ct;
    }
    /* Closed days keep the result they had: what was stored for a day takes
     * its place (the recomputation stays in now_*). */
    if (nd > 1) {
        sav_ctx_t sc = { days, nd - 1 };              /* never today */
        em_side_each(ES_RING_DAY, days[0].t0, days[nd - 1].t0, stored_cb, &sc);
    }
    /* The day that just ended is stored now, with the valuation of now --
     * once. Only when this firmware recorded it (it has second records):
     * days from before, or days the display was off, stay recomputed. Waits
     * one quarter hour for a last slot that is not in the record (yet). */
    if (nd > 1) {
        em_sav_day_t *y = &days[nd - 2];
        bool settled = tail_ok[nd - 2] || slot >= days[nd - 1].t0 + EM_SLOT_S;
        if (!(y->flags & EM_SAV_F_STORED) && y->due_slots == y->exp_slots && y->split_slots && settled) {
            sav_day_rec_t r;
            day_to_rec(y, &r, now);
            esp_err_t e = em_side_put(ES_RING_DAY, y->t0, SAV_DAY_PVER, &r, sizeof(r));
            if (e == ESP_OK) { y->flags |= EM_SAV_F_STORED; y->closed_at = now; }
            else if (e != ESP_ERR_INVALID_STATE) ESP_LOGW(TAG, "Tagesergebnis nicht gespeichert: %s", esp_err_to_name(e));
        }
    }
    portENTER_CRITICAL(&s_mux);
    memcpy(s_days, days, sizeof(days));
    s_n = nd;
    s_basis.deye_ct = v_deye; s_basis.byd_ct = v_byd;
    s_basis.feedin_ct = c->feedin_ct; s_basis.feedin_neg0 = c->feedin_neg0 != 0;
    portEXIT_CRITICAL(&s_mux);
    if (nd) {
        const em_sav_day_t *t = &days[nd - 1];
        ESP_LOGD(TAG, "today: cost %.0f ct, without batteries %.0f ct, stored %.0f ct (%u slots)",
                 t->cost_ct, t->base_ct, t->stored_ct, t->slots);
    }
}

int em_savings_get(em_sav_day_t *out, int max)
{
    portENTER_CRITICAL(&s_mux);
    int n = s_n < max ? s_n : max;
    memcpy(out, s_days, sizeof(em_sav_day_t) * n);
    portEXIT_CRITICAL(&s_mux);
    return n;
}

void em_savings_basis(em_sav_basis_t *out)
{
    portENTER_CRITICAL(&s_mux);
    *out = s_basis;
    portEXIT_CRITICAL(&s_mux);
}
