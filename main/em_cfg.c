#include "em_cfg.h"
#include "nvs_store.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"

static const char *TAG = "em_cfg";

/* The layout is the NVS record and part of the settings backup: pin it. */
_Static_assert(sizeof(em_plane_t) == 28, "em_plane_t layout");
_Static_assert(EM_CFG_SIZE_V1 == 12 + EM_MAX_PLANES * 28 + 12 + EM_TOKEN_MAX + 16, "em_cfg_t v1 layout");
_Static_assert(EM_CFG_SIZE_V2 == EM_CFG_SIZE_V1 + 8, "em_cfg_t v2 layout");
_Static_assert(offsetof(em_cfg_t, v2) == EM_CFG_SIZE_V2, "em_cfg_t v3 fields start where v2 ended");
_Static_assert(EM_CFG_SIZE_V3 == EM_CFG_SIZE_V2 + 12, "em_cfg_t v3 layout");
_Static_assert(offsetof(em_cfg_t, v3) == EM_CFG_SIZE_V3, "em_cfg_t v4 fields start where v3 ended");
_Static_assert(EM_CFG_SIZE_V4 == EM_CFG_SIZE_V3 + 20, "em_cfg_t v4 layout");
_Static_assert(offsetof(em_cfg_t, inv_eur) == EM_CFG_SIZE_V4, "em_cfg_t v5 fields start where v4 ended");
_Static_assert(EM_CFG_SIZE_V5 == EM_CFG_SIZE_V4 + 12, "em_cfg_t v5 layout");
_Static_assert(offsetof(em_cfg_t, rsv_until) == EM_CFG_SIZE_V5, "em_cfg_t v6 fields start where v5 ended");
_Static_assert(EM_CFG_SIZE_V6 == EM_CFG_SIZE_V5 + 8, "em_cfg_t v6 layout");
_Static_assert(offsetof(em_cfg_t, mkey) == EM_CFG_SIZE_V6, "em_cfg_t v7 fields start where v6 ended");
_Static_assert(EM_CFG_SIZE_V7 == EM_CFG_SIZE_V6 + EM_MAX_PLANES * 5 + 2, "em_cfg_t v7 layout");
_Static_assert(offsetof(em_cfg_t, entsoe_token) == EM_CFG_SIZE_V7, "em_cfg_t v8 fields start where v7 ended");
_Static_assert(sizeof(em_cfg_t) == EM_CFG_SIZE_V7 + EM_ENTSOE_MAX, "em_cfg_t layout");

static em_cfg_t     s_cfg = { .ver = EM_CFG_VER, .charge_kw = EM_DEF_CHARGE_KW,
                              .min_spread_ct = EM_DEF_MIN_SPREAD, .cycle_cost_ct = EM_DEF_CYCLE_COST,
                              .soc_min_pct = EM_DEF_SOC_MIN, .soc_max_pct = EM_DEF_SOC_MAX,
                              .byd_eff_pct = EM_DEF_BYD_EFF,
                              .win_hours = EM_DEF_WIN_HOURS,
                              .v2 = 1, .fc_margin_ct = EM_DEF_FC_MARGIN,
                              .byd_grid_w = EM_DEF_BYD_GRID_W,
                              .v3 = 1, .thr_soc = { 100, 100 }, .thr_w = { 3000, EM_DEF_BYD_GRID_W } };

