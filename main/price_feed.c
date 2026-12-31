#include "price_feed.h"
#include "em_cfg.h"
#include "https_get.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cJSON.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"

/* The response buffer lives in PSRAM and only during a fetch; the state
 * block (pf_big_t) lives there for good. The host test has no heap_caps; it
 * defines these three before including this file. */
#ifndef PF_BUF_ALLOC
#include "esp_heap_caps.h"
#define PF_BUF_ALLOC(n) heap_caps_malloc((n), MALLOC_CAP_SPIRAM)
#define PF_BUF_FREE(p)  heap_caps_free(p)
#define PF_BIG_ALLOC(n) heap_caps_calloc(1, (n), MALLOC_CAP_SPIRAM)
#endif

static const char *TAG = "price_feed";

#define PF_CLOCK_OK       1700000000LL     /* before this the clock is not set  */
#define PF_BUF_CAP        (128 * 1024)     /* Tibber ~20 kB for 2 days, EPEX ~33 kB for 6,
                                            * ENTSO-E's XML ~65 kB (3 forecasts, 2 days) */
#define PF_MAX_ENT        640              /* entries of one answer we keep: EPEX has 577 */
#define PF_VAT            1.19f
#define PF_OFFSET_DEF     20.0f            /* ct, fees + taxes before Tibber told us */
#define PF_ROLL_PX        (5 * 60)         /* new price day starts at 00:05      */
#define PF_ROLL_MIX       (10 * 60)        /* new mix day at 00:10               */
#define PF_REFRESH_PX     (6 * 3600)
#define PF_REFRESH_MIX    (3 * 3600)
#define PF_EC_GAP         (2 * 3600)       /* Energy-Charts prices at most this often */
#define PF_TMRW_FROM_H    13               /* day-ahead auction results ~12:45   */
#define PF_TMRW_UNTIL_H   21
#define PF_TMRW_EVERY     (30 * 60)
#define PF_429_HOLD       3600
/* Energy-Charts publishes tomorrow's grid mix and generation forecast some
 * time in the afternoon or evening (not yet at 15:24 on 2026-10-25), while
 * the 3-h refresh could leave tomorrow empty for hours after that. Until
 * tomorrow is in, ask again this often between these hours. */
#define PF_MIX_TMRW_FROM_H  12
#define PF_MIX_TMRW_UNTIL_H 23
#define PF_MIX_TMRW_EVERY   (45 * 60)
/* EPEX Predictor: its forecast is recomputed a few times a day; every 3 h
 * is plenty and kind to a free service. Six local days from midnight. */
#define PF_REFRESH_EPEX   (3 * 3600)
#define PF_EPEX_DAYS      6

#define TIBBER_URL   "https://api.tibber.com/v1-beta/gql"
#define TIBBER_QUERY "{\"query\":\"{ viewer { homes { id currentSubscription { "  \
                     "priceInfo(resolution: QUARTER_HOURLY) { "                    \
                     "today { total energy startsAt } "                           \
                     "tomorrow { total energy startsAt } } } } } }\"}"
#define EC_PRICE_URL "https://api.energy-charts.info/price?bzn=DE-LU&start=%s&end=%s"
#define EC_MIX_URL   "https://api.energy-charts.info/ren_share_forecast?country=de"
#define EC_GEN_URL   "https://api.energy-charts.info/public_power_forecast?country=de&production_type=%s&forecast_type=%s"
/* Net exchange price in ct/kWh (no surcharge, no tax): we add both ourselves,
 * the same way as for Energy-Charts. startTs in UTC ("Z"), output stamps in
 * Europe/Berlin with their offset -- iso_to_unix reads either. */
#define EPEX_URL     "https://epexpredictor.batzill.com/prices?region=DE&startTs=%s&hours=%d"
/* Generation forecast: per production type first "day-ahead", then
 * "intraday". Day-ahead covers tomorrow -- and today only until tomorrow's
 * is published in the afternoon: from then on its today-slots come back
 * null (seen 2026-10-24, 19:41: today's wind and sun gone after a restart).
 * Intraday covers today. So day-ahead fills, intraday overwrites today with
 * the newer numbers; a null never overwrites a value. */
/* ENTSO-E Transparency Platform, with the operator's key (em_cfg). The key
 * comes last: https_get logs the first 48 characters of a failing URL. */
#define EN_URL       "https://web-api.tp.entsoe.eu/api?%s&periodStart=%s&periodEnd=%s&securityToken=%s"
#define EN_ZONE      "10Y1001A1001A82H"    /* bidding zone DE-LU */
#define EN_STAGES    3                     /* generation day-ahead, intraday, load */

#define GEN_STAGES   6
/* Energy-Charts answers 429 after a handful of calls in a short time. With
 * prices (fallback), the mix and three generation forecasts all going there,
 * any two of its requests are kept at least this far apart. */
#define PF_EC_SPACING     60

/* One source's fetch state. Only the energy manager task touches it. */
typedef struct {
    int64_t day;        /* local midnight of the day the last good data starts on, 0 = none */
    bool    tomorrow;   /* ... and it covers the next day as well                          */
    int64_t last_try;   /* last attempt, good or not, 0 = never                            */
    int64_t last_ok;
    uint8_t fails;      /* consecutive failures, drives the backoff                       */
    bool    r429;       /* the last failure was HTTP 429                                   */
    char    err[80];
} pf_job_t;

_Static_assert(sizeof(((pf_job_t *)0)->err) == sizeof(((grid_mix_t *)0)->err), "err sizes");

/* Everything big lives in one PSRAM block, allocated on the first tick:
 * ~19 kB that would otherwise sit in internal .bss (external .bss is not
 * enabled in this build), the RAM esp_hosted competes for. Before the block
 * exists the getters hand out an empty set. */
typedef struct {
    price_set_t px;                 /* published, guarded by s_mux          */
    grid_mix_t  mix;
    price_set_t wpx;                /* built by the tick, then copied out   */
    grid_mix_t  wmix;
    /* The parts px is composed of (compose()), in the operator's order
     * (2026-12-02): Tibber's last good prices (firm), Energy-Charts' (ecp),
     * and the EPEX Predictor's series (exchange price, ct/kWh, on the same
     * midnight grid) with the end of its real part. Task-only, like wpx. */
    price_set_t firm;
    price_set_t ecp;
    price_set_t cpx;                /* compose()'s scratch                  */
    em_series_t epex, wepex;
    int64_t     epex_known;         /* end of the real prices in it, unix, 0 = none */
    int64_t     ts[PF_MAX_ENT];     /* the entries of one answer, before    */
    int32_t     span[PF_MAX_ENT];   /* they go onto the slot grid           */
    float       va[PF_MAX_ENT], vb[PF_MAX_ENT];
    double      num[PF_MAX_ENT];
    em_series_t sm[4];              /* SMARD: sun, wind on, wind off, load (GW) */
    em_series_t smsh[4];            /* ... and the shares computed from them (%) */
    em_series_t en[4];              /* ENTSO-E: the same four, a round of its own */
} pf_big_t;
_Static_assert(EM_MAX_SLOTS <= PF_MAX_ENT, "span[] doubles as a per-slot rank (en_put)");

/* The getters run in the HTTP server task: copy under a spinlock. */
static portMUX_TYPE  s_mux = portMUX_INITIALIZER_UNLOCKED;
static pf_big_t     *s_big;

/* Task-only state. Static, not on the stack: the caller has ~6 kB. */
static pf_job_t      s_tib, s_ec, s_mixj, s_genj, s_epexj, s_smj;
static pf_job_t      s_enp, s_enm;      /* ENTSO-E: prices; wind, sun and load */
static int           s_enm_stage;       /* ... next request of its round, 0..EN_STAGES-1 */
static int           s_sm_stage;        /* SMARD: 0 = index, then 4 files per week */
static int64_t       s_sm_week[2];      /* ... the weeks to fetch (ms, as SMARD names them) */
static int           s_sm_weeks;
static int64_t       s_sm_ok;           /* last time SMARD's numbers were published */
static int           s_gen_stage;       /* next fetch: type = stage / 2, day-ahead (even) or intraday (odd) */
static bool          s_gen_on = true;   /* host tests of the price/mix sequence turn it off */
static int64_t       s_ec_last;         /* last request to Energy-Charts       */
static em_cfg_t      s_cfg;
static char         *s_buf;
static int           s_n;               /* entries in s_big->ts/va/vb */
static float         s_offset = PF_OFFSET_DEF;
static bool          s_offset_learned;
static volatile bool s_force_px, s_force_mix, s_force_epex;
static uint32_t      s_px_rev;          /* price_feed_rev(), under s_mux       */
static int           s_epex_seen = -1;  /* epex_off as last composed, -1 = never */

/* ------------------------------------------------------------ local time
 * TZ is set by the NTP module. Midnights and 13:00 go through mktime so a
 * DST day comes out with its 92 or 100 quarter hours. */
static int64_t local_at(int64_t t, int days, int hour)
{
    time_t tt = (time_t)t;
    struct tm tm;
    localtime_r(&tt, &tm);
    tm.tm_mday += days;
    tm.tm_hour  = hour;
    tm.tm_min   = tm.tm_sec = 0;
    tm.tm_isdst = -1;
    return (int64_t)mktime(&tm);
}
static int64_t local_midnight(int64_t t) { return local_at(t, 0, 0); }

static void local_date(int64_t t, char *out, size_t len)
{
    time_t tt = (time_t)t;
    struct tm tm;
    localtime_r(&tt, &tm);
    strftime(out, len, "%Y-%m-%d", &tm);
}