/* A record from before a field existed has it at 0: fill in the default. */
static void defaults(em_cfg_t *c)
{
    if (c->charge_kw == 0.0f)     c->charge_kw     = EM_DEF_CHARGE_KW;
    if (c->min_spread_ct == 0.0f) c->min_spread_ct = EM_DEF_MIN_SPREAD;
    if (c->soc_max_pct == 0)      c->soc_max_pct   = EM_DEF_SOC_MAX;
    if (c->byd_eff_pct == 0)      c->byd_eff_pct   = EM_DEF_BYD_EFF;
    if (c->win_hours == 0)        c->win_hours     = EM_DEF_WIN_HOURS;
    if (!c->v2) {                 /* a record from build 402 or older */
        c->fc_margin_ct = EM_DEF_FC_MARGIN;
        c->epex_off     = 0;
        c->byd_grid     = 0;
        c->max_chg_ct   = 0.0f;
    }
    if (c->byd_grid_w == 0)       c->byd_grid_w    = EM_DEF_BYD_GRID_W;
    if (!c->v3) {                 /* a record from build 405 or older */
        float kw = c->charge_kw > 0.25f ? c->charge_kw : EM_DEF_CHARGE_KW;
        c->thr_on[0] = c->thr_on[1] = 0;
        c->thr_ct[0] = c->thr_ct[1] = 0.0f;
        c->thr_soc[0] = c->thr_soc[1] = 100;
        c->thr_w[EM_THR_DEYE] = (uint16_t)(kw * 1000.0f + 0.5f);
        c->thr_w[EM_THR_BYD]  = EM_DEF_BYD_GRID_W;
    }
    if (!c->v7) {                 /* a record from build 455 or older */
        for (int i = 0; i < EM_MAX_PLANES; i++) {
            c->mkey[i] = 0;       /* named at the next em_cfg_devs_changed() */
            c->mtag[i] = i < c->nplanes ? c->plane[i].meter : 0;
        }
    }
}
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

/* The Modbus-TCP list as last announced, guarded by s_mux. */
static uint32_t s_dev[EM_MAX_DEVS];
static int      s_ndev = -1;                 /* -1 = not announced yet */

static int find_key(const uint32_t *key, int n, uint32_t k)
{
    for (int i = 0; k && i < n; i++) if (key[i] == k) return i;
    return -1;
}

static void snapshot(em_meters_t *o)
{
    portENTER_CRITICAL(&s_mux);
    for (int i = 0; i < EM_MAX_PLANES; i++) {
        o->meter[i] = s_cfg.plane[i].meter;
        o->mkey[i]  = s_cfg.mkey[i];
    }
    memcpy(o->dev, s_dev, sizeof(o->dev));
    o->ndev = s_ndev;
    portEXIT_CRITICAL(&s_mux);
}

/* A tag for a measurement that is not the one `old` named: the index, moved
 * on by 16 when that is what the old one was made from. Stays below
 * EM_METER_DEYE. */
static int8_t new_tag(int8_t meter, int8_t old)
{
    if (meter < 0 || meter == EM_METER_DEYE) return meter;
    return (old >= 0 && (old & 15) == meter) ? (int8_t)(meter + 16 * (((old >> 4) + 1) % 5)) : meter;
}

/* Settings about to be stored: give every plane the key of its device, and a
 * new tag where it is measured by another one than before. A caller that
 * changed only plane.meter is understood too (the key it still carries is the
 * old device's). */
static void bind(em_cfg_t *c)
{
    em_meters_t o;
    int8_t  tag[EM_MAX_PLANES];
    uint8_t np;
    snapshot(&o);
    portENTER_CRITICAL(&s_mux);
    memcpy(tag, s_cfg.mtag, sizeof(tag));
    np = s_cfg.nplanes;
    portEXIT_CRITICAL(&s_mux);
    for (int i = 0; i < c->nplanes; i++) {
        int8_t m = c->plane[i].meter;
        bool had = i < np;
        if (had && c->mkey[i] == o.mkey[i] && m != o.meter[i]) c->mkey[i] = 0;
        if (m == EM_METER_DEYE) c->mkey[i] = 0;
        else if (m >= 0 && !c->mkey[i] && m < o.ndev) c->mkey[i] = o.dev[m];
        bool same = had && (c->mkey[i] && o.mkey[i] ? c->mkey[i] == o.mkey[i] : m == o.meter[i]);
        c->mtag[i] = same ? tag[i] : new_tag(m, had ? tag[i] : EM_METER_NONE);
    }
}

static esp_err_t refuse(char *err, size_t len, const char *why)
{
    if (err && len) snprintf(err, len, "%s", why);
    return ESP_ERR_INVALID_ARG;
}

static bool in_range(float v, float lo, float hi) { return isfinite(v) && v >= lo && v <= hi; }

/* Check and tidy a candidate. Pure: the host test drives it directly.
 * Names: printable ASCII and UTF-8 only (they go into JSON with escaping, but
 * a control character has no business in "Süd"), always terminated. */
static esp_err_t check(em_cfg_t *c, char *err, size_t len)
{
    if (c->nplanes > EM_MAX_PLANES) return refuse(err, len, "höchstens 6 PV-Felder");
    if (!(c->lat == 0.0f && c->lon == 0.0f) &&
        (!in_range(c->lat, -90.0f, 90.0f) || !in_range(c->lon, -180.0f, 180.0f)))
        return refuse(err, len, "Standort: Breite -90…90, Länge -180…180");
    for (int i = 0; i < c->nplanes; i++) {
        em_plane_t *p = &c->plane[i];
        p->name[sizeof(p->name) - 1] = '\0';
        for (char *s = p->name; *s; s++)
            if ((unsigned char)*s < 0x20 || *s == '"' || *s == '\\') *s = ' ';
        if (!in_range(p->kwp, 0.1f, 100.0f))
            return refuse(err, len, "PV-Feld: Leistung 0,1 bis 100 kWp");
        if (p->tilt < 0 || p->tilt > 90)
            return refuse(err, len, "PV-Feld: Neigung 0 bis 90°");
        if (p->azimuth < 0 || p->azimuth > 359)
            return refuse(err, len, "PV-Feld: Ausrichtung 0 bis 359° (0 = Nord, 90 = Ost, 180 = Süd, 270 = West)");
        if (!(p->meter == EM_METER_NONE || p->meter == EM_METER_DEYE ||
              (p->meter >= 0 && p->meter < 8)))
            return refuse(err, len, "PV-Feld: unbekannte Messung");
        if (p->ac_w > EM_PLANE_AC_MAX_W)
            return refuse(err, len, "PV-Feld: AC-Grenze 0 (keine) bis 60 kW");
        p->_rsv = 0;
    }
    for (int i = c->nplanes; i < EM_MAX_PLANES; i++) memset(&c->plane[i], 0, sizeof(c->plane[i]));
    if (!in_range(c->deye_kwh, 0.0f, 500.0f) || !in_range(c->byd_kwh, 0.0f, 500.0f))
        return refuse(err, len, "Speicher: 0 bis 500 kWh");
    if (c->byd_reserve_pct > 100) return refuse(err, len, "BYD-Reserve 0 bis 100 %");
    if (c->byd_max_soc >= 100) c->byd_max_soc = 0;               /* 100 % = no limit */
    if (c->byd_max_soc && c->byd_max_soc < 50)
        return refuse(err, len, "Obere Ladegrenze BYD 50 bis 100 % (100 = aus)");
    if (!in_range(c->charge_kw, 0.25f, 20.0f)) return refuse(err, len, "Ladeleistung 0,25 bis 20 kW");
    if (!in_range(c->min_spread_ct, 0.0f, 100.0f) || !in_range(c->cycle_cost_ct, 0.0f, 100.0f))
        return refuse(err, len, "Mindestvorteil und Verschleiß 0 bis 100 ct/kWh");
    if (c->soc_max_pct > 100 || c->soc_min_pct + 10 > c->soc_max_pct)
        return refuse(err, len, "SoC-Grenzen: max. bis 100 %, mindestens 10 % über min.");
    if (c->mode > EM_MODE_AUTO) return refuse(err, len, "unbekannte Betriebsart");
    if (!in_range(c->feedin_ct, 0.0f, 100.0f))
        return refuse(err, len, "Einspeisevergütung 0 bis 100 ct/kWh (0 = aus)");
    if (c->byd_eff_pct < 50 || c->byd_eff_pct > 100)
        return refuse(err, len, "Wirkungsgrad BYD 50 bis 100 %");
    if (c->win_hours < 1 || c->win_hours > 12)
        return refuse(err, len, "Günstiges Fenster 1 bis 12 Stunden");
    if (c->fc_margin_ct > 50) return refuse(err, len, "Aufschlag für Prognosepreise 0 bis 50 ct/kWh");
    if (!in_range(c->max_chg_ct, 0.0f, 200.0f))
        return refuse(err, len, "Höchstpreis fürs Netzladen 0 (keiner) bis 200 ct/kWh");
    if (c->byd_grid_w < 100 || c->byd_grid_w > 10000)
        return refuse(err, len, "Ladeleistung BYD aus dem Netz 100 bis 10000 W");
    for (int b = 0; b < 2; b++) {
        if (!in_range(c->thr_ct[b], -100.0f, 200.0f))
            return refuse(err, len, "Preisschwelle -100 bis 200 ct/kWh");
        if (c->thr_soc[b] < 10 || c->thr_soc[b] > 100)
            return refuse(err, len, "Ziel der Preisschwelle 10 bis 100 %");
        c->thr_on[b] = c->thr_on[b] ? 1 : 0;
    }
    if (c->thr_w[EM_THR_DEYE] < 250 || c->thr_w[EM_THR_DEYE] > 20000)
        return refuse(err, len, "Leistung Deye bei Preisschwelle 250 bis 20000 W");
    if (c->thr_w[EM_THR_BYD] < 100 || c->thr_w[EM_THR_BYD] > 10000)
        return refuse(err, len, "Leistung BYD bei Preisschwelle 100 bis 10000 W");
    for (int b = 0; b < 2; b++) {
        if (!in_range(c->inv_eur[b], 0.0f, 1000000.0f))
            return refuse(err, len, "Anschaffungspreis 0 (nicht gesetzt) bis 1 000 000 €");
        if (c->cycles[b] > 50000)
            return refuse(err, len, "Zyklen 0 (nicht gesetzt) bis 50 000");
    }
    /* The one-time reserve. Only what holds without a clock; whether the
     * deadline is still ahead is em_cfg_rsv_check's (the form) and
     * em_cfg_rsv_expired's (the energy manager). A target above the BYD's
     * upper limit is not refused here: lowering that limit later must not
     * fail on a reserve entered before -- the plan then says "not reachable". */
    c->rsv_on = c->rsv_on ? 1 : 0;
    if (c->rsv_soc > 100) return refuse(err, len, "Reserve-Ziel 10 bis 100 %");
    if (c->rsv_on) {
        if (c->rsv_soc < EM_RSV_SOC_MIN) return refuse(err, len, "Reserve-Ziel 10 bis 100 %");
        if (c->rsv_until == 0)           return refuse(err, len, "Reserve: Termin fehlt");
    } else {
        c->rsv_until = 0;                /* no deadline without a reserve */
    }
    memset(c->_rsv4, 0, sizeof(c->_rsv4));
    for (int i = c->nplanes; i < EM_MAX_PLANES; i++) { c->mkey[i] = 0; c->mtag[i] = 0; }
    c->v7    = 1;
    c->_rsv5 = 0;
    c->v3 = 1;
    memset(c->_rsv3, 0, sizeof(c->_rsv3));
    c->epex_off = c->epex_off ? 1 : 0;
    c->byd_grid = c->byd_grid ? 1 : 0;
    c->v2       = 1;
    c->_rsv2    = 0;
    c->feedin_neg0 = c->feedin_neg0 ? 1 : 0;
    c->byd_plan    = c->byd_plan ? 1 : 0;
    c->byd_ctrl = c->byd_ctrl ? 1 : 0;
    c->ver = EM_CFG_VER;
    c->_rsv0 = 0;
    memset(c->_rsv1, 0, sizeof(c->_rsv1));
    return ESP_OK;
}