/* Days since 1970-01-01 of a proleptic Gregorian date (H. Hinnant). */
static int64_t days_from_civil(int y, int m, int d)
{
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static bool digits(const char *s, int n, int *out)
{
    int v = 0;
    for (int i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') return false;
        v = v * 10 + (s[i] - '0');
    }
    *out = v;
    return true;
}

/* "2026-10-21T00:00:00.000+02:00" -> unix seconds. The offset comes from the
 * string, never from TZ: Tibber answers in the home's zone, and the firmware's
 * TZ could be anything the user picked. An offset is required. */
static bool iso_to_unix(const char *s, int64_t *out)
{
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, se = 0;
    if (!s || strlen(s) < 19) return false;
    if (!digits(s, 4, &y) || s[4] != '-' || !digits(s + 5, 2, &mo) || s[7] != '-' ||
        !digits(s + 8, 2, &d) || (s[10] != 'T' && s[10] != ' ') || !digits(s + 11, 2, &h) ||
        s[13] != ':' || !digits(s + 14, 2, &mi) || s[16] != ':' || !digits(s + 17, 2, &se))
        return false;
    if (mo < 1 || mo > 12 || d < 1 || d > 31 || h > 23 || mi > 59 || se > 60) return false;
    const char *p = s + 19;
    if (*p == '.') { p++; while (*p >= '0' && *p <= '9') p++; }
    int off = 0;
    if (*p == 'Z') {
        p++;
    } else if (*p == '+' || *p == '-') {
        int sign = *p == '-' ? -1 : 1, oh = 0, om = 0;
        p++;
        if (!digits(p, 2, &oh)) return false;
        p += 2;
        if (*p == ':') p++;
        if (*p >= '0' && *p <= '9') {
            if (!digits(p, 2, &om)) return false;
            p += 2;
        }
        if (oh > 14 || om > 59) return false;
        off = sign * (oh * 3600 + om * 60);
    } else {
        return false;
    }
    if (*p != '\0') return false;
    *out = days_from_civil(y, mo, d) * 86400 + h * 3600 + mi * 60 + se - off;
    return true;
}

/* ------------------------------------------------------------ JSON scanning
 * cJSON builds one heap node per value, and with SPIRAM_MALLOC_ALWAYSINTERNAL
 * at 16 kB every node lands in internal RAM: a 2-day Tibber answer is ~800
 * nodes, ~70 kB -- the RAM esp_hosted's SDIO buffers once starved for. So the
 * answer is walked as text, and cJSON only ever sees one small entry at a
 * time (or the short "errors" array). */
static const char *skip_ws(const char *p, const char *e)
{
    while (p < e && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
    return p;
}

static const char *skip_string(const char *p, const char *e)
{
    for (p++; p < e; p++) {
        if (*p == '\\') { p++; continue; }
        if (*p == '"') return p + 1;
    }
    return NULL;
}

/* Just past the JSON value at p, NULL when it is cut off. */
static const char *skip_value(const char *p, const char *e)
{
    p = skip_ws(p, e);
    if (p >= e) return NULL;
    if (*p == '"') return skip_string(p, e);
    if (*p == '{' || *p == '[') {
        int depth = 0;
        while (p < e) {
            if (*p == '"') {
                p = skip_string(p, e);
                if (!p) return NULL;
                continue;
            }
            if (*p == '{' || *p == '[') depth++;
            else if ((*p == '}' || *p == ']') && --depth == 0) return p + 1;
            p++;
        }
        return NULL;
    }
    const char *s = p;
    while (p < e && *p != ',' && *p != '}' && *p != ']' && *p != ' ' && *p != '\t' &&
           *p != '\r' && *p != '\n')
        p++;
    return p > s ? p : NULL;
}

/* The value of the first "key": in [p, e), or NULL. */
static const char *find_key(const char *p, const char *e, const char *key)
{
    size_t kl = strlen(key);
    for (; p && p + kl + 2 < e; p++) {
        if (*p != '"' || memcmp(p + 1, key, kl) != 0 || p[kl + 1] != '"') continue;
        const char *q = skip_ws(p + kl + 2, e);
        if (q < e && *q == ':') {
            q = skip_ws(q + 1, e);
            return q < e ? q : NULL;
        }
    }
    return NULL;
}

/* Walk an array: *pp starts at its '['. Returns the next element (length in
 * *len), NULL at the end; *ok turns false on malformed input. */
static const char *arr_next(const char **pp, const char *e, size_t *len, bool *ok)
{
    const char *p = skip_ws(*pp, e);
    if (p < e && *p == '[') {
        p = skip_ws(p + 1, e);
    } else if (p < e && *p == ',') {
        p = skip_ws(p + 1, e);
    }
    if (p >= e) { *ok = false; return NULL; }
    if (*p == ']') { *pp = p; return NULL; }
    const char *v  = p;
    const char *ve = skip_value(p, e);
    if (!ve) { *ok = false; return NULL; }
    p = skip_ws(ve, e);
    if (p >= e || (*p != ',' && *p != ']')) { *ok = false; return NULL; }
    *pp  = p;
    *len = (size_t)(ve - v);
    return v;
}

/* The numbers of the array under `key` (null -> NAN) into s_big->num. Returns the
 * count, -1 when the key is missing or the array malformed. */
static int num_array(const char *b, const char *e, const char *key)
{
    const char *p = find_key(b, e, key);
    if (!p || *p != '[') return -1;
    int  n  = 0;
    bool ok = true;
    size_t len;
    const char *v;
    while ((v = arr_next(&p, e, &len, &ok)) != NULL) {
        double d;
        if (len == 4 && memcmp(v, "null", 4) == 0) {
            d = NAN;
        } else {
            char *end;
            d = strtod(v, &end);
            if (end != v + len) return -1;
        }
        if (n < PF_MAX_ENT) s_big->num[n++] = d;
    }
    return ok ? n : -1;
}

/* ------------------------------------------------------------ slot grid */
static void series_clear(em_series_t *s, int64_t t0)
{
    s->t0 = t0;
    s->n  = 0;
    for (int i = 0; i < EM_MAX_SLOTS; i++) s->v[i] = NAN;
}

/* Slots from t0 to t1, clamped to the grid: a 2-day window from the day
 * clocks go back has 196 quarter hours, the grid holds 192. */
static uint16_t slots(int64_t t0, int64_t t1)
{
    int64_t n = (t1 - t0) / EM_SLOT_S;
    return (uint16_t)(n < 0 ? 0 : (n > EM_MAX_SLOTS ? EM_MAX_SLOTS : n));
}

static void series_put(em_series_t *s, int64_t t, int32_t span, float v)
{
    if (!isfinite(v)) return;
    t = em_slot_floor(t);
    for (int32_t k = 0; k < span / EM_SLOT_S; k++) {
        int64_t tk = t + (int64_t)k * EM_SLOT_S;
        if (tk < s->t0) continue;
        int64_t i = (tk - s->t0) / EM_SLOT_S;
        if (i >= EM_MAX_SLOTS) return;
        s->v[i] = v;
    }
}

static bool any_finite(const em_series_t *s, int from, int to)
{
    for (int i = from; i < to && i < EM_MAX_SLOTS; i++)
        if (isfinite(s->v[i])) return true;
    return false;
}

/* Set n and blank what lies beyond it. */
static void series_cut(em_series_t *s, uint16_t n)
{
    s->n = n;
    for (int i = n; i < EM_MAX_SLOTS; i++) s->v[i] = NAN;
}

/* How long each entry lasts: the distance to the next one when that is a
 * plausible step (a quarter hour up to an hour), else the step before.
 * Tibber has been seen answering hourly despite QUARTER_HOURLY, and older
 * Energy-Charts data is hourly: an hourly value then covers its four
 * quarter hours instead of one quarter hour followed by three gaps. */
static void compute_spans(void)
{
    int32_t last = EM_SLOT_S;
    for (int i = 0; i < s_n; i++) {
        int32_t sp = last;
        if (i + 1 < s_n) {
            int64_t d = s_big->ts[i + 1] - s_big->ts[i];
            if (d >= EM_SLOT_S && d <= 3600 && d % EM_SLOT_S == 0) sp = (int32_t)d;
        }
        s_big->span[i] = sp;
        last      = sp;
    }
}

/* Put s_big->ts/s_big->va(/s_big->vb) onto total(/energy) for the day starting at t0 and
 * check the result. Returns false when today has no value at all. */
static bool prices_finish(int64_t t0, em_series_t *total, em_series_t *energy, bool *tomorrow);
static bool fill_prices(int64_t t0, em_series_t *total, em_series_t *energy, bool *tomorrow)
{
    compute_spans();
    series_clear(total, t0);
    series_clear(energy, t0);
    for (int i = 0; i < s_n; i++) {
        series_put(total,  s_big->ts[i], s_big->span[i], s_big->va[i]);
        series_put(energy, s_big->ts[i], s_big->span[i], s_big->vb[i]);
    }
    return prices_finish(t0, total, energy, tomorrow);
}

/* ... and the check alone, for prices that are on the grid already. */
static bool prices_finish(int64_t t0, em_series_t *total, em_series_t *energy, bool *tomorrow)
{
    int i1 = slots(t0, local_at(t0, 1, 0));
    if (!any_finite(total, 0, i1)) return false;
    *tomorrow = any_finite(total, i1, EM_MAX_SLOTS);
    uint16_t n = *tomorrow ? slots(t0, local_at(t0, 2, 0)) : (uint16_t)i1;
    series_cut(total, n);
    series_cut(energy, n);
    return true;
}

/* ------------------------------------------------------------ schedule
 * Pure functions of the job state and the clock (and TZ), so the test can
 * walk them through a day without any HTTP. */
static int64_t backoff_s(const pf_job_t *j)
{
    if (!j->fails) return 0;
    int64_t b = j->fails == 1 ? 300 : j->fails == 2 ? 600 : j->fails == 3 ? 1200 : 3600;
    if (j->r429 && b < PF_429_HOLD) b = PF_429_HOLD;
    return b;
}

static int64_t max64(int64_t a, int64_t b) { return a > b ? a : b; }
static int64_t min64(int64_t a, int64_t b) { return a < b ? a : b; }

/* When the next price fetch is due (<= now: fetch now). */
static int64_t price_due(const pf_job_t *j, int64_t now)
{
    if (now < PF_CLOCK_OK) return INT64_MAX;
    /* Until 00:05 it is still yesterday for the schedule: Tibber flips its
     * "today" a moment after midnight, and yesterday's tomorrow covers the
     * gap. */
    int64_t day = local_midnight(now - PF_ROLL_PX);
    int64_t due;
    if (j->day < day) {
        due = now;                                     /* nothing for today */
    } else {
        due = j->last_ok + PF_REFRESH_PX;
        if (!j->tomorrow) {
            int64_t d    = max64(j->day, day);
            int64_t from = local_at(d, 0, PF_TMRW_FROM_H);
            int64_t till = local_at(d, 0, PF_TMRW_UNTIL_H);
            int64_t next = max64(from, j->last_try + PF_TMRW_EVERY);
            if (next < till) due = min64(due, next);
        }
    }
    if (j->fails) due = max64(due, j->last_try + backoff_s(j));
    return due;
}

/* The Energy-Charts price fallback: the same rules, but never more often
 * than every two hours -- it answers 429 after a handful of calls. */
static int64_t ec_due(const pf_job_t *j, int64_t now)
{
    int64_t due = price_due(j, now);
    if (j->last_try) due = max64(due, j->last_try + PF_EC_GAP);
    return due;
}

/* Grid mix: every 3 h, new day at 00:10; from noon on every 45 min until
 * tomorrow is in (see PF_MIX_TMRW_*). */
static int64_t mix_due(const pf_job_t *j, int64_t now)
{
    if (now < PF_CLOCK_OK) return INT64_MAX;
    int64_t day = local_midnight(now - PF_ROLL_MIX);
    int64_t due = j->day < day ? now : j->last_ok + PF_REFRESH_MIX;
    if (j->day >= day && !j->tomorrow) {
        int64_t from = local_at(day, 0, PF_MIX_TMRW_FROM_H);
        int64_t till = local_at(day, 0, PF_MIX_TMRW_UNTIL_H);
        int64_t next = max64(from, j->last_try + PF_MIX_TMRW_EVERY);
        if (now < till && next < till) due = min64(due, next);   /* not after the window */
    }
    if (j->fails) due = max64(due, j->last_try + backoff_s(j));
    return due;
}

/* Does the series reach into tomorrow (relative to its own day t0)? */
static bool has_tomorrow(const em_series_t *s, int64_t t0)
{
    int64_t t1 = local_at(t0, 1, 0), t2 = local_at(t0, 2, 0);
    return any_finite(s, slots(t0, t1), slots(t0, t2));
}

/* Generation forecast: same cadence as the mix, GEN_STAGES requests in a
 * row (one per tick, PF_EC_SPACING apart); the job counts as done after the
 * last. */
static int64_t gen_due(const pf_job_t *j, int64_t now)
{
    return mix_due(j, now);
}

/* EPEX Predictor: every 3 h, a new day at 00:05. Nothing while it is
 * switched off. */
static int64_t epex_due(const pf_job_t *j, int64_t now, bool off)
{
    if (off || now < PF_CLOCK_OK) return INT64_MAX;
    int64_t day = local_midnight(now - PF_ROLL_PX);
    int64_t due = j->day < day ? now : j->last_ok + PF_REFRESH_EPEX;
    if (j->fails) due = max64(due, j->last_try + backoff_s(j));
    return due;
}

/* A forced refresh skips the schedule, not the backoff (nor a 429 hold). */
static int64_t forced_due(const pf_job_t *j, int64_t now)
{
    return j->fails ? j->last_try + backoff_s(j) : now;
}

/* Energy-Charts stands in for Tibber when there is no token, or when Tibber
 * fails and has nothing for today -- and, second in line (operator,
 * 2026-12-02), from 13:00 while Tibber's tomorrow is late: the auction's
 * result may be out at Energy-Charts first. compose() takes a Tibber price
 * wherever there is one, so an estimated end price never overwrites a real
 * one. */
static bool xchg_needed(bool tok, int64_t now)
{
    int64_t day = local_midnight(now - PF_ROLL_PX);
    if (!tok || (s_tib.fails && s_tib.day < day)) return true;
    return s_tib.day >= day && !s_tib.tomorrow && now >= local_at(day, 0, PF_TMRW_FROM_H) &&
           !(s_ec.day >= day && s_ec.tomorrow) && !(s_enp.day >= day && s_enp.tomorrow);
}

/* With a key, ENTSO-E is asked for that exchange price first (the auction's
 * own publication, quarter hours, no tight rate limit); Energy-Charts only
 * without a key or while ENTSO-E fails. */
static bool en_key(void) { return s_cfg.entsoe_token[0] != '\0'; }

static bool ec_needed(bool tok, int64_t now)
{
    return xchg_needed(tok, now) && (!en_key() || s_enp.fails);
}

/* ------------------------------------------------------------ results */
/* Job state is written here only, under s_mux, so price_feed_sources()
 * (HTTP task) never reads a half-written error text. */
static void job_fail(pf_job_t *j, int status, const char *why)
{
    portENTER_CRITICAL(&s_mux);
    if (j->fails < 255) j->fails++;
    j->r429 = status == 429;
    snprintf(j->err, sizeof(j->err), "%s", why);
    portEXIT_CRITICAL(&s_mux);
    ESP_LOGW(TAG, "%s (attempt %u, next in %lld s)", why, j->fails, (long long)backoff_s(j));
}

static void job_ok(pf_job_t *j, int64_t now, int64_t day, bool tomorrow)
{
    portENTER_CRITICAL(&s_mux);
    j->fails    = 0;
    j->r429     = false;
    j->err[0]   = '\0';
    j->last_ok  = now;
    j->day      = day;
    j->tomorrow = tomorrow;
    portEXIT_CRITICAL(&s_mux);
}

static const char *http_err(const char *who, esp_err_t rc, int status, char *out, size_t len)
{
    if (status == 429)                  snprintf(out, len, "%s: zu viele Anfragen (HTTP 429)", who);
    else if (rc == ESP_ERR_INVALID_SIZE) snprintf(out, len, "%s: Antwort zu groß", who);
    else if (rc == ESP_ERR_NO_MEM)      snprintf(out, len, "%s: verschoben, Speicher gerade knapp", who);
    else if (status == 0)               snprintf(out, len, "%s: keine Verbindung", who);
    else                                snprintf(out, len, "%s: HTTP %d", who, status);
    return out;
}

/* The error text shown for the prices: Tibber's when it is configured and
 * failing (that is the one the user can fix), else the fallback's. */
static const char *px_err(bool tok)
{
    if (tok && s_tib.fails) return s_tib.err;
    if (!tok && en_key()) {
        /* ENTSO-E delivers: an old Energy-Charts failure says nothing. Both
         * down: ENTSO-E's error, the one a wrong key shows up in. */
        if (!s_enp.fails) return "";
        return s_ec.fails ? s_enp.err : "";
    }
    if (s_ec.fails && (!tok || s_tib.fails)) return s_ec.err;
    return "";
}

static void publish_err(bool tok)
{
    const char *e = px_err(tok);
    portENTER_CRITICAL(&s_mux);
    snprintf(s_big->px.err, sizeof(s_big->px.err), "%s", e);
    portEXIT_CRITICAL(&s_mux);
}

/* Compose the published prices, per quarter hour in the operator's order
 * (2026-12-02): Tibber, then the exchange price (ENTSO-E or Energy-Charts,
 * whichever answered last -- `ecp`), then the EPEX Predictor. EPEX's
 * real part (up to epex_known) counts as known; from its first forecast on
 * every slot counts as forecast (`known` is where that starts). Without any
 * real prices (no Tibber, Energy-Charts down) the EPEX series alone still
 * gives the planner today and more. */

/* End of a set on the grid starting at t0, in slots. */
static int set_end(const price_set_t *p, int64_t t0)
{
    if (!p->total.n) return 0;
    int64_t e = (p->total.t0 - t0) / EM_SLOT_S + p->total.n;
    return e < 0 ? 0 : (e > EM_MAX_SLOTS ? EM_MAX_SLOTS : (int)e);
}

/* Do two published sets differ in what a consumer plans or draws with?
 * Both were built by series_clear() + assignments on the same grid, so the
 * series compare bytewise (a NAN is always the same NAN). */
static bool px_differs(const price_set_t *a, const price_set_t *b)
{
    return a->total.t0 != b->total.t0 || a->total.n != b->total.n || a->energy.n != b->energy.n ||
           a->known != b->known || a->tomorrow != b->tomorrow || strcmp(a->src, b->src) != 0 ||
           memcmp(a->total.v, b->total.v, sizeof(a->total.v)) != 0 ||
           memcmp(a->energy.v, b->energy.v, sizeof(a->energy.v)) != 0;
}

static void compose(int64_t now, bool tok)
{
    price_set_t *c = &s_big->cpx;
    const price_set_t *tb = &s_big->firm, *ec = &s_big->ecp;
    bool use_ep = !s_cfg.epex_off && s_big->epex.n;
    int64_t t0 = tb->total.n ? tb->total.t0 : ec->total.n ? ec->total.t0 : local_midnight(now - PF_ROLL_PX);
    memset(c, 0, sizeof(*c));
    series_clear(&c->total, t0);
    series_clear(&c->energy, t0);
    int  n = set_end(tb, t0), known = 0;
    bool fc = false;
    if (set_end(ec, t0) > n) n = set_end(ec, t0);
    for (int i = 0; i < EM_MAX_SLOTS; i++) {
        int64_t t = t0 + (int64_t)i * EM_SLOT_S;
        bool real = true;
        float tot = em_series_at(&tb->total, t), en;
        if (isfinite(tot)) {
            en = em_series_at(&tb->energy, t);
        } else if (isfinite(tot = em_series_at(&ec->total, t))) {
            en = em_series_at(&ec->energy, t);
        } else if (use_ep && isfinite(en = em_series_at(&s_big->epex, t))) {
            tot  = en * PF_VAT + s_offset;
            real = s_big->epex_known && t < s_big->epex_known;
            if (i + 1 > n) n = i + 1;
        } else {
            continue;                       /* a gap: unknown, not a forecast */
        }
        c->total.v[i]  = tot;
        c->energy.v[i] = en;
        if (!real) fc = true;
        else if (!fc) known = i + 1;
    }
    if (!fc) known = n;
    c->total.n = c->energy.n = (uint16_t)n;
    c->known   = (uint16_t)(known < n ? known : n);
    c->tomorrow = tb->tomorrow || ec->tomorrow;
    snprintf(c->src, sizeof(c->src), "%s", tb->total.n ? "tibber" : ec->total.n ? ec->src : n ? "epex" : "");
    c->fetched    = tb->total.n ? tb->fetched : ec->total.n ? ec->fetched : (use_ep ? s_epexj.last_ok : 0);
    c->fc_fetched = use_ep ? s_epexj.last_ok : 0;
    snprintf(c->err, sizeof(c->err), "%s", px_err(tok));
    s_epex_seen = s_cfg.epex_off;
    /* Only this task writes px, so it can be compared outside the lock. The
     * CONTENT counts, not the stamps: Energy-Charts filling in tomorrow
     * under an unchanged Tibber `fetched` is a new series (price_feed_rev). */
    bool changed = px_differs(c, &s_big->px);
    portENTER_CRITICAL(&s_mux);
    s_big->px = *c;
    if (changed) s_px_rev++;
    portEXIT_CRITICAL(&s_mux);
}

static void publish_px(int64_t now, const char *src, bool tomorrow, bool tok)
{
    snprintf(s_big->wpx.src, sizeof(s_big->wpx.src), "%s", src);
    snprintf(s_big->wpx.err, sizeof(s_big->wpx.err), "%s", px_err(tok));
    s_big->wpx.fetched  = now;
    s_big->wpx.tomorrow = tomorrow;
    s_big->wpx.known    = s_big->wpx.total.n;
    if (!strcmp(src, "tibber")) s_big->firm = s_big->wpx;
    else                        s_big->ecp  = s_big->wpx;
    compose(now, tok);
}

/* ------------------------------------------------------------ Tibber */

/* Text from the outside world goes into a page: no control characters,
 * quotes or backslashes. */
static void tidy(char *s)
{
    for (; *s; s++)
        if ((unsigned char)*s < 0x20 || *s == '"' || *s == '\\') *s = ' ';
}

static bool has_ci(const char *s, const char *needle)
{
    size_t n = strlen(needle);
    for (; s && *s; s++) {
        size_t i = 0;
        while (i < n && s[i] && (s[i] | 0x20) == (needle[i] | 0x20)) i++;
        if (i == n) return true;
    }
    return false;
}

/* A GraphQL "errors" array: an invalid token comes back this way too. */
static void tibber_gql_err(const char *arr, const char *e, char *out, size_t len)
{
    const char *ae  = skip_value(arr, e);
    cJSON      *a   = ae ? cJSON_ParseWithLength(arr, (size_t)(ae - arr)) : NULL;
    cJSON      *e0  = cJSON_GetArrayItem(a, 0);
    const char *msg = cJSON_GetStringValue(cJSON_GetObjectItem(e0, "message"));
    const char *code = cJSON_GetStringValue(
        cJSON_GetObjectItem(cJSON_GetObjectItem(e0, "extensions"), "code"));
    if ((code && has_ci(code, "UNAUTHENTICATED")) || (msg && has_ci(msg, "token")))
        snprintf(out, len, "Tibber: Token ungültig");
    else if (msg)
        snprintf(out, len, "Tibber: %.60s", msg);
    else
        snprintf(out, len, "Tibber: Fehler in der Antwort");
    cJSON_Delete(a);
    tidy(out);
}

/* One array of {total, energy, startsAt} into s_big->ts/s_big->va/s_big->vb (ct/kWh). */
static bool tibber_entries(const char *arr, const char *e)
{
    bool ok = true;
    size_t len;
    const char *v, *p = arr;
    while ((v = arr_next(&p, e, &len, &ok)) != NULL) {
        cJSON *o = cJSON_ParseWithLength(v, len);
        if (!cJSON_IsObject(o)) { cJSON_Delete(o); return false; }
        cJSON  *tt = cJSON_GetObjectItem(o, "total");
        cJSON  *en = cJSON_GetObjectItem(o, "energy");
        int64_t t;
        if (iso_to_unix(cJSON_GetStringValue(cJSON_GetObjectItem(o, "startsAt")), &t) &&
            s_n < PF_MAX_ENT) {
            s_big->ts[s_n] = t;
            s_big->va[s_n] = cJSON_IsNumber(tt) ? (float)(tt->valuedouble * 100.0) : NAN;
            s_big->vb[s_n] = cJSON_IsNumber(en) ? (float)(en->valuedouble * 100.0) : NAN;
            s_n++;
        }
        cJSON_Delete(o);
    }
    return ok;
}

/* Parse a 200 answer into s_big->wpx. NULL on success, else the error text. */
static const char *tibber_parse(size_t blen, int64_t now, bool *tomorrow)
{
    const char *b = s_buf, *e = s_buf + blen;
    const char *homes = find_key(b, e, "homes");
    const char *he    = homes && *homes == '[' ? skip_value(homes, e) : NULL;
    if (!he) return "Tibber: unerwartete Antwort";

    /* The first home with a contract; a home without one has null here. */
    const char *sub = NULL, *se = NULL, *p = homes;
    while ((p = find_key(p, he, "currentSubscription")) != NULL) {
        if (*p == '{') { sub = p; se = skip_value(p, he); break; }
        p++;
    }
    if (!sub || !se) return "Tibber: kein Vertrag mit Preisen gefunden";

    const char *today = find_key(sub, se, "today");
    const char *tmrw  = find_key(sub, se, "tomorrow");
    if (!today || *today != '[') return "Tibber: keine Preise geliefert";
    s_n = 0;
    if (!tibber_entries(today, se) || (tmrw && *tmrw == '[' && !tibber_entries(tmrw, se)))
        return "Tibber: unerwartete Antwort";

    if (!fill_prices(local_midnight(now), &s_big->wpx.total, &s_big->wpx.energy, tomorrow))
        return "Tibber: keine Preise für heute";
    return NULL;
}

/* Fees and taxes on top of the exchange price, as Tibber bills them right
 * now: what the Energy-Charts fallback adds to its exchange price. */
static void learn_offset(void)
{
    double sum = 0.0;
    int    n   = 0;
    for (int i = 0; i < s_n; i++)
        if (isfinite(s_big->va[i]) && isfinite(s_big->vb[i])) {
            sum += s_big->va[i] - s_big->vb[i] * PF_VAT;
            n++;
        }
    if (n) {
        s_offset         = (float)(sum / n);
        s_offset_learned = true;
    }
}

static void tibber_fetch(int64_t now, bool tok)
{
    pf_job_t *j = &s_tib;
    size_t    len = 0;
    int       status = 0;
    char      why[80];
    esp_err_t rc = https_get(&(https_req_t){ .url         = TIBBER_URL,
                                             .auth_bearer = s_cfg.tibber_token,
                                             .post_json   = TIBBER_QUERY,
                                             .timeout_ms  = 20000 },
                             s_buf, PF_BUF_CAP, &len, &status);
    j->last_try = now;

    const char *errs = len ? find_key(s_buf, s_buf + len, "errors") : NULL;
    bool tomorrow = false;
    const char *bad = NULL;
    if (status == 401 || status == 403) {
        bad = "Tibber: Token ungültig";
    } else if (errs && *errs == '[') {
        tibber_gql_err(errs, s_buf + len, why, sizeof(why));
        bad = why;
    } else if (rc != ESP_OK) {
        bad = http_err("Tibber", rc, status, why, sizeof(why));
    } else {
        bad = tibber_parse(len, now, &tomorrow);
    }
    if (bad) {
        job_fail(j, status, bad);
        publish_err(tok);
        return;
    }
    job_ok(j, now, s_big->wpx.total.t0, tomorrow);
    learn_offset();
    publish_px(now, "tibber", tomorrow, tok);
    ESP_LOGI(TAG, "Tibber: %d prices, %u slots, tomorrow %s, fees %.2f ct",
             s_n, s_big->wpx.total.n, tomorrow ? "yes" : "no", (double)s_offset);
}

/* ------------------------------------------------------------ Energy-Charts */
static void ec_price_fetch(int64_t now, bool tok)
{
    pf_job_t *j  = &s_ec;
    int64_t   t0 = local_midnight(now);
    char      d0[12], d1[12], url[128], why[80];
    local_date(t0, d0, sizeof(d0));
    local_date(local_at(t0, 1, 0), d1, sizeof(d1));
    snprintf(url, sizeof(url), EC_PRICE_URL, d0, d1);

    size_t len = 0;
    int    status = 0;
    esp_err_t rc = https_get(&(https_req_t){ .url = url, .timeout_ms = 20000 },
                             s_buf, PF_BUF_CAP, &len, &status);
    j->last_try = now;

    bool tomorrow = false;
    const char *bad = NULL;
    if (rc != ESP_OK) {
        bad = http_err("Energy-Charts", rc, status, why, sizeof(why));
    } else {
        const char *e = s_buf + len;
        int nt = num_array(s_buf, e, "unix_seconds");
        for (int i = 0; i < nt; i++) s_big->ts[i] = isfinite(s_big->num[i]) ? (int64_t)s_big->num[i] : 0;
        int np = num_array(s_buf, e, "price");
        if (nt < 0 || np < 0) {
            bad = "Energy-Charts: unerwartete Antwort";
        } else {
            /* EUR/MWh -> ct/kWh is /10. No end price here: VAT on the
             * exchange part plus the fees Tibber last showed us. */
            s_n = nt < np ? nt : np;
            for (int i = 0; i < s_n; i++) {
                s_big->vb[i] = isfinite(s_big->num[i]) && s_big->ts[i] ? (float)(s_big->num[i] / 10.0) : NAN;
                s_big->va[i] = s_big->vb[i] * PF_VAT + s_offset;
            }
            if (!fill_prices(t0, &s_big->wpx.total, &s_big->wpx.energy, &tomorrow))
                bad = "Energy-Charts: keine Preise für heute";
        }
    }
    if (bad) {
        job_fail(j, status, bad);
        publish_err(tok);
        return;
    }
    job_ok(j, now, t0, tomorrow);
    publish_px(now, "energy-charts", tomorrow, tok);
    ESP_LOGI(TAG, "Energy-Charts: %d prices, %u slots, tomorrow %s, +%.2f ct %s",
             s_n, s_big->wpx.total.n, tomorrow ? "yes" : "no", (double)s_offset,
             s_offset_learned ? "(from Tibber)" : "(default)");
}

/* ------------------------------------------------------------ EPEX Predictor */

/* {"prices":[{"startsAt":"...","total":12.3},...],"knownUntil":"..."} into
 * s_big->wepex (t0 .. t0 + n slots). NULL on success, else the error. */
static const char *epex_parse(size_t blen, int64_t t0, uint16_t n, int64_t *known)
{
    const char *b = s_buf, *e = s_buf + blen;
    const char *arr = find_key(b, e, "prices");
    if (!arr || *arr != '[') return "EPEX Predictor: unerwartete Antwort";
    s_n = 0;
    bool ok = true;
    size_t len;
    const char *v, *p = arr;
    while ((v = arr_next(&p, e, &len, &ok)) != NULL) {
        cJSON *o = cJSON_ParseWithLength(v, len);
        cJSON *tt = cJSON_GetObjectItem(o, "total");
        int64_t t;
        if (cJSON_IsObject(o) && cJSON_IsNumber(tt) &&
            iso_to_unix(cJSON_GetStringValue(cJSON_GetObjectItem(o, "startsAt")), &t) && s_n < PF_MAX_ENT) {
            s_big->ts[s_n] = t;
            s_big->va[s_n] = (float)tt->valuedouble;
            s_n++;
        }
        cJSON_Delete(o);
    }
    if (!ok || s_n == 0) return "EPEX Predictor: unerwartete Antwort";
    compute_spans();
    series_clear(&s_big->wepex, t0);
    for (int i = 0; i < s_n; i++) series_put(&s_big->wepex, s_big->ts[i], s_big->span[i], s_big->va[i]);
    series_cut(&s_big->wepex, n);
    if (!any_finite(&s_big->wepex, 0, slots(t0, local_at(t0, 1, 0))))
        return "EPEX Predictor: keine Preise für heute";

    /* knownUntil: start of the last quarter hour with a real price. */
    *known = 0;
    const char *ku = find_key(b, e, "knownUntil");
    if (ku && *ku == '"') {
        char iso[40];
        size_t k = 0;
        for (ku++; ku < e && *ku != '"' && k < sizeof(iso) - 1; ku++) iso[k++] = *ku;
        iso[k] = '\0';
        int64_t t;
        if (iso_to_unix(iso, &t)) *known = t + EM_SLOT_S;
    }
    return NULL;
}

static void epex_fetch(int64_t now, bool tok)
{
    pf_job_t *j  = &s_epexj;
    int64_t   t0 = local_midnight(now - PF_ROLL_PX);
    int64_t   t1 = local_at(t0, PF_EPEX_DAYS, 0);
    uint16_t  n  = slots(t0, t1);
    char      start[24], url[160], why[80];
    time_t    tt = (time_t)t0;
    struct tm tm;
    gmtime_r(&tt, &tm);
    strftime(start, sizeof(start), "%Y-%m-%dT%H:%M:%SZ", &tm);
    snprintf(url, sizeof(url), EPEX_URL, start, (int)((t1 - t0) / 3600));

    size_t len = 0;
    int    status = 0;
    esp_err_t rc = https_get(&(https_req_t){ .url = url, .timeout_ms = 20000 },
                             s_buf, PF_BUF_CAP, &len, &status);
    j->last_try = now;
    int64_t known = 0;
    const char *bad = rc != ESP_OK ? http_err("EPEX Predictor", rc, status, why, sizeof(why))
                                   : epex_parse(len, t0, n, &known);
    if (bad) {
        job_fail(j, status, bad);
        return;
    }
    job_ok(j, now, t0, true);
    s_big->epex       = s_big->wepex;
    s_big->epex_known = known;
    compose(now, tok);
    int fin = 0;
    for (int i = 0; i < s_big->epex.n; i++) fin += isfinite(s_big->epex.v[i]);
    ESP_LOGI(TAG, "EPEX Predictor: %d prices, %d of %u slots, real until slot %u",
             s_n, fin, s_big->epex.n, s_big->px.known);
}

static void mix_fetch(int64_t now)
{
    pf_job_t *j  = &s_mixj;
    int64_t   t0 = local_midnight(now);
    char      why[80];
    size_t    len = 0;
    int       status = 0;
    esp_err_t rc = https_get(&(https_req_t){ .url = EC_MIX_URL, .timeout_ms = 20000 },
                             s_buf, PF_BUF_CAP, &len, &status);
    j->last_try = now;

    const char *bad = NULL;
    if (rc != ESP_OK) {
        bad = http_err("Energy-Charts", rc, status, why, sizeof(why));
    } else {
        static const char *const keys[4] = { "ren_share", "solar_share",
                                             "wind_onshore_share", "wind_offshore_share" };
        em_series_t *ser[4] = { &s_big->wmix.ren, &s_big->wmix.solar, &s_big->wmix.wind_on, &s_big->wmix.wind_off };
        const char  *e  = s_buf + len;
        int nt = num_array(s_buf, e, "unix_seconds");
        s_n = nt < 0 ? 0 : nt;
        for (int i = 0; i < s_n; i++) s_big->ts[i] = isfinite(s_big->num[i]) ? (int64_t)s_big->num[i] : 0;
        compute_spans();
        uint16_t n = slots(t0, local_at(t0, 1, 0));
        for (int k = 0; k < 4; k++) {
            series_clear(ser[k], t0);
            int nv = num_array(s_buf, e, keys[k]);
            for (int i = 0; i < nv && i < s_n; i++)
                if (s_big->ts[i]) series_put(ser[k], s_big->ts[i], s_big->span[i], (float)s_big->num[i]);
            /* Today, or further when the forecast reaches further. */
            for (int i = EM_MAX_SLOTS - 1; i >= n; i--)
                if (isfinite(ser[k]->v[i])) { n = (uint16_t)(i + 1); break; }
        }
        for (int k = 0; k < 4; k++) series_cut(ser[k], n);
        if (nt < 0) bad = "Energy-Charts: unerwartete Antwort";
        else if (!any_finite(&s_big->wmix.ren, 0, slots(t0, local_at(t0, 1, 0))))
            bad = "Energy-Charts: keine Netzmix-Daten für heute";
    }
    if (bad) {
        job_fail(j, status, bad);
        /* SMARD stands in (smard_fetch): the mix shown is good, the failure
         * is told in the list of sources, not over the numbers. */
        if (s_sm_ok && now - s_sm_ok < 6 * 3600) return;
        portENTER_CRITICAL(&s_mux);
        memcpy(s_big->mix.err, j->err, sizeof(s_big->mix.err));   /* same size, terminated */
        portEXIT_CRITICAL(&s_mux);
        return;
    }
    job_ok(j, now, t0, has_tomorrow(&s_big->wmix.ren, t0));
    s_big->wmix.fetched = now;
    s_big->wmix.err[0]  = '\0';
    snprintf(s_big->wmix.src, sizeof(s_big->wmix.src), "energy-charts");
    portENTER_CRITICAL(&s_mux);
    s_big->mix = s_big->wmix;
    portEXIT_CRITICAL(&s_mux);
    ESP_LOGI(TAG, "grid mix: %u slots", s_big->wmix.ren.n);
}

static void gen_fetch(int64_t now)
{
    /* Sun first: after a restart it shows a minute after the round starts,
     * not five. */
    static const char *const types[3] = { "solar", "wind_onshore", "wind_offshore" };
    em_series_t *ser[3] = { &s_big->wmix.solar_gw, &s_big->wmix.wind_on_gw, &s_big->wmix.wind_off_gw };
    pf_job_t *j  = &s_genj;
    int       k  = s_gen_stage / 2;
    bool      intraday = s_gen_stage % 2;
    int64_t   t0 = local_midnight(now);
    char      url[200], why[80];
    snprintf(url, sizeof(url), EC_GEN_URL, types[k], intraday ? "intraday" : "day-ahead");
    size_t len = 0;
    int    status = 0;
    esp_err_t rc = https_get(&(https_req_t){ .url = url, .timeout_ms = 20000 },
                             s_buf, PF_BUF_CAP, &len, &status);
    j->last_try = now;

    const char *bad = NULL;
    if (rc != ESP_OK) {
        bad = http_err("Energy-Charts", rc, status, why, sizeof(why));
    } else {
        const char *e = s_buf + len;
        int nt = num_array(s_buf, e, "unix_seconds");
        s_n = nt < 0 ? 0 : nt;
        for (int i = 0; i < s_n; i++) s_big->ts[i] = isfinite(s_big->num[i]) ? (int64_t)s_big->num[i] : 0;
        compute_spans();
        if (!intraday) series_clear(ser[k], t0);    /* intraday adds to what day-ahead left */
        int nv = num_array(s_buf, e, "forecast_values");
        uint16_t n = slots(t0, local_at(t0, 1, 0));
        for (int i = 0; i < nv && i < s_n; i++)
            if (s_big->ts[i] && isfinite(s_big->num[i]))
                series_put(ser[k], s_big->ts[i], s_big->span[i], (float)(s_big->num[i] / 1000.0));  /* MW -> GW */
        for (int i = EM_MAX_SLOTS - 1; i >= n; i--)
            if (isfinite(ser[k]->v[i])) { n = (uint16_t)(i + 1); break; }
        series_cut(ser[k], n);
        if (nt < 0 || nv < 0) bad = "Energy-Charts: unerwartete Antwort (Erzeugungsprognose)";
    }
    if (bad) {
        job_fail(j, status, bad);
        ESP_LOGW(TAG, "generation %s %s: %s", types[k], intraday ? "intraday" : "day-ahead", bad);
        return;
    }
    /* Both parts in: publish this type. The day-ahead part alone only when
     * nothing of the type is shown yet (after a restart) -- otherwise it
     * would hide today's intraday values for a minute in the evening. */
    em_series_t *pub = k == 0 ? &s_big->mix.solar_gw : k == 1 ? &s_big->mix.wind_on_gw : &s_big->mix.wind_off_gw;
    portENTER_CRITICAL(&s_mux);
    if (intraday || pub->n == 0) {
        *pub = *ser[k];
        s_big->mix.gen_fetched = now;
    }
    portEXIT_CRITICAL(&s_mux);
    int known = 0;
    for (int i = 0; i < ser[k]->n; i++) known += isfinite(ser[k]->v[i]);
    ESP_LOGI(TAG, "generation %s %s: %d of %u slots known", types[k], intraday ? "intraday" : "day-ahead",
             known, ser[k]->n);
    if (++s_gen_stage >= GEN_STAGES) { /* all in: the job is done */
        s_gen_stage = 0;
        job_ok(j, now, t0, has_tomorrow(&s_big->wmix.solar_gw, t0) && has_tomorrow(&s_big->wmix.wind_on_gw, t0));
    } else {
        j->fails = 0;                  /* the next stage follows at once (spacing permitting) */
    }
}

/* ------------------------------------------------------------ SMARD
 * The Bundesnetzagentur's market data, the stand-in while Energy-Charts is
 * down (2026-12-24/25: its API answered 503 for more than a day). Free, no
 * key. Per quantity one file a week (Monday 00:00 local, named by its unix
 * milliseconds), 672 quarter hours of [ms, MWh], null where nothing is known
 * yet; the forecasts reach to the end of tomorrow. One index tells the
 * weeks, then sun, wind on land, wind at sea and the load, for the week of
 * now and -- on a Sunday afternoon -- the one that starts tomorrow.
 * The shares are computed here: sun and wind over the forecast load. SMARD
 * forecasts neither biomass nor hydro, so "renewable" comes out some points
 * under Energy-Charts' number. */
#define SMARD_INDEX_URL "https://www.smard.de/app/chart_data/%d/DE/index_quarterhour.json"
#define SMARD_FILE_URL  "https://www.smard.de/app/chart_data/%d/DE/%d_DE_quarterhour_%lld.json"
#define PF_SMARD_AFTER  2                  /* failures of an Energy-Charts job before SMARD steps in */
#define PF_REFRESH_SMARD (3 * 3600)
static const int SMARD_ID[4] = { 125, 123, 3791, 411 };   /* forecast: PV, wind onshore, offshore, load */

/* Energy-Charts' mix and generation are asked without an ENTSO-E key, or
 * while ENTSO-E's forecasts fail. */
static bool ecmix_needed(void)
{
    return !en_key() || s_enm.fails >= PF_SMARD_AFTER;
}

static bool smard_needed(void)
{
    return ecmix_needed() && (s_mixj.fails >= PF_SMARD_AFTER || (s_gen_on && s_genj.fails >= PF_SMARD_AFTER));
}

static int64_t smard_due(int64_t now)
{
    if (now < PF_CLOCK_OK) return INT64_MAX;
    if (s_smj.fails) return s_smj.last_try + backoff_s(&s_smj);
    if (s_sm_stage > 0) return now;                    /* a round in progress goes on */
    return s_smj.last_ok ? s_smj.last_ok + PF_REFRESH_SMARD : now;
}

/* One "[ms,value]" pair. false: malformed. A null value: *v = NAN. */
static bool smard_pair(const char *p, size_t len, int64_t *t, double *v)
{
    const char *e = p + len;
    char *end;
    if (len < 5 || *p != '[') return false;
    p = skip_ws(p + 1, e);
    long long ms = strtoll(p, &end, 10);
    if (end == p || end >= e) return false;
    p = skip_ws(end, e);
    if (p >= e || *p != ',') return false;
    p = skip_ws(p + 1, e);
    if (e - p >= 4 && memcmp(p, "null", 4) == 0) { *v = NAN; p += 4; }
    else {
        *v = strtod(p, &end);
        if (end == p || end > e) return false;
        p = end;
    }
    p = skip_ws(p, e);
    if (p >= e || *p != ']') return false;
    *t = (int64_t)(ms / 1000);
    return true;
}

static void mix_publish(int64_t now, int64_t t0, em_series_t *sm, const char *src)
{
    em_series_t *sh = s_big->smsh;
    uint16_t n = slots(t0, local_at(t0, 1, 0));
    for (int k = 0; k < 3; k++)
        for (int i = EM_MAX_SLOTS - 1; i >= n; i--)
            if (isfinite(sm[k].v[i])) { n = (uint16_t)(i + 1); break; }
    for (int k = 0; k < 4; k++) { series_cut(&sm[k], n); series_clear(&sh[k], t0); }
    for (int i = 0; i < n; i++) {
        float load = sm[3].v[i], sun = sm[0].v[i], on = sm[1].v[i], off = sm[2].v[i];
        if (!isfinite(load) || load <= 0.0f) continue;
        float part[4] = { NAN, sun, on, off };
        if (isfinite(sun) && isfinite(on)) part[0] = sun + on + (isfinite(off) ? off : 0.0f);
        for (int k = 0; k < 4; k++) {
            if (!isfinite(part[k])) continue;
            float pct = part[k] / load * 100.0f;
            sh[k].v[i] = pct > 100.0f ? 100.0f : pct < 0.0f ? 0.0f : pct;
        }
    }
    for (int k = 0; k < 4; k++) series_cut(&sh[k], n);
    /* the work copy too: a later publish of Energy-Charts' shares takes the
     * generation along (mix = wmix) and must not blank these */
    s_big->wmix.solar_gw = sm[0]; s_big->wmix.wind_on_gw = sm[1]; s_big->wmix.wind_off_gw = sm[2];
    portENTER_CRITICAL(&s_mux);
    s_big->mix.ren = sh[0]; s_big->mix.solar = sh[1]; s_big->mix.wind_on = sh[2]; s_big->mix.wind_off = sh[3];
    s_big->mix.solar_gw = sm[0]; s_big->mix.wind_on_gw = sm[1]; s_big->mix.wind_off_gw = sm[2];
    s_big->mix.fetched = s_big->mix.gen_fetched = now;
    s_big->mix.err[0] = '\0';
    snprintf(s_big->mix.src, sizeof(s_big->mix.src), "%s", src);
    portEXIT_CRITICAL(&s_mux);
    s_sm_ok = now;
}

static void smard_fetch(int64_t now)
{
    pf_job_t *j  = &s_smj;
    int64_t   t0 = local_midnight(now);
    char      url[160], why[80];
    int       idx = s_sm_stage - 1, w = idx / 4, k = idx % 4;
    if (s_sm_stage == 0) snprintf(url, sizeof(url), SMARD_INDEX_URL, SMARD_ID[0]);
    else snprintf(url, sizeof(url), SMARD_FILE_URL, SMARD_ID[k], SMARD_ID[k], (long long)s_sm_week[w]);
    size_t len = 0;
    int    status = 0;
    esp_err_t rc = https_get(&(https_req_t){ .url = url, .timeout_ms = 20000 },
                             s_buf, PF_BUF_CAP, &len, &status);
    j->last_try = now;

    const char *bad = NULL;
    const char *e = s_buf + len;
    bool ok = true;
    size_t vl;
    const char *v;
    if (rc != ESP_OK) {
        /* the week that starts tomorrow may not exist yet for every quantity */
        if (s_sm_stage > 0 && w == 1 && status == 404) goto next;
        bad = http_err("SMARD", rc, status, why, sizeof(why));
    } else if (s_sm_stage == 0) {
        const char *p = find_key(s_buf, e, "timestamps");
        int64_t cur = 0, nxt = 0;
        if (!p || *p != '[') ok = false;
        while (ok && (v = arr_next(&p, e, &vl, &ok)) != NULL) {
            long long ms = strtoll(v, NULL, 10);
            if (ms <= now * 1000LL) cur = ms;
            else if (!nxt) nxt = ms;
        }
        if (!ok || !cur) bad = "SMARD: unerwartete Antwort (Wochenliste)";
        else {
            s_sm_week[0] = cur; s_sm_week[1] = nxt;
            /* next week's file only when tomorrow lies in it */
            s_sm_weeks = (nxt && nxt / 1000 < local_at(t0, 2, 0)) ? 2 : 1;
            for (int i = 0; i < 4; i++) series_clear(&s_big->sm[i], t0);
        }
    } else {
        const char *p = find_key(s_buf, e, "series");
        int got = 0;
        if (!p || *p != '[') ok = false;
        while (ok && (v = arr_next(&p, e, &vl, &ok)) != NULL) {
            int64_t t; double mwh;
            if (!smard_pair(v, vl, &t, &mwh)) { ok = false; break; }
            if (!isfinite(mwh)) continue;
            series_put(&s_big->sm[k], t, EM_SLOT_S, (float)(mwh * 4.0 / 1000.0));   /* MWh per 15 min -> GW */
            got++;
        }
        if (!ok) bad = "SMARD: unerwartete Antwort";
        (void)got;
    }
    if (bad) {
        job_fail(j, status, bad);
        return;
    }
next:
    j->fails = 0;
    if (++s_sm_stage <= 4 * s_sm_weeks) return;        /* the next file at the next tick */
    s_sm_stage = 0;
    if (!any_finite(&s_big->sm[0], 0, slots(t0, local_at(t0, 1, 0))) ||
        !any_finite(&s_big->sm[1], 0, slots(t0, local_at(t0, 1, 0)))) {
        job_fail(j, 0, "SMARD: keine Prognose f\xc3\xbcr heute");
        return;
    }
    mix_publish(now, t0, s_big->sm, "smard");
    job_ok(j, now, t0, has_tomorrow(&s_big->sm[0], t0) && has_tomorrow(&s_big->sm[1], t0));
    ESP_LOGI(TAG, "SMARD stands in for Energy-Charts: %u slots", s_big->sm[0].n);
}

/* ------------------------------------------------------------ ENTSO-E
 * The Transparency Platform of the European grid operators, with the
 * operator's own key ("security token", free, by e-mail request). It is
 * where the numbers of the others come from:
 *   A44  day-ahead prices of the bidding zone DE-LU, quarter hours since
 *        October 2025, EUR/MWh -- the exchange price, as from Energy-Charts.
 *   A69  generation forecast for sun, wind on land and at sea, day-ahead
 *        (A01) and intraday (A40), MW per quarter hour.
 *   A65  load forecast, day-ahead, MW per quarter hour.
 * No price FORECAST: beyond the auction's result the EPEX Predictor stays.
 * The shares are computed as for SMARD (mix_publish): sun and wind over the
 * forecast load, no biomass or hydro.
 *
 * The answers are XML: <TimeSeries> with <Period>s of <Point>s, each a
 * position (from 1) on the period's resolution. A point may be left out when
 * its value repeats the one before (curve type A03): a value lasts until the
 * next point or the period's end. Walked as text, like the JSON. */
static const char *mem_find(const char *p, const char *e, const char *s, size_t n)
{
    for (; p && p + n <= e; p++)
        if (*p == *s && memcmp(p, s, n) == 0) return p;
    return NULL;
}

/* The next <tag>...</tag> in [p, e): its content in *v / *len. Returns the
 * position behind the closing tag, NULL when there is none. */
static const char *xml_elem(const char *p, const char *e, const char *tag, const char **v, size_t *len)
{
    char open[72], close[72];
    int  no = snprintf(open, sizeof(open), "<%s", tag);
    int  nc = snprintf(close, sizeof(close), "</%s>", tag);
    if (no >= (int)sizeof(open) || nc >= (int)sizeof(close)) return NULL;
    for (;;) {
        p = mem_find(p, e, open, (size_t)no);
        if (!p) return NULL;
        p += no;
        if (p < e && (*p == '>' || *p == ' ')) break;       /* else a longer name */
    }
    while (p < e && *p != '>') p++;
    if (p >= e) return NULL;
    p++;
    const char *c = mem_find(p, e, close, (size_t)nc);
    if (!c) return NULL;
    *v   = p;
    *len = (size_t)(c - p);
    return c + nc;
}

static bool xml_num(const char *p, const char *e, const char *tag, double *out)
{
    const char *v;
    size_t      len;
    char        tmp[32], *end;
    if (!xml_elem(p, e, tag, &v, &len) || len == 0 || len >= sizeof(tmp)) return false;
    memcpy(tmp, v, len);
    tmp[len] = '\0';
    double d = strtod(tmp, &end);
    if (end == tmp || !isfinite(d)) return false;
    *out = d;
    return true;
}

/* "2026-10-20T22:00Z" -- UTC, minutes, no seconds. */
static bool en_time(const char *s, size_t len, int64_t *out)
{
    int y = 0, mo = 0, d = 0, h = 0, mi = 0;
    if (len != 17 || s[16] != 'Z' || !digits(s, 4, &y) || s[4] != '-' || !digits(s + 5, 2, &mo) || s[7] != '-' ||
        !digits(s + 8, 2, &d) || s[10] != 'T' || !digits(s + 11, 2, &h) || s[13] != ':' || !digits(s + 14, 2, &mi))
        return false;
    if (mo < 1 || mo > 12 || d < 1 || d > 31 || h > 23 || mi > 59) return false;
    *out = days_from_civil(y, mo, d) * 86400 + h * 3600 + mi * 60;
    return true;
}

static int32_t en_res(const char *v, size_t len)
{
    if (len == 5 && !memcmp(v, "PT15M", 5)) return 900;
    if (len == 5 && !memcmp(v, "PT30M", 5)) return 1800;
    if ((len == 5 && !memcmp(v, "PT60M", 5)) || (len == 4 && !memcmp(v, "PT1H", 4))) return 3600;
    return 0;
}

/* v for the slots of [t, t1). With a rank (prices), a slot keeps the value
 * of the better -- lower -- rank; s_big->span holds the rank per slot. */
static void en_put(em_series_t *s, int64_t t, int64_t t1, float v, int32_t rank)
{
    if (!isfinite(v)) return;
    for (t = em_slot_floor(t); t < t1; t += EM_SLOT_S) {
        if (t < s->t0) continue;
        int64_t i = (t - s->t0) / EM_SLOT_S;
        if (i >= EM_MAX_SLOTS) return;
        if (rank && isfinite(s->v[i]) && s_big->span[i] <= rank) continue;
        s->v[i] = v;
        if (rank) s_big->span[i] = rank;
    }
}

enum { EN_PRICE, EN_GEN, EN_LOAD };

/* The answer in s_buf onto the grid: prices (ct/kWh) into wpx.energy, the
 * generation by type and the load (GW) into s_big->en[]. The targets were
 * cleared by the caller; what an answer does not cover stays as it was (the
 * intraday forecast overwrites the day-ahead one where it has values).
 * Returns the number of values taken, -1 when the answer is malformed.
 *
 * Prices: only the day-ahead auction (contract type A01). Where a quarter
 * hour is in more than one series, the finer resolution wins, then the lower
 * "classification sequence" (1 = the single day-ahead coupling's result). */
static int en_parse(size_t blen, int kind)
{
    const char *p = s_buf, *e = s_buf + blen, *ts, *v;
    const char *valtag = kind == EN_PRICE ? "price.amount" : "quantity";
    size_t      tl, vl;
    int         pts = 0;
    while ((p = xml_elem(p, e, "TimeSeries", &ts, &tl)) != NULL) {
        const char *te = ts + tl, *hdr = mem_find(ts, te, "<Period", 7);
        if (!hdr) continue;
        em_series_t *dst;
        double       seq = 1.0;
        float        scale = 0.001f;                        /* MW -> GW */
        if (kind == EN_PRICE) {
            if (xml_elem(ts, hdr, "contract_MarketAgreement.type", &v, &vl) && !(vl == 3 && !memcmp(v, "A01", 3)))
                continue;
            xml_num(ts, hdr, "classificationSequence_AttributeInstanceComponent.position", &seq);
            dst   = &s_big->wpx.energy;
            scale = 0.1f;                                   /* EUR/MWh -> ct/kWh */
        } else if (kind == EN_LOAD) {
            dst = &s_big->en[3];
        } else {
            if (!xml_elem(ts, hdr, "psrType", &v, &vl) || vl != 3) continue;
            int k = !memcmp(v, "B16", 3) ? 0 : !memcmp(v, "B19", 3) ? 1 : !memcmp(v, "B18", 3) ? 2 : -1;
            if (k < 0) continue;                            /* sun, wind on land, wind at sea */
            dst = &s_big->en[k];
        }
        const char *q = ts, *pd;
        size_t      pl;
        while ((q = xml_elem(q, te, "Period", &pd, &pl)) != NULL) {
            const char *pe = pd + pl, *first = mem_find(pd, pe, "<Point", 6);
            int64_t     start, end;
            if (!first) continue;
            if (!xml_elem(pd, first, "start", &v, &vl) || !en_time(v, vl, &start)) return -1;
            if (!xml_elem(pd, first, "end", &v, &vl) || !en_time(v, vl, &end)) return -1;
            if (!xml_elem(pd, pe, "resolution", &v, &vl)) return -1;
            int32_t res = en_res(v, vl);
            if (!res || end <= start) continue;
            int32_t rank = kind == EN_PRICE ? res * 16 + (seq < 1.0 ? 1 : seq > 15.0 ? 15 : (int32_t)seq) : 0;
            int64_t npos = (end - start) / res, prev = 0;
            float   pv   = NAN;
            const char *r = first, *pt;
            size_t      ptl;
            while ((r = xml_elem(r, pe, "Point", &pt, &ptl)) != NULL) {
                double pos, val = NAN;
                if (!xml_num(pt, pt + ptl, "position", &pos) || pos < 1.0 || pos > (double)npos ||
                    (int64_t)pos <= prev)
                    return -1;
                bool has = xml_num(pt, pt + ptl, valtag, &val);
                if (prev) en_put(dst, start + (prev - 1) * res, start + ((int64_t)pos - 1) * res, pv, rank);
                prev = (int64_t)pos;
                pv   = has ? (float)val * scale : NAN;
                pts += has;
            }
            if (prev) en_put(dst, start + (prev - 1) * res, end, pv, rank);
        }
    }
    return pts;
}

/* An answer without data is an "Acknowledgement" saying so, not an error of
 * the transport. */
static bool en_no_data(size_t blen)
{
    return mem_find(s_buf, s_buf + blen, "No matching data", 16) != NULL;
}

static esp_err_t en_get(const char *query, int64_t t0, size_t *len, int *status)
{
    char      a[16], b[16], url[288];
    time_t    ta = (time_t)t0, tb = (time_t)local_at(t0, 2, 0);
    struct tm tm;
    gmtime_r(&ta, &tm);
    strftime(a, sizeof(a), "%Y%m%d%H%M", &tm);
    gmtime_r(&tb, &tm);
    strftime(b, sizeof(b), "%Y%m%d%H%M", &tm);
    snprintf(url, sizeof(url), EN_URL, query, a, b, s_cfg.entsoe_token);
    /* XML asked for by name: to "Accept: application/json" (https_get's
     * default) the platform answers 200 with a JSON of its own making --
     * build 460 read that as "unerwartete Antwort" (2026-12-31). */
    return https_get(&(https_req_t){ .url = url, .timeout_ms = 20000, .accept = "application/xml" },
                     s_buf, PF_BUF_CAP, len, status);
}

static const char *en_http_err(esp_err_t rc, int status, char *out, size_t len)
{
    if (status == 401 || status == 403) return "ENTSO-E: Schl\xc3\xbcssel ung\xc3\xbcltig";
    return http_err("ENTSO-E", rc, status, out, len);
}

static void en_price_fetch(int64_t now, bool tok)
{
    pf_job_t *j  = &s_enp;
    int64_t   t0 = local_midnight(now);
    char      why[80];
    size_t    len = 0;
    int       status = 0;
    esp_err_t rc = en_get("documentType=A44&in_Domain=" EN_ZONE "&out_Domain=" EN_ZONE, t0, &len, &status);
    j->last_try = now;

    bool tomorrow = false;
    const char *bad = NULL;
    if (rc != ESP_OK) {
        bad = en_http_err(rc, status, why, sizeof(why));
    } else {
        em_series_t *tot = &s_big->wpx.total, *en = &s_big->wpx.energy;
        series_clear(tot, t0);
        series_clear(en, t0);
        s_n = en_parse(len, EN_PRICE);
        /* No end price here either: VAT on the exchange part plus the fees
         * Tibber last showed us (a NAN stays a NAN). */
        for (int i = 0; i < EM_MAX_SLOTS; i++) tot->v[i] = en->v[i] * PF_VAT + s_offset;
        if (s_n < 0 || (s_n == 0 && !en_no_data(len))) bad = "ENTSO-E: unerwartete Antwort";
        else if (!prices_finish(t0, tot, en, &tomorrow)) bad = "ENTSO-E: keine Preise f\xc3\xbcr heute";
    }
    if (bad) {
        job_fail(j, status, bad);
        publish_err(tok);
        return;
    }
    job_ok(j, now, t0, tomorrow);
    publish_px(now, "entsoe", tomorrow, tok);
    ESP_LOGI(TAG, "ENTSO-E: %d prices, %u slots, tomorrow %s, +%.2f ct %s",
             s_n, s_big->wpx.total.n, tomorrow ? "yes" : "no", (double)s_offset,
             s_offset_learned ? "(from Tibber)" : "(default)");
}

/* Wind, sun and load: three requests, one per tick. A round that fails
 * resumes at the failed request. */
static void en_mix_fetch(int64_t now)
{
    static const char *const query[EN_STAGES] = {
        "documentType=A69&processType=A01&in_Domain=" EN_ZONE,
        "documentType=A69&processType=A40&in_Domain=" EN_ZONE,
        "documentType=A65&processType=A01&outBiddingZone_Domain=" EN_ZONE,
    };
    pf_job_t    *j  = &s_enm;
    em_series_t *en = s_big->en;
    int64_t      t0 = local_midnight(now);
    char         why[80];
    size_t       len = 0;
    int          status = 0;
    if (s_enm_stage && en[0].t0 != t0) s_enm_stage = 0;    /* midnight passed mid-round: start over */
    int          st = s_enm_stage;
    esp_err_t rc = en_get(query[st], t0, &len, &status);
    j->last_try = now;

    const char *bad = NULL;
    if (rc != ESP_OK) {
        bad = en_http_err(rc, status, why, sizeof(why));
    } else {
        if (st == 0) for (int k = 0; k < 4; k++) series_clear(&en[k], t0);
        int n = en_parse(len, st == 2 ? EN_LOAD : EN_GEN);
        if (n < 0 || (n == 0 && !en_no_data(len))) bad = "ENTSO-E: unerwartete Antwort";
        else if (n == 0 && st == 0) bad = "ENTSO-E: keine Erzeugungsprognose";
        else if (n == 0 && st == 2) bad = "ENTSO-E: keine Lastprognose";
        /* no intraday forecast (yet) is no failure: the day-ahead one stands */
    }
    if (bad) {
        job_fail(j, status, bad);
        return;
    }
    j->fails = 0;
    if (++s_enm_stage < EN_STAGES) return;                 /* the next request at the next tick */
    s_enm_stage = 0;
    int i1 = slots(t0, local_at(t0, 1, 0));
    if (!any_finite(&en[0], 0, i1) || !any_finite(&en[1], 0, i1) || !any_finite(&en[3], 0, i1)) {
        job_fail(j, 0, "ENTSO-E: keine Prognose f\xc3\xbcr heute");
        return;
    }
    mix_publish(now, t0, en, "entsoe");
    job_ok(j, now, t0, has_tomorrow(&en[0], t0) && has_tomorrow(&en[1], t0));
    ESP_LOGI(TAG, "ENTSO-E: wind, sun and load, %u slots", en[0].n);
}

/* ------------------------------------------------------------ day roll
 * At 00:05 yesterday's "tomorrow" becomes today: move the published prices
 * so slot 0 is today's midnight again. The schedule re-fetches right after;
 * should that fail, the shifted prices keep the planner going. */
static void roll_series(em_series_t *s, int64_t day)
{
    if (!s->n || s->t0 >= day) return;
    int64_t k = (day - s->t0) / EM_SLOT_S;
    uint16_t n = k >= s->n ? 0 : (uint16_t)(s->n - k);
    if (n) memmove(s->v, s->v + k, n * sizeof(float));
    for (int i = n; i < EM_MAX_SLOTS; i++) s->v[i] = NAN;
    s->t0 = day;
    s->n  = n;
}

static void roll_set(price_set_t *p, int64_t day)
{
    if (!p->total.n || p->total.t0 >= day) return;
    int64_t  k  = (day - p->total.t0) / EM_SLOT_S;
    p->known    = k >= p->known ? 0 : (uint16_t)(p->known - k);
    roll_series(&p->total, day);
    roll_series(&p->energy, day);
    p->tomorrow = false;
}

static void day_roll(int64_t now)
{
    int64_t day = local_midnight(now - PF_ROLL_PX);
    roll_set(&s_big->firm, day);                 /* task-only parts */
    roll_set(&s_big->ecp, day);
    roll_series(&s_big->epex, day);
    portENTER_CRITICAL(&s_mux);
    if (s_big->px.total.n && s_big->px.total.t0 < day) s_px_rev++;   /* the series moves */
    roll_set(&s_big->px, day);
    portEXIT_CRITICAL(&s_mux);
}

/* ------------------------------------------------------------ public */
void price_feed_tick(int64_t now)
{
    if (now < PF_CLOCK_OK) return;          /* no clock, no day, no schedule */
    if (!s_big) {
        pf_big_t *b = PF_BIG_ALLOC(sizeof(pf_big_t));
        if (!b) {
            ESP_LOGE(TAG, "no %u bytes PSRAM for the state", (unsigned)sizeof(pf_big_t));
            return;
        }
        portENTER_CRITICAL(&s_mux);
        s_big = b;
        portEXIT_CRITICAL(&s_mux);
    }
    day_roll(now);
    em_cfg_get(&s_cfg);
    bool tok = s_cfg.tibber_token[0] != '\0';

    /* One request per tick: each can block up to its timeout, and the
     * energy manager task has other work in between. */
    /* EPEX switched on or off: the published prices change without a fetch. */
    if (s_epex_seen != s_cfg.epex_off && (s_big->firm.total.n || s_big->ecp.total.n || s_big->epex.n)) compose(now, tok);

    enum { PF_NONE, PF_TIB, PF_ENP, PF_EC, PF_EPEX, PF_ENM, PF_MIX, PF_GEN, PF_SMARD } what = PF_NONE;
    bool fpx = s_force_px, fmix = s_force_mix, fep = s_force_epex;
    bool ec_ok = !s_ec_last || now - s_ec_last >= PF_EC_SPACING;
    /* a generation round in progress continues without waiting 3 h */
    bool gen_go = s_gen_stage > 0 ? now >= s_genj.last_try + (s_genj.fails ? backoff_s(&s_genj) : 0)
                                  : now >= (fmix ? forced_due(&s_genj, now) : gen_due(&s_genj, now));
    bool key = en_key(), ecmix = ecmix_needed();
    /* ENTSO-E's round of three goes on like the generation's */
    bool enm_go = key && (s_enm_stage > 0 ? now >= s_enm.last_try + (s_enm.fails ? backoff_s(&s_enm) : 0)
                                          : now >= (fmix ? forced_due(&s_enm, now) : mix_due(&s_enm, now)));
    if (tok && now >= (fpx ? forced_due(&s_tib, now) : price_due(&s_tib, now)))
        what = PF_TIB;
    else if (key && xchg_needed(tok, now) && now >= (fpx ? forced_due(&s_enp, now) : price_due(&s_enp, now)))
        what = PF_ENP;
    else if (ec_ok && ec_needed(tok, now) && now >= (fpx ? forced_due(&s_ec, now) : ec_due(&s_ec, now)))
        what = PF_EC;
    else if (!s_cfg.epex_off && now >= (fep ? forced_due(&s_epexj, now) : epex_due(&s_epexj, now, false)))
        what = PF_EPEX;
    else if (enm_go)
        what = PF_ENM;
    else if (ec_ok && ecmix && now >= (fmix ? forced_due(&s_mixj, now) : mix_due(&s_mixj, now)))
        what = PF_MIX;
    else if (ec_ok && s_gen_on && (ecmix || s_gen_stage > 0) && gen_go)
        what = PF_GEN;
    else if (smard_needed() && now >= smard_due(now))
        what = PF_SMARD;
    if (what == PF_NONE) return;
    if (what == PF_EC || what == PF_MIX || what == PF_GEN) s_ec_last = now;

    s_buf = PF_BUF_ALLOC(PF_BUF_CAP);
    if (!s_buf) {
        ESP_LOGE(TAG, "no %u bytes PSRAM for the answer", (unsigned)PF_BUF_CAP);
        return;
    }
    switch (what) {
    case PF_TIB: s_force_px = false;  tibber_fetch(now, tok);   break;
    case PF_ENP: s_force_px = false;  en_price_fetch(now, tok); break;
    case PF_ENM: s_force_mix = false; en_mix_fetch(now);        break;
    case PF_EC:  s_force_px = false;  ec_price_fetch(now, tok); break;
    case PF_EPEX: s_force_epex = false; epex_fetch(now, tok);  break;
    case PF_MIX: s_force_mix = false; mix_fetch(now);           break;
    case PF_GEN: gen_fetch(now);                                 break;
    case PF_SMARD: smard_fetch(now);                             break;
    default: break;
    }
    PF_BUF_FREE(s_buf);
    s_buf = NULL;
}

void price_feed_request(void)
{
    s_force_px   = true;
    s_force_mix  = true;
    s_force_epex = true;
}

void price_feed_get(price_set_t *out)
{
    portENTER_CRITICAL(&s_mux);
    if (s_big) *out = s_big->px;
    else       memset(out, 0, sizeof(*out));
    portEXIT_CRITICAL(&s_mux);
}

uint32_t price_feed_rev(void)
{
    portENTER_CRITICAL(&s_mux);
    uint32_t r = s_px_rev;
    portEXIT_CRITICAL(&s_mux);
    return r;
}

void price_feed_get_mix(grid_mix_t *out)
{
    portENTER_CRITICAL(&s_mux);
    if (s_big) *out = s_big->mix;
    else       memset(out, 0, sizeof(*out));
    portEXIT_CRITICAL(&s_mux);
}

void price_feed_sources(int64_t now, pf_src_t out[PF_SRC_N])
{
    pf_job_t j[PF_SRC_N];
    bool tok = s_cfg.tibber_token[0] != '\0';
    portENTER_CRITICAL(&s_mux);
    j[PF_SRC_TIBBER] = s_tib; j[PF_SRC_EC_PRICE] = s_ec; j[PF_SRC_MIX] = s_mixj; j[PF_SRC_GEN] = s_genj;
    j[PF_SRC_EPEX] = s_epexj; j[PF_SRC_SMARD] = s_smj; j[PF_SRC_EN_PRICE] = s_enp; j[PF_SRC_EN_MIX] = s_enm;
    int stage = s_gen_stage, sm_stage = s_sm_stage, en_stage = s_enm_stage;
    bool key = en_key(), ecmix = ecmix_needed();
    portEXIT_CRITICAL(&s_mux);
    for (int i = 0; i < PF_SRC_N; i++) {
        pf_src_t *o = &out[i];
        memset(o, 0, sizeof(*o));
        o->last_try = j[i].last_try; o->last_ok = j[i].last_ok;
        o->fails = j[i].fails; o->r429 = j[i].r429; o->tomorrow = j[i].tomorrow;
        snprintf(o->err, sizeof(o->err), "%s", j[i].err);
    }
    out[PF_SRC_TIBBER].used   = tok;
    out[PF_SRC_EC_PRICE].used = ec_needed(tok, now) || s_ec.last_try;
    /* Not asked any more since ENTSO-E took over: an old failure of
     * Energy-Charts is not a source that is down. */
    out[PF_SRC_MIX].used      = ecmix || (j[PF_SRC_MIX].last_try && !j[PF_SRC_MIX].fails);
    out[PF_SRC_GEN].used      = s_gen_on && (ecmix || (j[PF_SRC_GEN].last_try && !j[PF_SRC_GEN].fails));
    out[PF_SRC_EN_PRICE].used = key;
    out[PF_SRC_EN_MIX].used   = key;
    out[PF_SRC_EN_MIX].stage  = (uint8_t)en_stage;
    out[PF_SRC_GEN].stage     = (uint8_t)stage;
    out[PF_SRC_EPEX].used     = !s_cfg.epex_off;
    out[PF_SRC_SMARD].used    = smard_needed() || j[PF_SRC_SMARD].last_try;
    out[PF_SRC_SMARD].stage   = (uint8_t)sm_stage;
    if (now >= PF_CLOCK_OK) {
        if (tok) out[PF_SRC_TIBBER].next = price_due(&j[PF_SRC_TIBBER], now);
        if (ec_needed(tok, now)) out[PF_SRC_EC_PRICE].next = ec_due(&j[PF_SRC_EC_PRICE], now);
        if (ecmix) out[PF_SRC_MIX].next = mix_due(&j[PF_SRC_MIX], now);
        if (key && xchg_needed(tok, now)) out[PF_SRC_EN_PRICE].next = price_due(&j[PF_SRC_EN_PRICE], now);
        if (key) out[PF_SRC_EN_MIX].next = en_stage > 0 ? j[PF_SRC_EN_MIX].last_try
                                                          + (j[PF_SRC_EN_MIX].fails ? backoff_s(&j[PF_SRC_EN_MIX]) : 0)
                                                        : mix_due(&j[PF_SRC_EN_MIX], now);
        out[PF_SRC_EPEX].next = epex_due(&j[PF_SRC_EPEX], now, s_cfg.epex_off);
        if (ecmix || stage > 0) out[PF_SRC_GEN].next = stage > 0 ? j[PF_SRC_GEN].last_try + PF_EC_SPACING
                                           + (j[PF_SRC_GEN].fails ? backoff_s(&j[PF_SRC_GEN]) : 0)
                                         : gen_due(&j[PF_SRC_GEN], now);
        if (smard_needed()) out[PF_SRC_SMARD].next = smard_due(now);
        for (int i = 0; i < PF_SRC_N; i++)
            if (out[i].next == INT64_MAX) out[i].next = 0;
            else if (out[i].next && out[i].next < now) out[i].next = now;   /* due: at the next turn */
    }
}

float price_feed_offset_ct(bool *learned)
{
    if (learned) *learned = s_offset_learned;
    return s_offset;
}