/* Tibber tokens are base64url-ish. Anything else is a paste accident. */
static bool token_ok(const char *t)
{
    size_t n = strlen(t);
    if (n >= EM_TOKEN_MAX) return false;
    for (size_t i = 0; i < n; i++) {
        char ch = t[i];
        if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
              ch == '-' || ch == '_' || ch == '.'))
            return false;
    }
    return true;
}

/* The ENTSO-E key is a UUID; the same characters, shorter. */
static bool entsoe_ok(const char *t)
{
    return strlen(t) < EM_ENTSOE_MAX && token_ok(t);
}

#define ENTSOE_ERR "ENTSO-E-Schlüssel: nur Buchstaben, Ziffern und - (höchstens 39 Zeichen)"

void em_cfg_init(void)
{
    em_cfg_t c;
    memset(&c, 0, sizeof(c));
    if (nvs_store_get_em_cfg(&c, sizeof(c)) != ESP_OK) return;
    defaults(&c);
    char err[80];
    c.tibber_token[EM_TOKEN_MAX - 1] = '\0';
    c.entsoe_token[EM_ENTSOE_MAX - 1] = '\0';
    if (!entsoe_ok(c.entsoe_token)) memset(c.entsoe_token, 0, sizeof(c.entsoe_token));
    if (check(&c, err, sizeof(err)) != ESP_OK || !token_ok(c.tibber_token)) {
        ESP_LOGW(TAG, "stored settings invalid (%s), ignored", err);
        return;
    }
    portENTER_CRITICAL(&s_mux);
    s_cfg = c;
    portEXIT_CRITICAL(&s_mux);
    ESP_LOGI(TAG, "%u PV planes, Deye %.1f kWh, BYD %.1f kWh, Tibber %s",
             c.nplanes, c.deye_kwh, c.byd_kwh, c.tibber_token[0] ? "set" : "not set");
}

void em_cfg_get(em_cfg_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s_mux);
    *out = s_cfg;
    portEXIT_CRITICAL(&s_mux);
}

bool em_cfg_has_token(void)
{
    portENTER_CRITICAL(&s_mux);
    bool b = s_cfg.tibber_token[0] != '\0';
    portEXIT_CRITICAL(&s_mux);
    return b;
}

bool em_cfg_has_entsoe(void)
{
    portENTER_CRITICAL(&s_mux);
    bool b = s_cfg.entsoe_token[0] != '\0';
    portEXIT_CRITICAL(&s_mux);
    return b;
}

static esp_err_t store(const em_cfg_t *c, char *err, size_t len)
{
    if (nvs_store_set_em_cfg(c, sizeof(*c)) != ESP_OK)
        return refuse(err, len, "Speichern im NVS fehlgeschlagen");
    portENTER_CRITICAL(&s_mux);
    s_cfg = *c;
    portEXIT_CRITICAL(&s_mux);
    return ESP_OK;
}

esp_err_t em_cfg_set(const em_cfg_t *in, char *err, size_t len)
{
    if (!in) return refuse(err, len, "keine Angaben");
    em_cfg_t c = *in;
    defaults(&c);
    esp_err_t e = check(&c, err, len);
    if (e != ESP_OK) return e;
    bind(&c);
    portENTER_CRITICAL(&s_mux);
    memcpy(c.tibber_token, s_cfg.tibber_token, sizeof(c.tibber_token));   /* kept */
    memcpy(c.entsoe_token, s_cfg.entsoe_token, sizeof(c.entsoe_token));
    portEXIT_CRITICAL(&s_mux);
    e = store(&c, err, len);
    if (e == ESP_OK)
        ESP_LOGI(TAG, "settings saved: %u PV planes, %.4f/%.4f", c.nplanes, c.lat, c.lon);
    return e;
}

esp_err_t em_cfg_set_all(const em_cfg_t *in, const char *tok, char *err, size_t len)
{
    return em_cfg_set_all2(in, tok, NULL, err, len);
}

esp_err_t em_cfg_set_all2(const em_cfg_t *in, const char *tok, const char *entsoe, char *err, size_t len)
{
    if (!in) return refuse(err, len, "keine Angaben");
    /* Heap, not stack: called from the httpd task below a JSON parse. */
    em_cfg_t *c = malloc(sizeof(*c));
    if (!c) return refuse(err, len, "kein Speicher");
    *c = *in;
    defaults(c);
    esp_err_t e = check(c, err, len);
    /* Everything is judged before anything is taken: a token that is
     * refused must not leave the other fields saved behind it. */
    if (e == ESP_OK && tok && !token_ok(tok))
        e = refuse(err, len, "Tibber-Token: nur Buchstaben, Ziffern, - _ . (höchstens 95 Zeichen)");
    if (e == ESP_OK && entsoe && !entsoe_ok(entsoe))
        e = refuse(err, len, ENTSOE_ERR);
    if (e == ESP_OK) {
        bind(c);
        if (entsoe) {
            memset(c->entsoe_token, 0, sizeof(c->entsoe_token));
            memcpy(c->entsoe_token, entsoe, strlen(entsoe));
        } else {
            portENTER_CRITICAL(&s_mux);
            memcpy(c->entsoe_token, s_cfg.entsoe_token, sizeof(c->entsoe_token));   /* kept */
            portEXIT_CRITICAL(&s_mux);
        }
        if (tok) {
            memset(c->tibber_token, 0, sizeof(c->tibber_token));
            memcpy(c->tibber_token, tok, strlen(tok));
        } else {
            portENTER_CRITICAL(&s_mux);
            memcpy(c->tibber_token, s_cfg.tibber_token, sizeof(c->tibber_token));   /* kept */
            portEXIT_CRITICAL(&s_mux);
        }
        e = store(c, err, len);             /* one write, then one swap */
        if (e == ESP_OK)
            ESP_LOGI(TAG, "settings saved: %u PV planes, %.4f/%.4f%s%s", c->nplanes, c->lat, c->lon,
                     !tok ? "" : tok[0] ? ", Tibber token stored" : ", Tibber token deleted",
                     !entsoe ? "" : entsoe[0] ? ", ENTSO-E key stored" : ", ENTSO-E key deleted");
    }
    free(c);
    return e;
}

int em_cfg_devs_changed(const uint32_t *key, int n, int edited, em_meters_t *old)
{
    if (!key || n < 0) n = 0;
    if (n > EM_MAX_DEVS) n = EM_MAX_DEVS;
    em_meters_t o;
    snapshot(&o);
    if (old) *old = o;

    em_cfg_t c;
    em_cfg_get(&c);
    int  lost = 0;
    bool chg  = false;
    for (int i = 0; i < c.nplanes; i++) {
        int8_t   m = c.plane[i].meter;
        uint32_t k = c.mkey[i];
        if (m == EM_METER_DEYE) continue;
        /* Not named yet: its place was meant for the list before this one. */
        if (m >= 0 && !k) k = o.ndev >= 0 ? (m < o.ndev ? o.dev[m] : 0) : (m < n ? key[m] : 0);
        if (!k) continue;                    /* not measured, or a place without a device */
        if (m >= 0 && m == edited && edited < n) k = key[edited];
        int to = (m >= 0 && m < n && key[m] == k) ? m : find_key(key, n, k);
        if (to < 0) { to = EM_METER_NONE; if (m >= 0) lost++; }
        if (to != m || k != c.mkey[i]) {
            if (to != m) ESP_LOGW(TAG, "PV plane %d: device now at %d (was %d)", i, to, m);
            c.plane[i].meter = (int8_t)to;
            c.mkey[i]        = k;            /* the tag stays: same measurement */
            chg = true;
        }
    }
    if (chg && store(&c, NULL, 0) != ESP_OK) return -1;
    portENTER_CRITICAL(&s_mux);
    memset(s_dev, 0, sizeof(s_dev));
    if (n) memcpy(s_dev, key, (size_t)n * sizeof(*key));
    s_ndev = n;
    portEXIT_CRITICAL(&s_mux);
    return lost;
}

esp_err_t em_cfg_devs_restore(const em_meters_t *old)
{
    if (!old) return ESP_ERR_INVALID_ARG;
    em_cfg_t c;
    em_cfg_get(&c);
    bool chg = false;
    for (int i = 0; i < c.nplanes; i++) {
        if (c.plane[i].meter == old->meter[i] && c.mkey[i] == old->mkey[i]) continue;
        c.plane[i].meter = old->meter[i];
        c.mkey[i]        = old->mkey[i];
        chg = true;
    }
    portENTER_CRITICAL(&s_mux);
    memcpy(s_dev, old->dev, sizeof(s_dev));
    s_ndev = old->ndev;
    portEXIT_CRITICAL(&s_mux);
    return chg ? store(&c, NULL, 0) : ESP_OK;
}

int em_cfg_dev_find(uint32_t key)
{
    portENTER_CRITICAL(&s_mux);
    int i = find_key(s_dev, s_ndev, key);
    portEXIT_CRITICAL(&s_mux);
    return i;
}

esp_err_t em_cfg_rsv_check(const em_cfg_t *c, int64_t now, char *err, size_t len)
{
    if (!c) return refuse(err, len, "keine Angaben");
    if (!c->rsv_on) return ESP_OK;
    if (c->rsv_soc < EM_RSV_SOC_MIN || c->rsv_soc > 100)
        return refuse(err, len, "Reserve-Ziel 10 bis 100 %");
    if (now < EM_RSV_CLOCK_OK)
        return refuse(err, len, "Reserve: Uhrzeit noch nicht bekannt");
    if ((int64_t)c->rsv_until <= now)
        return refuse(err, len, "Reserve: Termin liegt in der Vergangenheit");
    if ((int64_t)c->rsv_until > now + EM_RSV_MAX_AHEAD_S)
        return refuse(err, len, "Reserve: Termin höchstens 6 Tage voraus");
    if (!(c->byd_kwh > 0.0f))
        return refuse(err, len, "Reserve: Kapazität des BYD fehlt");
    if (!c->byd_ctrl)
        return refuse(err, len, "Reserve: BYD-Steuerung ist ausgeschaltet");
    if (c->byd_max_soc && c->rsv_soc > c->byd_max_soc)
        return refuse(err, len, "Reserve-Ziel liegt über der oberen Ladegrenze des BYD");
    return ESP_OK;
}

esp_err_t em_cfg_rsv_clear(void)
{
    em_cfg_t c;
    em_cfg_get(&c);
    if (!c.rsv_on && c.rsv_until == 0) return ESP_OK;
    c.rsv_on    = 0;
    c.rsv_until = 0;
    esp_err_t e = store(&c, NULL, 0);
    if (e == ESP_OK) ESP_LOGI(TAG, "one-time reserve deleted");
    return e;
}

esp_err_t em_cfg_set_token(const char *tok, char *err, size_t len)
{
    if (!tok || !token_ok(tok)) return refuse(err, len, "Tibber-Token: nur Buchstaben, Ziffern, - _ . (höchstens 95 Zeichen)");
    em_cfg_t c;
    em_cfg_get(&c);
    memset(c.tibber_token, 0, sizeof(c.tibber_token));
    memcpy(c.tibber_token, tok, strlen(tok));
    esp_err_t e = store(&c, err, len);
    if (e == ESP_OK) ESP_LOGI(TAG, "Tibber token %s", tok[0] ? "stored" : "deleted");
    return e;
}
