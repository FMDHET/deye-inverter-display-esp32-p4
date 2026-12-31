#include "harness.h"
#include "fakes.h"

#include <stdlib.h>
#include <time.h>

/* The price feed decides on its own when to call out to Tibber and
 * Energy-Charts, and the planner trusts what comes back. What matters here:
 * the numbers land in the right quarter hour (offsets in the timestamps,
 * hourly answers, the 100-slot DST day), errors become a text instead of
 * garbage prices, and the schedule leaves rate-limited APIs alone. */

/* No heap_caps on the host. */
#define PF_BUF_ALLOC(n) malloc(n)
#define PF_BUF_FREE(p)  free(p)
#define PF_BIG_ALLOC(n) calloc(1, (n))
#include "price_feed.c"

/* ----------------------------------------------------------- fakes
 * https_get answers from a queue of canned responses; an empty queue is
 * "no connection" (status 0), like the real one without network; status -1
 * is "postponed for lack of internal RAM". Like the
 * real one it hands over the body for a non-200 status as well. */
typedef struct {
    int         status;
    const char *body;
} fresp_t;
static fresp_t f_q[16];
static int     f_qn, f_qi, f_calls;
static char    f_url[256], f_auth[128], f_post[512], f_accept[32];

static void f_push(int status, const char *body)
{
    f_q[f_qn].status = status;
    f_q[f_qn].body   = body;
    f_qn++;
}

esp_err_t https_get(const https_req_t *rq, char *buf, size_t cap, size_t *len, int *status)
{
    f_calls++;
    snprintf(f_url, sizeof(f_url), "%s", rq->url);
    snprintf(f_auth, sizeof(f_auth), "%s", rq->auth_bearer ? rq->auth_bearer : "");
    snprintf(f_post, sizeof(f_post), "%s", rq->post_json ? rq->post_json : "");
    snprintf(f_accept, sizeof(f_accept), "%s", rq->accept ? rq->accept : "");
    *len = 0; *status = 0; buf[0] = '\0';
    if (f_qi >= f_qn) return ESP_FAIL;
    fresp_t r = f_q[f_qi++];
    if (r.status < 0) return ESP_ERR_NO_MEM;    /* postponed: RAM too low */
    size_t  n = strlen(r.body);
    *status = r.status;
    if (n >= cap) {
        memcpy(buf, r.body, cap - 1);
        buf[cap - 1] = '\0';
        *len = cap - 1;
        return ESP_ERR_INVALID_SIZE;
    }
    memcpy(buf, r.body, n + 1);
    *len = n;
    return r.status == 200 ? ESP_OK : ESP_FAIL;
}

static em_cfg_t f_cfg;
void em_cfg_get(em_cfg_t *out) { *out = f_cfg; }

/* ----------------------------------------------------------- helpers */
static int64_t lt(int y, int mo, int d, int h, int mi)
{
    struct tm tm = { .tm_year = y - 1900, .tm_mon = mo - 1, .tm_mday = d,
                     .tm_hour = h, .tm_min = mi, .tm_isdst = -1 };
    return (int64_t)mktime(&tm);
}

/* ISO-8601 with the local offset, the way Tibber writes it. */
static void iso(int64_t t, char *out, size_t cap)
{
    time_t tt = (time_t)t;
    struct tm tm;
    localtime_r(&tt, &tm);
    long off = tm.tm_gmtoff;
    snprintf(out, cap, "%04d-%02d-%02dT%02d:%02d:%02d.000%c%02ld:%02ld",
             tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec,
             off < 0 ? '-' : '+', labs(off) / 3600, (labs(off) % 3600) / 60);
}

/* today: n0 entries from t0, tomorrow: n1 entries from t1, `step` seconds
 * apart. Prices today 0.25 + i/1000 (energy 0.10 + i/1000) EUR/kWh,
 * tomorrow 0.30 + i/1000 (0.15 + i/1000). */
static char *tibber_body(char *o, size_t cap, int64_t t0, int n0, int64_t t1, int n1,
                         int step, bool null_home_first)
{
    size_t p = 0;
    p += snprintf(o + p, cap - p, "{\"data\":{\"viewer\":{\"homes\":[%s"
                  "{\"id\":\"b\",\"currentSubscription\":{\"priceInfo\":{\"today\":[",
                  null_home_first ? "{\"id\":\"a\",\"currentSubscription\":null}," : "");
    char ts[40];
    for (int i = 0; i < n0; i++) {
        iso(t0 + (int64_t)i * step, ts, sizeof(ts));
        p += snprintf(o + p, cap - p, "%s{\"total\":%.4f,\"energy\":%.4f,\"startsAt\":\"%s\"}",
                      i ? "," : "", 0.25 + i / 1000.0, 0.10 + i / 1000.0, ts);
    }
    p += snprintf(o + p, cap - p, "],\"tomorrow\":[");
    for (int i = 0; i < n1; i++) {
        iso(t1 + (int64_t)i * step, ts, sizeof(ts));
        p += snprintf(o + p, cap - p, "%s{\"total\":%.4f,\"energy\":%.4f,\"startsAt\":\"%s\"}",
                      i ? "," : "", 0.30 + i / 1000.0, 0.15 + i / 1000.0, ts);
    }
    snprintf(o + p, cap - p, "]}}}]}}}");
    return o;
}

/* Energy-Charts /price: every 7th value null. */
static char *ec_body(char *o, size_t cap, int64_t t0, int n, int step)
{
    size_t p = snprintf(o, cap, "{\"license_info\":\"CC BY 4.0\",\"unix_seconds\":[");
    for (int i = 0; i < n; i++)
        p += snprintf(o + p, cap - p, "%s%lld", i ? "," : "", (long long)(t0 + (int64_t)i * step));
    p += snprintf(o + p, cap - p, "],\"price\":[");
    for (int i = 0; i < n; i++) {
        if (i % 7 == 3) p += snprintf(o + p, cap - p, "%snull", i ? "," : "");
        else            p += snprintf(o + p, cap - p, "%s%.2f", i ? "," : "", 100.0 + i);
    }
    snprintf(o + p, cap - p, "],\"unit\":\"EUR / MWh\",\"deprecated\":false}");
    return o;
}

/* ren_share_forecast: ren 40 + i/10 %, solar i/10, wind on 30, wind off 5;
 * ren is null at slot 10. */
static char *mix_body(char *o, size_t cap, int64_t t0, int n)
{
    static const char *keys[4] = { "ren_share", "solar_share", "wind_onshore_share",
                                   "wind_offshore_share" };
    size_t p = snprintf(o, cap, "{\"unix_seconds\":[");
    for (int i = 0; i < n; i++)
        p += snprintf(o + p, cap - p, "%s%lld", i ? "," : "", (long long)(t0 + (int64_t)i * 900));
    p += snprintf(o + p, cap - p, "]");
    for (int k = 0; k < 4; k++) {
        p += snprintf(o + p, cap - p, ",\"%s\":[", keys[k]);
        for (int i = 0; i < n; i++) {
            double v = k == 0 ? 40 + i / 10.0 : k == 1 ? i / 10.0 : k == 2 ? 30 : 5;
            if (k == 0 && i == 10) p += snprintf(o + p, cap - p, "%snull", i ? "," : "");
            else                   p += snprintf(o + p, cap - p, "%s%.1f", i ? "," : "", v);
        }
        p += snprintf(o + p, cap - p, "]");
    }
    snprintf(o + p, cap - p, ",\"substitute\":false}");
    return o;
}

static char b1[64 * 1024], b2[64 * 1024], b3[64 * 1024];

/* ---- ENTSO-E: XML as the Transparency Platform writes it ---- */
static size_t en_head(char *o, size_t cap)
{
    return snprintf(o, cap, "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
                    "<Publication_MarketDocument xmlns=\"urn:iec62325.351:tc57wg16:451-3:publicationdocument:7:3\">\n"
                    "  <mRID>abc</mRID>\n  <period.timeInterval>\n    <start>2026-10-20T22:00Z</start>\n"
                    "    <end>2026-10-22T22:00Z</end>\n  </period.timeInterval>\n");
}

static void en_utc(int64_t t, char *out, size_t cap)
{
    time_t tt = (time_t)t;
    struct tm tm;
    gmtime_r(&tt, &tm);
    strftime(out, cap, "%Y-%m-%dT%H:%MZ", &tm);
}

/* One <TimeSeries> with one <Period> of n positions from t, `res` seconds
 * each; value base + i * step. skip > 0: every skip-th point (from the 2nd)
 * is left out, as curve type A03 does with a repeated value. `hdr` goes into
 * the series' head, `tag` names the value. */
static size_t en_series(char *o, size_t cap, const char *hdr, const char *tag, int64_t t, int n, int res,
                        double base, double step, int skip)
{
    char a[24], b[24];
    en_utc(t, a, sizeof(a));
    en_utc(t + (int64_t)n * res, b, sizeof(b));
    size_t p = snprintf(o, cap, "  <TimeSeries>\n    <mRID>1</mRID>\n%s    <curveType>A03</curveType>\n"
                        "    <Period>\n      <timeInterval>\n        <start>%s</start>\n        <end>%s</end>\n"
                        "      </timeInterval>\n      <resolution>%s</resolution>\n",
                        hdr, a, b, res == 900 ? "PT15M" : "PT60M");
    for (int i = 0; i < n; i++) {
        if (skip && i && i % skip == 0) continue;
        p += snprintf(o + p, cap - p, "      <Point>\n        <position>%d</position>\n        <%s>%.2f</%s>\n"
                      "      </Point>\n", i + 1, tag, base + i * step, tag);
    }
    p += snprintf(o + p, cap - p, "    </Period>\n  </TimeSeries>\n");
    return p;
}

#define EN_PX_HDR "    <auction.type>A01</auction.type>\n    <businessType>A62</businessType>\n" \
                  "    <in_Domain.mRID codingScheme=\"A01\">10Y1001A1001A82H</in_Domain.mRID>\n" \
                  "    <contract_MarketAgreement.type>A01</contract_MarketAgreement.type>\n" \
                  "    <currency_Unit.name>EUR</currency_Unit.name>\n" \
                  "    <classificationSequence_AttributeInstanceComponent.position>1" \
                  "</classificationSequence_AttributeInstanceComponent.position>\n"
#define EN_END    "</Publication_MarketDocument>\n"
#define EN_NODATA "<?xml version=\"1.0\" encoding=\"utf-8\"?><Acknowledgement_MarketDocument><Reason><code>999</code>" \
                  "<text>No matching data found for Data item ENERGY_PRICES</text></Reason></Acknowledgement_MarketDocument>"
#define EN_KEY    "3f2a8c1e-0000-4b1d-9c7e-5a6b7c8d9e0f"

static void en_cfg(void) { snprintf(f_cfg.entsoe_token, sizeof(f_cfg.entsoe_token), EN_KEY); }
/* ... for the price tests: wind, sun and load are in, that job stays quiet */
static void en_cfg_px(int64_t t0, int64_t now)
{
    en_cfg();
    s_enm.day = t0; s_enm.tomorrow = true; s_enm.last_try = s_enm.last_ok = now;
}
static price_set_t ps;
static grid_mix_t  gm;

static void reset(bool token)
{
    s_gen_on = false;           /* the generation forecast has its own tests */
    s_gen_stage = 0;
    memset(&s_genj, 0, sizeof(s_genj));
    s_ec_last = 0;
    if (!s_big) s_big = PF_BIG_ALLOC(sizeof(*s_big));
    memset(s_big, 0, sizeof(*s_big));
    memset(&s_tib, 0, sizeof(s_tib));
    memset(&s_ec, 0, sizeof(s_ec));
    memset(&s_mixj, 0, sizeof(s_mixj));
    memset(&s_smj, 0, sizeof(s_smj));
    memset(&s_enp, 0, sizeof(s_enp));
    memset(&s_enm, 0, sizeof(s_enm));
    s_enm_stage = 0;
    s_sm_stage = 0; s_sm_weeks = 0; s_sm_ok = 0;
    s_offset         = PF_OFFSET_DEF;
    s_offset_learned = false;
    s_force_px = s_force_mix = false;
    f_qn = f_qi = f_calls = 0;
    f_url[0] = '\0';
    memset(&f_cfg, 0, sizeof(f_cfg));
    f_cfg.epex_off = 1;         /* the EPEX Predictor has its own tests */
    memset(&s_epexj, 0, sizeof(s_epexj));
    s_force_epex = false;
    s_epex_seen  = -1;
    if (token) snprintf(f_cfg.tibber_token, sizeof(f_cfg.tibber_token), "tok123");
}

static bool url_has(const char *s) { return strstr(f_url, s) != NULL; }

/* ----------------------------------------------------------- tests */
/* Before the first tick there is no state block yet: the getters must hand
 * out an empty set, not dereference NULL. */
static void test_before_first_tick(void)
{
    memset(&ps, 0xA5, sizeof(ps));
    memset(&gm, 0xA5, sizeof(gm));
    CHECK(s_big == NULL);
    price_feed_get(&ps);
    price_feed_get_mix(&gm);
    CHECK_I(ps.total.n, 0);
    CHECK_I(ps.fetched, 0);
    CHECK(ps.src[0] == '\0' && ps.err[0] == '\0');
    CHECK_I(gm.ren.n, 0);
    price_feed_tick(1600000000);                    /* no clock: still nothing */
    CHECK(s_big == NULL);
}

static void test_iso(void)
{
    int64_t m = lt(2026, 10, 21, 0, 0), t;
    CHECK(iso_to_unix("2026-10-21T00:00:00.000+02:00", &t)); CHECK_I(t, m);
    CHECK(iso_to_unix("2026-10-20T22:00:00Z", &t));          CHECK_I(t, m);
    CHECK(iso_to_unix("2026-10-21T00:00:00+0200", &t));      CHECK_I(t, m);
    CHECK(iso_to_unix("2026-10-20T23:00:00.000+01:00", &t)); CHECK_I(t, m);
    CHECK(iso_to_unix("2026-10-20T17:30:00-04:30", &t));     CHECK_I(t, m);
    CHECK(!iso_to_unix("2026-10-21T00:00:00", &t));          /* no offset: refuse, not guess */
    CHECK(!iso_to_unix("2026-10-21", &t));
    CHECK(!iso_to_unix("2026-13-21T00:00:00Z", &t));
    CHECK(!iso_to_unix(NULL, &t));
}

static void test_tibber_today(void)
{
    reset(true);
    int64_t t0 = lt(2026, 10, 21, 0, 0);
    f_push(200, tibber_body(b1, sizeof(b1), t0, 96, 0, 0, 900, true));
    price_feed_tick(lt(2026, 10, 21, 10, 0));
    CHECK_I(f_calls, 1);
    CHECK(url_has("api.tibber.com/v1-beta/gql"));
    CHECK(strcmp(f_auth, "tok123") == 0);
    CHECK(strstr(f_post, "QUARTER_HOURLY") != NULL);
    /* the body must be valid JSON */
    cJSON *q = cJSON_Parse(f_post);
    CHECK(cJSON_IsString(cJSON_GetObjectItem(q, "query")));
    cJSON_Delete(q);

    price_feed_get(&ps);
    CHECK(strcmp(ps.src, "tibber") == 0);
    CHECK(ps.err[0] == '\0');
    CHECK(!ps.tomorrow);
    CHECK_I(ps.fetched, lt(2026, 10, 21, 10, 0));
    CHECK_I(ps.total.t0, t0);
    CHECK_I(ps.total.n, 96);
    CHECK_I(ps.energy.n, 96);
    CHECK_F(ps.total.v[0], 25.0, 1e-3);           /* EUR -> ct */
    CHECK_F(ps.energy.v[0], 10.0, 1e-3);
    CHECK_F(ps.total.v[95], 34.5, 1e-3);
    CHECK_F(em_series_at(&ps.total, lt(2026, 10, 21, 12, 0)), 25.0 + 4.8, 1e-3);
    CHECK(isnan(ps.total.v[96]));

    /* fees learned: mean(total - energy * 1.19) = 13.1 - 0.019 * 47.5 */
    bool learned = false;
    CHECK_F(price_feed_offset_ct(&learned), 13.1 - 0.019 * 47.5, 1e-3);
    CHECK(learned);
}

static void test_tibber_tomorrow(void)
{
    reset(true);
    int64_t t0 = lt(2026, 10, 21, 0, 0), t1 = lt(2026, 10, 22, 0, 0);
    f_push(200, tibber_body(b1, sizeof(b1), t0, 96, t1, 96, 900, false));
    price_feed_tick(lt(2026, 10, 21, 14, 0));
    price_feed_get(&ps);
    CHECK(ps.tomorrow);
    CHECK_I(ps.total.n, 192);
    CHECK_F(ps.total.v[96], 30.0, 1e-3);
    CHECK_F(ps.energy.v[191], 15.0 + 9.5, 1e-3);
    CHECK_I(s_tib.day, t0);
    CHECK(s_tib.tomorrow);
}

/* Entries before today's midnight (an answer from just before the day
 * flipped) are dropped, not written in front of slot 0. */
static void test_tibber_before_t0(void)
{
    reset(true);
    int64_t t0 = lt(2026, 10, 21, 0, 0);
    f_push(200, tibber_body(b1, sizeof(b1), t0 - 3600, 100, 0, 0, 900, false));
    price_feed_tick(lt(2026, 10, 21, 10, 0));
    price_feed_get(&ps);
    CHECK(ps.err[0] == '\0');
    CHECK_I(ps.total.t0, t0);
    CHECK_I(ps.total.n, 96);
    CHECK_F(ps.total.v[0], 25.4, 1e-3);
    CHECK_F(ps.total.v[95], 25.0 + 9.9, 1e-3);
    CHECK_I(ps.energy.t0, t0);
    CHECK_I(ps.energy.n, 96);
}

/* Tibber answering hourly despite QUARTER_HOURLY: each value fills its hour. */
static void test_tibber_hourly(void)
{
    reset(true);
    int64_t t0 = lt(2026, 10, 21, 0, 0);
    f_push(200, tibber_body(b1, sizeof(b1), t0, 24, 0, 0, 3600, false));
    price_feed_tick(lt(2026, 10, 21, 10, 0));
    price_feed_get(&ps);
    CHECK_I(ps.total.n, 96);
    for (int i = 0; i < 4; i++) CHECK_F(ps.total.v[i], 25.0, 1e-3);
    CHECK_F(ps.total.v[4], 25.1, 1e-3);
    CHECK_F(ps.total.v[95], 25.0 + 2.3, 1e-3);     /* the last hour too */
    int nan = 0;
    for (int i = 0; i < 96; i++) nan += isnan(ps.total.v[i]);
    CHECK_I(nan, 0);
}

static void test_tibber_errors(void)
{
    reset(true);
    int64_t now = lt(2026, 10, 21, 10, 0);
    f_push(200, "{\"errors\":[{\"message\":\"Context creation failed: invalid token\","
                "\"extensions\":{\"code\":\"UNAUTHENTICATED\"}}],\"data\":null}");
    price_feed_tick(now);
    price_feed_get(&ps);
    CHECK(strcmp(ps.err, "Tibber: Token ungültig") == 0);
    CHECK(ps.src[0] == '\0');
    CHECK_I(ps.total.n, 0);
    CHECK_I(s_tib.fails, 1);

    /* 401 with an empty body */
    reset(true);
    f_push(401, "");
    price_feed_tick(now);
    price_feed_get(&ps);
    CHECK(strcmp(ps.err, "Tibber: Token ungültig") == 0);

    /* some other GraphQL error: its message, tidied */
    reset(true);
    f_push(200, "{\"errors\":[{\"message\":\"internal \\\"oops\\\"\"}],\"data\":null}");
    price_feed_tick(now);
    price_feed_get(&ps);
    CHECK(strncmp(ps.err, "Tibber: internal", 16) == 0);
    CHECK(strchr(ps.err, '"') == NULL);

    /* a failure keeps the prices that are there */
    reset(true);
    int64_t t0 = lt(2026, 10, 21, 0, 0);
    f_push(200, tibber_body(b1, sizeof(b1), t0, 96, 0, 0, 900, false));
    price_feed_tick(now);
    f_push(500, "oops");
    s_force_px = true;
    price_feed_tick(now + 600);
    price_feed_get(&ps);
    CHECK(strcmp(ps.err, "Tibber: HTTP 500") == 0);
    CHECK_I(ps.total.n, 96);
    CHECK(strcmp(ps.src, "tibber") == 0);

    /* no home with a contract */
    reset(true);
    f_push(200, "{\"data\":{\"viewer\":{\"homes\":[{\"id\":\"a\",\"currentSubscription\":null}]}}}");
    price_feed_tick(now);
    price_feed_get(&ps);
    CHECK(strcmp(ps.err, "Tibber: kein Vertrag mit Preisen gefunden") == 0);

    /* today empty (Tibber has not flipped its day yet) */
    reset(true);
    f_push(200, tibber_body(b1, sizeof(b1), lt(2026, 10, 20, 0, 0), 96, 0, 0, 900, false));
    price_feed_tick(now);
    price_feed_get(&ps);
    CHECK(strcmp(ps.err, "Tibber: keine Preise für heute") == 0);

    /* no network */
    reset(true);
    price_feed_tick(now);
    price_feed_get(&ps);
    CHECK(strcmp(ps.err, "Tibber: keine Verbindung") == 0);

    /* postponed for lack of RAM: said as such, not as a dead link */
    reset(true);
    f_push(-1, "");
    price_feed_tick(now);
    price_feed_get(&ps);
    CHECK(strcmp(ps.err, "Tibber: verschoben, Speicher gerade knapp") == 0);
}

static void test_energy_charts(void)
{
    reset(false);
    int64_t t0 = lt(2026, 10, 21, 0, 0);
    f_push(200, ec_body(b1, sizeof(b1), t0, 192, 900));
    price_feed_tick(lt(2026, 10, 21, 14, 0));
    CHECK_I(f_calls, 1);
    CHECK(url_has("api.energy-charts.info/price?bzn=DE-LU&start=2026-10-21&end=2026-10-22"));
    CHECK(f_auth[0] == '\0' && f_post[0] == '\0' && f_accept[0] == '\0');
    price_feed_get(&ps);
    CHECK(strcmp(ps.src, "energy-charts") == 0);
    CHECK(ps.err[0] == '\0');
    CHECK(ps.tomorrow);
    CHECK_I(ps.total.n, 192);
    CHECK_F(ps.energy.v[0], 10.0, 1e-3);                 /* 100 EUR/MWh = 10 ct/kWh */
    CHECK_F(ps.total.v[0], 10.0 * 1.19 + 20.0, 1e-3);    /* default fees */
    CHECK(isnan(ps.energy.v[3]) && isnan(ps.total.v[3])); /* null stays unknown */
    CHECK_F(ps.energy.v[100], 20.0, 1e-3);

    /* fees learned from Tibber carry over to the fallback; Tibber's prices
     * already fetched stay first where they exist (operator's order) */
    reset(true);
    f_push(200, tibber_body(b2, sizeof(b2), t0, 96, 0, 0, 900, false));
    price_feed_tick(lt(2026, 10, 21, 10, 0));
    float off = price_feed_offset_ct(NULL);
    f_cfg.tibber_token[0] = '\0';                        /* token removed */
    f_push(200, b1);
    price_feed_tick(lt(2026, 10, 21, 10, 1));
    CHECK(url_has("energy-charts.info/price"));
    price_feed_get(&ps);
    CHECK(strcmp(ps.src, "tibber") == 0);
    CHECK_F(ps.total.v[1], 25.1, 1e-3);                  /* Tibber's */
    CHECK_F(ps.total.v[102], 20.2 * 1.19 + off, 1e-3);   /* Energy-Charts' tomorrow */
    CHECK_I(ps.total.n, 192);
    CHECK(ps.tomorrow);

    /* hourly Energy-Charts data is spread like Tibber's */
    reset(false);
    f_push(200, ec_body(b1, sizeof(b1), t0, 24, 3600));
    price_feed_tick(lt(2026, 10, 21, 10, 0));
    price_feed_get(&ps);
    CHECK_I(ps.total.n, 96);
    CHECK_F(ps.energy.v[7], 10.1, 1e-3);
    CHECK(isnan(ps.energy.v[12]) && isnan(ps.energy.v[15]));   /* hour 3 was null */

    /* garbage */
    reset(false);
    f_push(200, "{\"unix_seconds\":[1,2,\"x\"],\"price\":[1,2,3]}");
    price_feed_tick(lt(2026, 10, 21, 10, 0));
    price_feed_get(&ps);
    CHECK(strcmp(ps.err, "Energy-Charts: unerwartete Antwort") == 0);
    CHECK_I(ps.total.n, 0);
}

/* Tibber fails -> next tick Energy-Charts stands in, Tibber's error stays
 * visible because the user can fix it. */
static void test_fallback(void)
{
    reset(true);
    int64_t now = lt(2026, 10, 21, 10, 0), t0 = lt(2026, 10, 21, 0, 0);
    f_push(429, "");
    f_push(200, ec_body(b1, sizeof(b1), t0, 96, 900));
    price_feed_tick(now);
    CHECK(url_has("tibber"));
    price_feed_tick(now + 10);
    CHECK(url_has("energy-charts.info/price"));
    price_feed_get(&ps);
    CHECK(strcmp(ps.src, "energy-charts") == 0);
    CHECK(strcmp(ps.err, "Tibber: zu viele Anfragen (HTTP 429)") == 0);
    CHECK_I(ps.total.n, 96);

    /* then the mix -- but not before PF_EC_SPACING after the last
     * Energy-Charts request -- then quiet: Tibber holds off 60 min after a 429 */
    f_push(200, mix_body(b2, sizeof(b2), t0, 96));
    int before = f_calls;
    price_feed_tick(now + 20);
    CHECK_I(f_calls, before);                         /* too close to the last EC call */
    price_feed_tick(now + 10 + PF_EC_SPACING);
    CHECK(url_has("ren_share_forecast"));
    int calls = f_calls;
    for (int64_t t = now + 20 + PF_EC_SPACING; t < now + 3600; t += 10) price_feed_tick(t);
    CHECK_I(f_calls, calls);

    /* at 60 min Tibber again, and it works: Tibber replaces the estimate */
    f_push(200, tibber_body(b3, sizeof(b3), t0, 96, 0, 0, 900, false));
    price_feed_tick(now + 3600);
    CHECK_I(f_calls, calls + 1);
    CHECK(url_has("tibber"));
    price_feed_get(&ps);
    CHECK(strcmp(ps.src, "tibber") == 0);
    CHECK(ps.err[0] == '\0');
}

/* With Tibber's real prices for today at hand, a failing tomorrow-retry
 * must not let the Energy-Charts estimate overwrite them. */
/* Tibber has today, its tomorrow is late (here: failing) after 13:00:
 * Energy-Charts is second in line and fills tomorrow -- never today, where
 * Tibber's prices stay (operator, 2026-12-02). */
static void test_ec_fills_a_late_tomorrow(void)
{
    reset(true);
    int64_t t0 = lt(2026, 10, 21, 0, 0);
    s_mixj.day = t0; s_mixj.last_ok = s_mixj.last_try = lt(2026, 10, 21, 23, 0);  /* mix quiet */
    f_push(200, tibber_body(b1, sizeof(b1), t0, 96, 0, 0, 900, false));
    price_feed_tick(lt(2026, 10, 21, 10, 0));
    price_feed_tick(lt(2026, 10, 21, 12, 59));            /* before 13:00: nothing */
    CHECK_I(f_calls, 1);
    f_push(503, "");
    f_push(200, ec_body(b2, sizeof(b2), t0, 192, 900));
    price_feed_tick(lt(2026, 10, 21, 13, 0));
    CHECK(url_has("tibber"));
    price_feed_tick(lt(2026, 10, 21, 13, 0) + 10);
    CHECK(url_has("energy-charts.info/price"));
    int c = f_calls;
    for (int64_t t = lt(2026, 10, 21, 13, 0) + 20; t < lt(2026, 10, 21, 13, 5); t += 10)
        price_feed_tick(t);
    CHECK_I(f_calls, c);                                  /* EC has tomorrow: not again */
    price_feed_get(&ps);
    CHECK(strcmp(ps.src, "tibber") == 0);
    CHECK(strcmp(ps.err, "Tibber: HTTP 503") == 0);
    CHECK(ps.tomorrow);
    CHECK_I(ps.total.n, 192);
    CHECK_I(ps.known, 192);
    CHECK_F(ps.total.v[5], 25.5, 1e-3);                   /* Tibber's today */
    float off = price_feed_offset_ct(NULL);
    CHECK_F(ps.total.v[100], 20.0 * 1.19 + off, 1e-3);    /* Energy-Charts' tomorrow */
    CHECK(isnan(ps.total.v[101 + 3]) == (((101 + 3) % 7) == 3));   /* its null stays a gap */
}

/* B3: the published series has a version. Energy-Charts fills in tomorrow
 * while Tibber's stamp stays -- neither `fetched` nor `fc_fetched` moves, the
 * version does. An answer that changes nothing leaves it alone. */
static void test_rev_follows_the_content(void)
{
    reset(true);
    int64_t t0 = lt(2026, 10, 21, 0, 0);
    s_mixj.day = t0; s_mixj.last_ok = s_mixj.last_try = lt(2026, 10, 21, 23, 0);  /* mix quiet */
    uint32_t r0 = price_feed_rev();
    f_push(200, tibber_body(b1, sizeof(b1), t0, 96, 0, 0, 900, false));
    price_feed_tick(lt(2026, 10, 21, 10, 0));
    uint32_t r1 = price_feed_rev();
    CHECK(r1 != r0);                                      /* today's prices arrived */
    price_feed_get(&ps);
    int64_t fetched = ps.fetched, fc = ps.fc_fetched;
    CHECK_I(ps.total.n, 96);

    /* quiet ticks: nothing fetched, nothing changes */
    price_feed_tick(lt(2026, 10, 21, 12, 59));
    CHECK_I(price_feed_rev(), r1);

    /* 13:00: Tibber fails (stamp stays), Energy-Charts brings tomorrow */
    f_push(503, "");
    f_push(200, ec_body(b2, sizeof(b2), t0, 192, 900));
    price_feed_tick(lt(2026, 10, 21, 13, 0));
    CHECK_I(price_feed_rev(), r1);                        /* a failure is no new series */
    price_feed_tick(lt(2026, 10, 21, 13, 0) + 10);
    price_feed_get(&ps);
    CHECK_I(ps.total.n, 192);
    CHECK(ps.fetched == fetched);                         /* still Tibber's stamp ...   */
    CHECK(ps.fc_fetched == fc);
    uint32_t r2 = price_feed_rev();
    CHECK(r2 != r1);                                      /* ... but a new version      */

    /* composing the same content again is not a change */
    compose(lt(2026, 10, 21, 13, 1), true);
    CHECK_I(price_feed_rev(), r2);
    /* one price moves: a change */
    s_big->ecp.total.v[100] += 1.0f;
    compose(lt(2026, 10, 21, 13, 2), true);
    CHECK(price_feed_rev() != r2);
    /* the day roll moves the series */
    uint32_t r3 = price_feed_rev();
    day_roll(lt(2026, 10, 22, 0, 6));
    CHECK(price_feed_rev() != r3);
    uint32_t r4 = price_feed_rev();
    day_roll(lt(2026, 10, 22, 0, 7));                     /* already rolled */
    CHECK_I(price_feed_rev(), r4);
}

static void test_mix(void)
{
    reset(false);
    int64_t t0 = lt(2026, 10, 21, 0, 0);
    s_ec.day = t0; s_ec.tomorrow = true;                                  /* prices not due */
    s_ec.last_try = s_ec.last_ok = lt(2026, 10, 21, 9, 0);
    f_push(200, mix_body(b1, sizeof(b1), t0, 96));
    price_feed_tick(lt(2026, 10, 21, 10, 0));
    CHECK_I(f_calls, 1);
    CHECK(url_has("api.energy-charts.info/ren_share_forecast?country=de"));
    price_feed_get_mix(&gm);
    CHECK(gm.err[0] == '\0');
    CHECK_I(gm.fetched, lt(2026, 10, 21, 10, 0));
    CHECK_I(gm.ren.t0, t0);
    CHECK_I(gm.ren.n, 96);
    CHECK_I(gm.wind_off.n, 96);
    CHECK_F(gm.ren.v[0], 40.0, 1e-3);
    CHECK_F(gm.ren.v[95], 49.5, 1e-3);
    CHECK(isnan(gm.ren.v[10]));
    CHECK_F(gm.solar.v[50], 5.0, 1e-3);
    CHECK_F(gm.wind_on.v[3], 30.0, 1e-3);
    CHECK_F(gm.wind_off.v[3], 5.0, 1e-3);

    /* 429: error, data kept, backoff at least 60 min */
    f_push(429, "Too Many Requests");
    price_feed_tick(lt(2026, 10, 21, 13, 0));
    price_feed_get_mix(&gm);
    CHECK(strcmp(gm.err, "Energy-Charts: zu viele Anfragen (HTTP 429)") == 0);
    CHECK_I(gm.ren.n, 96);
    CHECK_I(mix_due(&s_mixj, lt(2026, 10, 21, 13, 0)), lt(2026, 10, 21, 14, 0));
}

static void test_schedule_price(void)
{
    pf_job_t j = { 0 };
    int64_t d0 = lt(2026, 10, 21, 0, 0);

    /* nothing for today: now */
    CHECK_I(price_due(&j, lt(2026, 10, 21, 10, 0)), lt(2026, 10, 21, 10, 0));

    /* fetched at 10:00 without tomorrow: 13:00 beats the 6 h refresh */
    j.day = d0; j.last_try = j.last_ok = lt(2026, 10, 21, 10, 0);
    CHECK_I(price_due(&j, lt(2026, 10, 21, 10, 1)), lt(2026, 10, 21, 13, 0));
    /* fetched at 06:05: refresh at 12:05 comes first */
    j.last_try = j.last_ok = lt(2026, 10, 21, 6, 5);
    CHECK_I(price_due(&j, lt(2026, 10, 21, 7, 0)), lt(2026, 10, 21, 12, 5));
    /* from 13:00 every 30 min */
    j.last_try = j.last_ok = lt(2026, 10, 21, 13, 0);
    CHECK_I(price_due(&j, lt(2026, 10, 21, 13, 1)), lt(2026, 10, 21, 13, 30));
    j.last_try = j.last_ok = lt(2026, 10, 21, 20, 30);
    CHECK_I(price_due(&j, lt(2026, 10, 21, 20, 31)), lt(2026, 10, 22, 2, 30));  /* not after 21:00 */
    /* tomorrow is in: 6 h */
    j.tomorrow = true; j.last_try = j.last_ok = lt(2026, 10, 21, 13, 30);
    CHECK_I(price_due(&j, lt(2026, 10, 21, 13, 31)), lt(2026, 10, 21, 19, 30));

    /* day roll at 00:05, not at midnight */
    j.last_try = j.last_ok = lt(2026, 10, 21, 22, 0);
    CHECK(price_due(&j, lt(2026, 10, 22, 0, 4)) > lt(2026, 10, 22, 0, 4));
    CHECK_I(price_due(&j, lt(2026, 10, 22, 0, 5)), lt(2026, 10, 22, 0, 5));

    /* backoff 5, 10, 20, 60, 60 min */
    pf_job_t f = { 0 };
    f.last_try = lt(2026, 10, 21, 10, 0);
    int64_t want[5] = { 300, 600, 1200, 3600, 3600 };
    for (int i = 0; i < 5; i++) {
        f.fails = (uint8_t)(i + 1);
        CHECK_I(price_due(&f, f.last_try + 1), f.last_try + want[i]);
    }
    f.fails = 1; f.r429 = true;
    CHECK_I(price_due(&f, f.last_try + 1), f.last_try + 3600);
    CHECK_I(forced_due(&f, f.last_try + 1), f.last_try + 3600);   /* force does not break a 429 hold */
    f.r429 = false;
    CHECK_I(forced_due(&f, f.last_try + 1), f.last_try + 300);
    f.fails = 0;
    CHECK_I(forced_due(&f, f.last_try + 1), f.last_try + 1);

    /* Energy-Charts at most every 2 h, even with nothing for today */
    pf_job_t e = { 0 };
    e.last_try = lt(2026, 10, 21, 10, 0); e.fails = 1;
    CHECK_I(ec_due(&e, lt(2026, 10, 21, 10, 1)), lt(2026, 10, 21, 12, 0));
    e.fails = 0; e.day = d0; e.last_ok = e.last_try;
    CHECK_I(ec_due(&e, lt(2026, 10, 21, 10, 1)), lt(2026, 10, 21, 13, 0));
    e.last_try = e.last_ok = lt(2026, 10, 21, 13, 0);
    CHECK_I(ec_due(&e, lt(2026, 10, 21, 13, 1)), lt(2026, 10, 21, 15, 0));
}

static void test_schedule_mix(void)
{
    pf_job_t j = { 0 };
    CHECK_I(mix_due(&j, lt(2026, 10, 21, 10, 0)), lt(2026, 10, 21, 10, 0));
    j.day = lt(2026, 10, 21, 0, 0); j.last_try = j.last_ok = lt(2026, 10, 21, 10, 0);
    j.tomorrow = true;                                 /* tomorrow in: plain 3 h */
    CHECK_I(mix_due(&j, lt(2026, 10, 21, 10, 1)), lt(2026, 10, 21, 13, 0));
    /* tomorrow missing: from 12:00 every 45 min, until 23:00 */
    j.tomorrow = false;
    CHECK_I(mix_due(&j, lt(2026, 10, 21, 10, 1)), lt(2026, 10, 21, 12, 0));
    j.last_try = j.last_ok = lt(2026, 10, 21, 12, 0);
    CHECK_I(mix_due(&j, lt(2026, 10, 21, 12, 1)), lt(2026, 10, 21, 12, 45));
    j.last_try = j.last_ok = lt(2026, 10, 21, 22, 30);
    CHECK_I(mix_due(&j, lt(2026, 10, 21, 22, 31)), lt(2026, 10, 22, 1, 30));   /* 23:15 is past the window */
    CHECK_I(mix_due(&j, lt(2026, 10, 21, 23, 5)), lt(2026, 10, 22, 1, 30));    /* no chase after 23:00 */
    CHECK_I(mix_due(&j, lt(2026, 10, 22, 0, 10)), lt(2026, 10, 22, 0, 10));    /* the new day */
    j.last_try = j.last_ok = lt(2026, 10, 21, 23, 0);
    CHECK(mix_due(&j, lt(2026, 10, 22, 0, 9)) > lt(2026, 10, 22, 0, 9));
    CHECK_I(mix_due(&j, lt(2026, 10, 22, 0, 10)), lt(2026, 10, 22, 0, 10));
    j.fails = 2; j.last_try = lt(2026, 10, 22, 0, 10);
    CHECK_I(mix_due(&j, lt(2026, 10, 22, 0, 11)), lt(2026, 10, 22, 0, 20));
}

/* Through the tick: a day with Tibber, its 13:00 retries and the roll. */
static void test_schedule_tick(void)
{
    reset(true);
    int64_t t0 = lt(2026, 10, 21, 0, 0), t1 = lt(2026, 10, 22, 0, 0);
    s_mixj.day = t0; s_mixj.last_ok = s_mixj.last_try = lt(2026, 10, 21, 23, 0);  /* keep the mix quiet */
    s_ec.day = t0; s_ec.tomorrow = true;                 /* Energy-Charts has tomorrow: only Tibber's schedule */
    tibber_body(b1, sizeof(b1), t0, 96, 0, 0, 900, false);
    tibber_body(b2, sizeof(b2), t0, 96, t1, 96, 900, false);
    for (int i = 0; i < 4; i++) f_push(200, b1);
    f_push(200, b2);
    f_push(200, b2);
    int64_t start = lt(2026, 10, 21, 9, 0);
    int64_t when[8];
    int     nw = 0, last = 0;
    for (int64_t t = start; t < lt(2026, 10, 21, 23, 0); t += 10) {
        price_feed_tick(t);
        if (f_calls != last) { if (nw < 8) when[nw] = t; nw++; last = f_calls; }
    }
    /* 09:00 (nothing yet), 13:00, 13:30, 14:00 (no tomorrow), 14:30 tomorrow in, then 20:30 */
    CHECK_I(nw, 6);
    CHECK_I(when[0], start);
    CHECK_I(when[1], lt(2026, 10, 21, 13, 0));
    CHECK_I(when[2], lt(2026, 10, 21, 13, 30));
    CHECK_I(when[3], lt(2026, 10, 21, 14, 0));
    CHECK_I(when[4], lt(2026, 10, 21, 14, 30));
    CHECK_I(when[5], lt(2026, 10, 21, 20, 30));       /* 6 h refresh */
    price_feed_get(&ps);
    CHECK(ps.tomorrow);
    CHECK_I(ps.total.n, 192);
    CHECK(ps.err[0] == '\0');

    /* forced refresh: right away */
    f_push(200, b2);
    int c = f_calls;
    price_feed_request();
    price_feed_tick(lt(2026, 10, 21, 20, 36));
    CHECK_I(f_calls, c + 1);
    CHECK(url_has("tibber"));
    CHECK(!s_force_px);
    CHECK(s_force_mix);
    price_feed_tick(lt(2026, 10, 21, 20, 37));        /* the mix follows */
    CHECK_I(f_calls, c + 2);
    CHECK(url_has("ren_share"));
    CHECK(!s_force_mix);

    /* day roll: at 00:05 yesterday's tomorrow becomes today, even when the
     * re-fetch fails */
    c = f_calls;
    price_feed_tick(lt(2026, 10, 22, 0, 4));
    CHECK_I(f_calls, c);
    price_feed_get(&ps);
    CHECK_I(ps.total.t0, t0);
    price_feed_tick(lt(2026, 10, 22, 0, 5));
    CHECK_I(f_calls, c + 1);                          /* empty queue: fails */
    price_feed_get(&ps);
    CHECK_I(ps.total.t0, t1);
    CHECK_I(ps.total.n, 96);
    CHECK_I(ps.energy.n, 96);
    CHECK(!ps.tomorrow);
    CHECK_F(ps.total.v[0], 30.0, 1e-3);
    CHECK_F(ps.energy.v[95], 24.5, 1e-3);
    CHECK(isnan(ps.total.v[96]));
}

/* 2026-10-25: clocks go back, the day has 100 quarter hours, today plus
 * tomorrow 196 -- more than the grid holds. */
/* ------------------------------------------------ generation forecast */

static char *gen_body(char *o, size_t cap, int64_t t0, int n, float mw)
{
    int p = snprintf(o, cap, "{\"unix_seconds\":[");
    for (int i = 0; i < n; i++) p += snprintf(o + p, cap - p, "%s%lld", i ? "," : "", (long long)(t0 + 900LL * i));
    p += snprintf(o + p, cap - p, "],\"forecast_values\":[");
    for (int i = 0; i < n; i++)
        p += i == 5 ? snprintf(o + p, cap - p, ",null") : snprintf(o + p, cap - p, "%s%.1f", i ? "," : "", mw + i);
    snprintf(o + p, cap - p, "],\"production_type\":\"x\",\"forecast_type\":\"day-ahead\",\"deprecated\":false}");
    return o;
}

/* Generation in GW over [t0, t0 + n slots): null for i in [nf, nt), the rest
 * mw + i. */
static char *gen_body2(char *o, size_t cap, int64_t t0, int n, float mw, int nf, int nt)
{
    int p = snprintf(o, cap, "{\"unix_seconds\":[");
    for (int i = 0; i < n; i++) p += snprintf(o + p, cap - p, "%s%lld", i ? "," : "", (long long)(t0 + 900LL * i));
    p += snprintf(o + p, cap - p, "],\"forecast_values\":[");
    for (int i = 0; i < n; i++)
        p += (i >= nf && i < nt) ? snprintf(o + p, cap - p, "%snull", i ? "," : "")
                                 : snprintf(o + p, cap - p, "%s%.1f", i ? "," : "", mw + i);
    snprintf(o + p, cap - p, "]}");
    return o;
}

/* Six requests per round -- per type day-ahead, then intraday -- each at
 * least PF_EC_SPACING after the previous Energy-Charts call, MW -> GW, then
 * quiet until the refresh. */
static void test_generation(void)
{
    reset(false);
    s_gen_on = true;
    int64_t now = lt(2026, 10, 21, 10, 0), t0 = lt(2026, 10, 21, 0, 0);
    s_mixj.day = t0; s_mixj.last_ok = now;            /* mix is fresh */
    s_mixj.tomorrow = true;                            /* ... and complete: no chase */
    s_ec.day = t0; s_ec.last_ok = now; s_ec.last_try = now;
    int c0 = f_calls;
    int64_t t = now;
    static char bd[6][16384];
    static const char *const want[6] = {
        "production_type=solar&forecast_type=day-ahead", "production_type=solar&forecast_type=intraday",
        "production_type=wind_onshore&forecast_type=day-ahead", "production_type=wind_onshore&forecast_type=intraday",
        "production_type=wind_offshore&forecast_type=day-ahead", "production_type=wind_offshore&forecast_type=intraday",
    };
    static const float mw[3] = { 500, 10000, 2000 };
    for (int k = 0; k < 6; k++) {
        /* day-ahead: today and tomorrow (a morning); intraday: today only,
         * 100 MW more -- the newer numbers win where both have one */
        f_push(200, k % 2 ? gen_body2(bd[k], sizeof(bd[k]), t0, 192, mw[k / 2] + 100, 96, 192)
                          : gen_body2(bd[k], sizeof(bd[k]), t0, 192, mw[k / 2], 5, 6));
        price_feed_tick(t + k * PF_EC_SPACING);
        CHECK(url_has(want[k]));
        if (k == 0) {
            price_feed_tick(t + 10);
            CHECK_I(f_calls, c0 + 1);                  /* spacing: not yet */
        }
    }
    CHECK_I(f_calls, c0 + 6);

    price_feed_get_mix(&gm);
    CHECK_I(gm.wind_on_gw.t0, t0);
    CHECK_F(gm.wind_on_gw.v[0], 10.1, 1e-4);           /* intraday over day-ahead, MW -> GW */
    CHECK_F(gm.wind_off_gw.v[1], 2.101, 1e-4);
    CHECK_F(gm.solar_gw.v[2], 0.602, 1e-4);
    CHECK_F(gm.wind_on_gw.v[5], 10.105, 1e-4);         /* day-ahead null, intraday has it */
    CHECK_F(gm.wind_on_gw.v[100], 10.1, 1e-4);         /* tomorrow: day-ahead (intraday null) */
    CHECK(gm.gen_fetched > 0);

    for (int64_t k = t + 6 * PF_EC_SPACING; k < t + 3 * 3600 - 600; k += 60) price_feed_tick(k);
    CHECK_I(f_calls, c0 + 6);                          /* quiet until the 3-h refresh */
}

/* The evening of 2026-10-24: tomorrow's day-ahead is out, and day-ahead now
 * answers null for today. Today must not be lost -- intraday has it. */
static void test_generation_evening(void)
{
    reset(false);
    s_gen_on = true;
    int64_t now = lt(2026, 10, 24, 19, 40), t0 = lt(2026, 10, 24, 0, 0);
    s_mixj.day = t0; s_mixj.last_ok = now; s_mixj.tomorrow = true;
    s_ec.day = t0; s_ec.last_ok = now; s_ec.last_try = now;
    static char bd[6][16384];
    for (int k = 0; k < 6; k++) {
        f_push(200, k % 2 ? gen_body2(bd[k], sizeof(bd[k]), t0, 192, 1000, 96, 192)    /* intraday: today */
                          : gen_body2(bd[k], sizeof(bd[k]), t0, 192, 3000, 0, 96));    /* day-ahead: tomorrow */
        price_feed_tick(now + k * PF_EC_SPACING);
        if (k == 0) {
            /* Nothing shown yet (a restart): the day-ahead part appears at
             * once, not only a minute later with intraday. */
            price_feed_get_mix(&gm);
            CHECK_F(gm.solar_gw.v[150], 3.150, 1e-4);
        }
    }
    price_feed_get_mix(&gm);
    int today = 0, tomorrow = 0;
    for (int i = 0; i < 96; i++) today += isfinite(gm.solar_gw.v[i]);
    for (int i = 96; i < 192; i++) tomorrow += isfinite(gm.solar_gw.v[i]);
    CHECK_I(today, 96);
    CHECK_I(tomorrow, 96);
    CHECK_F(gm.solar_gw.v[50], 1.050, 1e-4);
    CHECK_F(gm.solar_gw.v[150], 3.150, 1e-4);

    /* The next round's day-ahead part alone must not hide today again. */
    s_gen_stage = 0;
    f_push(200, gen_body2(bd[0], sizeof(bd[0]), t0, 192, 3000, 0, 96));
    s_buf = PF_BUF_ALLOC(PF_BUF_CAP);            /* as price_feed_tick does */
    gen_fetch(now + 3 * 3600);
    PF_BUF_FREE(s_buf);
    s_buf = NULL;
    price_feed_get_mix(&gm);
    CHECK(isfinite(gm.solar_gw.v[50]));
}

/* A failing stage backs off and the round continues where it stopped. */
static void test_generation_backoff(void)
{
    reset(false);
    s_gen_on = true;
    int64_t now = lt(2026, 10, 21, 10, 0), t0 = lt(2026, 10, 21, 0, 0);
    s_mixj.day = t0; s_mixj.last_ok = now;
    s_ec.day = t0; s_ec.last_ok = now; s_ec.last_try = now;
    f_push(200, gen_body(b1, sizeof(b1), t0, 96, 10000));
    f_push(429, "");
    price_feed_tick(now);
    int c = f_calls;
    price_feed_tick(now + PF_EC_SPACING);              /* solar intraday: 429 */
    CHECK_I(f_calls, c + 1);
    CHECK_I(s_gen_stage, 1);
    for (int64_t k = now + 2 * PF_EC_SPACING; k < now + 3000; k += 30) price_feed_tick(k);
    CHECK_I(f_calls, c + 1);                           /* held off */
    f_push(200, gen_body(b2, sizeof(b2), t0, 96, 2000));
    for (int64_t k = now + 3000; k < now + 3 * 3600; k += 30) { price_feed_tick(k); if (s_gen_stage == 2) break; }
    CHECK(url_has("production_type=solar&forecast_type=intraday"));   /* resumed at the failed stage */
}

static void test_dst(void)
{
    reset(true);
    int64_t t0 = lt(2026, 10, 25, 0, 0), t1 = lt(2026, 10, 26, 0, 0);
    CHECK_I(t1 - t0, 25 * 3600);
    f_push(200, tibber_body(b1, sizeof(b1), t0, 100, t1, 96, 900, false));
    price_feed_tick(lt(2026, 10, 25, 15, 0));
    price_feed_get(&ps);
    CHECK(ps.err[0] == '\0');
    CHECK(ps.tomorrow);
    CHECK_I(ps.total.n, 196);                 /* 100 + 96: the long day fits whole */
    CHECK_F(ps.total.v[99], 25.0 + 9.9, 1e-3);
    CHECK_F(ps.total.v[100], 30.0, 1e-3);
    CHECK_F(ps.total.v[195], 30.0 + 9.5, 1e-3);
    CHECK(isnan(ps.total.v[196]));
    CHECK_I(ps.energy.t0, t0);
    CHECK_I(ps.energy.n, 196);
    CHECK_F(ps.energy.v[195], 15.0 + 9.5, 1e-3);

    /* today only: 100 slots */
    reset(true);
    f_push(200, tibber_body(b1, sizeof(b1), t0, 100, 0, 0, 900, false));
    price_feed_tick(lt(2026, 10, 25, 10, 0));
    price_feed_get(&ps);
    CHECK_I(ps.total.n, 100);
    CHECK_F(ps.total.v[99], 34.9, 1e-3);

    /* hourly on the long day: 25 hours, 100 slots, none missing */
    reset(true);
    f_push(200, tibber_body(b1, sizeof(b1), t0, 25, 0, 0, 3600, false));
    price_feed_tick(lt(2026, 10, 25, 10, 0));
    price_feed_get(&ps);
    CHECK_I(ps.total.n, 100);
    int nan = 0;
    for (int i = 0; i < 100; i++) nan += isnan(ps.total.v[i]);
    CHECK_I(nan, 0);
    CHECK_F(ps.total.v[99], 25.0 + 2.4, 1e-3);

    /* spring forward: 92 quarter hours */
    reset(true);
    int64_t m0 = lt(2026, 3, 29, 0, 0);
    f_push(200, tibber_body(b1, sizeof(b1), m0, 92, 0, 0, 900, false));
    price_feed_tick(lt(2026, 3, 29, 10, 0));
    price_feed_get(&ps);
    CHECK_I(ps.total.n, 92);
    CHECK_F(ps.total.v[91], 25.0 + 9.1, 1e-3);
}


/* ----------------------------------------------------------- EPEX Predictor */
/* /prices: n entries from t0, 15 min apart, net exchange price 10 + i/100
 * ct/kWh; knownUntil = the start of the last real quarter hour. */
static char *epex_body(char *o, size_t cap, int64_t t0, int n, int64_t known_until)
{
    size_t p = snprintf(o, cap, "{\"prices\":[");
    char ts[40];
    for (int i = 0; i < n; i++) {
        iso(t0 + (int64_t)i * 900, ts, sizeof(ts));
        ts[19] = '\0';                               /* the API writes no milliseconds */
        time_t tt = (time_t)(t0 + (int64_t)i * 900);
        struct tm tm;
        localtime_r(&tt, &tm);
        p += snprintf(o + p, cap - p, "%s{\"startsAt\":\"%s%+03ld:00\",\"total\":%.4f}",
                      i ? "," : "", ts, tm.tm_gmtoff / 3600, 10.0 + i / 100.0);
    }
    iso(known_until, ts, sizeof(ts));
    snprintf(o + p, cap - p, "],\"knownUntil\":\"%s\"}", ts);
    return o;
}

/* Tibber's two days, then the forecast continues them to six days: real
 * prices stay as they are, the rest is exchange * 1.19 + the fees learnt from
 * Tibber, and `known` marks where the forecast starts. */
static void test_epex_extends_tibber(void)
{
    reset(true);
    f_cfg.epex_off = 0;
    int64_t t0 = lt(2026, 11, 10, 0, 0), t1 = lt(2026, 11, 11, 0, 0);
    f_push(200, tibber_body(b1, sizeof(b1), t0, 96, t1, 96, 900, false));
    price_feed_tick(lt(2026, 11, 10, 14, 0));
    CHECK(url_has("tibber"));
    f_push(200, epex_body(b2, sizeof(b2), t0, 577, lt(2026, 11, 11, 23, 45)));
    price_feed_tick(lt(2026, 11, 10, 14, 1));
    CHECK(url_has("https://epexpredictor.batzill.com/prices?region=DE&startTs=2026-11-09T23:00:00Z&hours=144"));
    price_feed_get(&ps);
    CHECK(strcmp(ps.src, "tibber") == 0);
    CHECK_I(ps.total.t0, t0);
    CHECK_I(ps.total.n, EM_MAX_SLOTS);
    CHECK_I(ps.known, 192);
    CHECK_I(ps.fc_fetched, lt(2026, 11, 10, 14, 1));
    CHECK_F(ps.total.v[5], 25.5, 1e-3);                  /* Tibber's, untouched */
    CHECK_F(ps.total.v[191], 30.0 + 9.5, 1e-3);
    float off = price_feed_offset_ct(NULL);
    CHECK_F(ps.energy.v[200], 12.0, 1e-3);
    CHECK_F(ps.total.v[200], 12.0f * 1.19f + off, 1e-3);
    CHECK_F(ps.total.v[575], (10.0f + 5.75f) * 1.19f + off, 1e-3);
    CHECK(isnan(ps.total.v[EM_MAX_SLOTS - 1]) == false);

    /* switched off: back to Tibber's two days, without a fetch */
    f_cfg.epex_off = 1;
    int calls = f_calls;
    price_feed_tick(lt(2026, 11, 10, 14, 2));
    price_feed_get(&ps);
    CHECK_I(ps.total.n, 192);
    CHECK_I(ps.known, 192);
    CHECK(!url_has("epexpredictor") || f_calls > calls);
    f_cfg.epex_off = 0;
    price_feed_tick(lt(2026, 11, 10, 14, 3));
    price_feed_get(&ps);
    CHECK_I(ps.total.n, EM_MAX_SLOTS);

    /* the next day, nothing reachable: everything moves along a day */
    price_feed_tick(lt(2026, 11, 11, 0, 10));
    price_feed_get(&ps);
    CHECK_I(ps.total.t0, t1);
    CHECK_I(ps.known, 96);
    CHECK_I(ps.total.n, EM_MAX_SLOTS - 96);
    CHECK_F(ps.total.v[0], 30.0, 1e-3);
    CHECK_F(ps.energy.v[104], 12.0, 1e-3);
}

/* No Tibber and Energy-Charts down: the EPEX series alone, its real part as
 * known prices. An unusable answer is an error of its own source. */
static void test_epex_alone(void)
{
    reset(false);
    f_cfg.epex_off = 0;
    int64_t t0 = lt(2026, 11, 10, 0, 0);
    f_push(500, "oops");                                 /* Energy-Charts */
    price_feed_tick(lt(2026, 11, 10, 9, 0));
    CHECK(url_has("energy-charts"));
    f_push(200, "{\"detail\":[]}");
    price_feed_tick(lt(2026, 11, 10, 9, 1));
    CHECK(url_has("epexpredictor"));
    pf_src_t src[PF_SRC_N];
    price_feed_sources(lt(2026, 11, 10, 9, 1), src);
    CHECK(src[PF_SRC_EPEX].used);
    CHECK_I(src[PF_SRC_EPEX].fails, 1);
    CHECK(strcmp(src[PF_SRC_EPEX].err, "EPEX Predictor: unerwartete Antwort") == 0);
    price_feed_get(&ps);
    CHECK_I(ps.total.n, 0);

    s_epexj.fails = 0; s_epexj.last_try = 0;             /* skip the backoff */
    f_push(200, epex_body(b2, sizeof(b2), t0, 577, lt(2026, 11, 10, 23, 45)));
    price_feed_tick(lt(2026, 11, 10, 9, 2));
    CHECK(url_has("epexpredictor"));
    price_feed_get(&ps);
    CHECK(strcmp(ps.src, "epex") == 0);
    CHECK_I(ps.total.t0, t0);
    CHECK_I(ps.total.n, EM_MAX_SLOTS);
    CHECK_I(ps.known, 96);
    CHECK_F(ps.total.v[0], 10.0f * 1.19f + PF_OFFSET_DEF, 1e-3);
    price_feed_sources(lt(2026, 11, 10, 9, 2), src);
    CHECK_I(src[PF_SRC_EPEX].fails, 0);
    CHECK_I(src[PF_SRC_EPEX].next, lt(2026, 11, 10, 12, 2));   /* every 3 h */
}

static void test_no_clock(void)
{
    reset(true);
    f_push(200, "{}");
    price_feed_request();
    price_feed_tick(0);
    price_feed_tick(1600000000);
    price_feed_tick(PF_CLOCK_OK - 1);
    CHECK_I(f_calls, 0);
    pf_job_t j = { 0 };
    CHECK(price_due(&j, 1600000000) == INT64_MAX);
    CHECK(mix_due(&j, 1600000000) == INT64_MAX);
    price_feed_get(&ps);
    CHECK_I(ps.total.n, 0);
}

/* A Tibber answer bigger than the buffer: an error, not half a day. */
static void test_too_big(void)
{
    reset(true);
    static char huge[PF_BUF_CAP + 100];
    memset(huge, ' ', sizeof(huge) - 1);
    huge[sizeof(huge) - 1] = '\0';
    f_push(200, huge);
    price_feed_tick(lt(2026, 10, 21, 10, 0));
    price_feed_get(&ps);
    CHECK(strcmp(ps.err, "Tibber: Antwort zu groß") == 0);
}

/* ----------------------------------------------------------- SMARD
 * One week file as SMARD writes it: 672 pairs from Monday, `known` of them
 * with a value, the rest null. */
static char sm_b[5][40 * 1024];
static char *smard_body(char *o, size_t cap, int64_t mon, int known, double mwh)
{
    int p = snprintf(o, cap, "{\"meta_data\":{\"version\":1,\"created\":1},\"series\":[");
    for (int i = 0; i < 672; i++) {
        long long ms = (long long)(mon + 900LL * i) * 1000;
        p += i < known ? snprintf(o + p, cap - p, "%s[%lld,%.2f]", i ? "," : "", ms, mwh)
                       : snprintf(o + p, cap - p, "%s[%lld,null]", i ? "," : "", ms);
    }
    snprintf(o + p, cap - p, "]}");
    return o;
}

static void test_smard_stands_in_for_energy_charts(void)
{
    reset(false);
    int64_t now = lt(2026, 10, 21, 10, 0), t0 = lt(2026, 10, 21, 0, 0), mon = lt(2026, 10, 19, 0, 0);
    s_ec.day = t0; s_ec.tomorrow = true; s_ec.last_try = s_ec.last_ok = now;   /* prices not due */
    s_mixj.fails = 1; s_mixj.last_try = now;                                 /* one failure: not yet */
    snprintf(s_mixj.err, sizeof(s_mixj.err), "Energy-Charts: HTTP 503");
    price_feed_tick(now + 10);
    CHECK_I(f_calls, 0);
    s_mixj.fails = 2;                                                        /* the second: SMARD steps in */
    snprintf(sm_b[0], sizeof(sm_b[0]), "{\"timestamps\":[%lld,%lld]}",
             (long long)(mon - 7 * 86400) * 1000, (long long)mon * 1000);
    f_push(200, sm_b[0]);
    f_push(200, smard_body(sm_b[1], sizeof(sm_b[1]), mon, 4 * 96, 1000.0));    /* sun: 4 GW, to the end of tomorrow */
    f_push(200, smard_body(sm_b[2], sizeof(sm_b[2]), mon, 4 * 96, 2500.0));    /* wind on land: 10 GW */
    f_push(200, smard_body(sm_b[3], sizeof(sm_b[3]), mon, 4 * 96, 500.0));     /* at sea: 2 GW */
    f_push(200, smard_body(sm_b[4], sizeof(sm_b[4]), mon, 4 * 96, 12500.0));   /* load: 50 GW */
    price_feed_tick(now + 20);
    CHECK(url_has("www.smard.de/app/chart_data/125/DE/index_quarterhour.json"));
    price_feed_get_mix(&gm);
    CHECK_I(gm.fetched, 0);                                                  /* nothing shown half done */
    for (int i = 0; i < 4; i++) price_feed_tick(now + 30 + i * 10);
    CHECK_I(f_calls, 5);
    char want[96];
    snprintf(want, sizeof(want), "/411/DE/411_DE_quarterhour_%lld.json", (long long)mon * 1000);
    CHECK(url_has(want));
    price_feed_get_mix(&gm);
    CHECK(strcmp(gm.src, "smard") == 0);
    CHECK(gm.err[0] == '\0');
    CHECK_I(gm.solar_gw.t0, t0);
    CHECK_I(gm.solar_gw.n, 192);                                             /* today and tomorrow */
    CHECK_F(gm.solar_gw.v[0], 4.0, 1e-3);
    CHECK_F(gm.wind_on_gw.v[191], 10.0, 1e-3);
    CHECK_F(gm.wind_off_gw.v[40], 2.0, 1e-3);
    CHECK_F(gm.ren.v[40], 32.0, 1e-3);                                       /* (4 + 10 + 2) / 50 */
    CHECK_F(gm.solar.v[40], 8.0, 1e-3);
    CHECK_F(gm.wind_on.v[40], 20.0, 1e-3);
    CHECK_F(gm.wind_off.v[40], 4.0, 1e-3);
    CHECK_I(s_smj.fails, 0);
    CHECK(s_smj.tomorrow);
    int c = f_calls;
    price_feed_tick(now + 120);                                              /* nothing more for 3 h */
    CHECK_I(f_calls, c);

    /* Energy-Charts still down an hour later: its error stays in the list
     * of sources, not over the numbers SMARD delivered */
    f_push(503, "");
    for (int64_t t = now + 600; t < now + 2000 && f_calls == c; t += 30) price_feed_tick(t);
    CHECK_I(f_calls, c + 1);
    CHECK(url_has("api.energy-charts.info/ren_share_forecast"));
    price_feed_get_mix(&gm);
    CHECK(gm.err[0] == '\0');
    CHECK(strcmp(gm.src, "smard") == 0);

    /* a broken file: no half week is published, the job fails */
    reset(false);
    s_ec.day = t0; s_ec.tomorrow = true; s_ec.last_try = s_ec.last_ok = now;
    s_mixj.fails = 2; s_mixj.last_try = now;
    f_push(200, sm_b[0]);
    f_push(200, "{\"series\":[[1,2],[3");
    price_feed_tick(now + 20);
    price_feed_tick(now + 30);
    CHECK_I(s_smj.fails, 1);
    price_feed_get_mix(&gm);
    CHECK_I(gm.fetched, 0);
    pf_src_t src[PF_SRC_N];
    price_feed_sources(now + 40, src);
    CHECK(src[PF_SRC_SMARD].used);
    CHECK(strstr(src[PF_SRC_SMARD].err, "SMARD") != NULL);
}

/* ENTSO-E prices: quarter hours, a left-out point repeats the one before,
 * and with a key Energy-Charts is not asked. */
static void test_entsoe_prices(void)
{
    reset(false);
    en_cfg();
    int64_t t0 = lt(2026, 10, 21, 0, 0), now = lt(2026, 10, 21, 14, 0);
    size_t p = en_head(b1, sizeof(b1));
    p += en_series(b1 + p, sizeof(b1) - p, EN_PX_HDR, "price.amount", t0, 96, 900, 100.0, 1.0, 5);
    p += en_series(b1 + p, sizeof(b1) - p, EN_PX_HDR, "price.amount", t0 + 86400, 96, 900, 200.0, 1.0, 0);
    snprintf(b1 + p, sizeof(b1) - p, EN_END);
    f_push(200, b1);
    price_feed_tick(now);
    CHECK_I(f_calls, 1);
    CHECK(url_has("https://web-api.tp.entsoe.eu/api?documentType=A44&in_Domain=10Y1001A1001A82H"
                  "&out_Domain=10Y1001A1001A82H&periodStart=202610202200&periodEnd=202610222200"
                  "&securityToken=" EN_KEY));
    CHECK(strcmp(f_accept, "application/xml") == 0);     /* else ENTSO-E answers JSON */
    CHECK(strncmp(f_url + 48, "securityToken", 13) != 0 && strstr(f_url, EN_KEY) - f_url > 48);   /* not in the log */
    price_feed_get(&ps);
    CHECK(strcmp(ps.src, "entsoe") == 0);
    CHECK(ps.err[0] == '\0');
    CHECK(ps.tomorrow);
    CHECK_I(ps.total.n, 192);
    CHECK_I(ps.known, 192);
    CHECK_F(ps.energy.v[0], 10.0, 1e-3);                 /* 100 EUR/MWh = 10 ct/kWh */
    CHECK_F(ps.total.v[0], 10.0 * 1.19 + 20.0, 1e-3);
    CHECK_F(ps.energy.v[4], 10.4, 1e-3);
    CHECK_F(ps.energy.v[5], 10.4, 1e-3);                 /* position 6 left out: as position 5 */
    CHECK_F(ps.energy.v[6], 10.6, 1e-3);
    CHECK_F(ps.energy.v[95], 10.4 + 9.0, 1e-3);          /* the last one left out too: until the period's end */
    CHECK_F(ps.energy.v[96], 20.0, 1e-3);
    CHECK_F(ps.energy.v[191], 29.5, 1e-3);

    /* nothing more: neither Energy-Charts' prices nor ENTSO-E again */
    int c = f_calls;
    price_feed_tick(now + 20);
    CHECK(!url_has("energy-charts.info/price") || f_calls == c);
    pf_src_t src[PF_SRC_N];
    price_feed_sources(now + 30, src);
    CHECK(src[PF_SRC_EN_PRICE].used && src[PF_SRC_EN_PRICE].tomorrow);
    CHECK_I(src[PF_SRC_EN_PRICE].fails, 0);
    CHECK(!src[PF_SRC_EC_PRICE].used);
}

/* Several series for the same hours: the day-ahead auction only, quarter
 * hours before hours, sequence 1 before 2. */
static void test_entsoe_which_series(void)
{
    reset(false);
    en_cfg();
    int64_t t0 = lt(2026, 10, 21, 0, 0), now = lt(2026, 10, 21, 10, 0);
    size_t p = en_head(b1, sizeof(b1));
    p += en_series(b1 + p, sizeof(b1) - p, "    <contract_MarketAgreement.type>A01</contract_MarketAgreement.type>\n",
                   "price.amount", t0, 24, 3600, 500.0, 0.0, 0);                       /* hourly, all 50 ct */
    p += en_series(b1 + p, sizeof(b1) - p, "    <contract_MarketAgreement.type>A01</contract_MarketAgreement.type>\n"
                   "    <classificationSequence_AttributeInstanceComponent.position>2"
                   "</classificationSequence_AttributeInstanceComponent.position>\n",
                   "price.amount", t0, 96, 900, 300.0, 0.0, 0);                        /* sequence 2: 30 ct */
    p += en_series(b1 + p, sizeof(b1) - p, EN_PX_HDR, "price.amount", t0, 48, 900, 100.0, 0.0, 0);   /* the one: 10 ct, half a day */
    p += en_series(b1 + p, sizeof(b1) - p, "    <contract_MarketAgreement.type>A07</contract_MarketAgreement.type>\n",
                   "price.amount", t0, 96, 900, 900.0, 0.0, 0);                        /* intraday auction */
    snprintf(b1 + p, sizeof(b1) - p, EN_END);
    f_push(200, b1);
    price_feed_tick(now);
    price_feed_get(&ps);
    CHECK_I(ps.total.n, 96);
    CHECK(!ps.tomorrow);
    CHECK_F(ps.energy.v[0], 10.0, 1e-3);
    CHECK_F(ps.energy.v[47], 10.0, 1e-3);
    CHECK_F(ps.energy.v[48], 30.0, 1e-3);                /* where sequence 1 ends: 2, not the hourly one */
    CHECK_F(ps.energy.v[95], 30.0, 1e-3);

    /* hourly only: each value covers its four quarter hours */
    reset(false);
    en_cfg();
    p = en_head(b1, sizeof(b1));
    p += en_series(b1 + p, sizeof(b1) - p, EN_PX_HDR, "price.amount", t0, 24, 3600, 100.0, 10.0, 0);
    snprintf(b1 + p, sizeof(b1) - p, EN_END);
    f_push(200, b1);
    price_feed_tick(now);
    price_feed_get(&ps);
    CHECK_F(ps.energy.v[3], 10.0, 1e-3);
    CHECK_F(ps.energy.v[4], 11.0, 1e-3);
    CHECK_F(ps.energy.v[95], 33.0, 1e-3);
}

/* A wrong key, no data, a broken answer -- and Energy-Charts stepping in. */
static void test_entsoe_errors(void)
{
    reset(false);
    int64_t t0 = lt(2026, 10, 21, 0, 0), now = lt(2026, 10, 21, 10, 0);
    en_cfg_px(t0, now);
    f_push(401, "Unauthorized");
    price_feed_tick(now);
    CHECK(url_has("entsoe"));
    price_feed_get(&ps);
    CHECK(ps.err[0] == '\0');                            /* Energy-Charts has not failed (yet) */
    pf_src_t src[PF_SRC_N];
    price_feed_sources(now + 5, src);
    CHECK(strcmp(src[PF_SRC_EN_PRICE].err, "ENTSO-E: Schl\xc3\xbcssel ung\xc3\xbcltig") == 0);
    CHECK(strstr(src[PF_SRC_EN_PRICE].err, EN_KEY) == NULL);

    /* Energy-Charts at the next tick */
    f_push(200, ec_body(b2, sizeof(b2), t0, 96, 900));
    price_feed_tick(now + 10);
    CHECK(url_has("energy-charts.info/price"));
    price_feed_get(&ps);
    CHECK(strcmp(ps.src, "energy-charts") == 0);
    CHECK_F(ps.energy.v[0], 10.0, 1e-3);
    CHECK(ps.err[0] == '\0');

    /* ENTSO-E back after its pause: it is asked again and takes over */
    size_t p = en_head(b1, sizeof(b1));
    p += en_series(b1 + p, sizeof(b1) - p, EN_PX_HDR, "price.amount", t0, 96, 900, 400.0, 0.0, 0);
    snprintf(b1 + p, sizeof(b1) - p, EN_END);
    f_push(200, b1);
    int c = f_calls;
    price_feed_tick(now + 200);
    CHECK_I(f_calls, c);                                 /* 5 min after a failure */
    price_feed_tick(now + 301);
    CHECK(url_has("entsoe"));
    price_feed_get(&ps);
    CHECK(strcmp(ps.src, "entsoe") == 0);
    CHECK_F(ps.energy.v[0], 40.0, 1e-3);

    /* both down: the error over the prices is ENTSO-E's */
    reset(false);
    en_cfg_px(t0, now);
    f_push(200, EN_NODATA);
    price_feed_tick(now);
    f_push(503, "");
    price_feed_tick(now + 10);
    price_feed_get(&ps);
    CHECK(strcmp(ps.err, "ENTSO-E: keine Preise f\xc3\xbcr heute") == 0);

    reset(false);
    en_cfg_px(t0, now);
    f_push(200, "<html>maintenance</html>");
    price_feed_tick(now);
    CHECK(strcmp(s_enp.err, "ENTSO-E: unerwartete Antwort") == 0);
    reset(false);
    en_cfg_px(t0, now);
    f_push(200, "<TimeSeries><Period><timeInterval><start>2026-10-20T22:00Z</start><end>2026-10-21T22:00Z</end>"
                "</timeInterval><resolution>PT15M</resolution><Point><position>97</position>"
                "<price.amount>1</price.amount></Point></Period></TimeSeries>");
    price_feed_tick(now);
    CHECK(strcmp(s_enp.err, "ENTSO-E: unerwartete Antwort") == 0);
}

/* With Tibber: ENTSO-E is second in line, as Energy-Charts was -- asked from
 * 13:00 while Tibber's tomorrow is late, and never over a Tibber price. */
static void test_entsoe_after_tibber(void)
{
    reset(true);
    int64_t t0 = lt(2026, 10, 21, 0, 0);
    en_cfg_px(t0, lt(2026, 10, 21, 12, 50));
    s_mixj = s_enm;
    f_push(200, tibber_body(b2, sizeof(b2), t0, 96, 0, 0, 900, false));
    price_feed_tick(lt(2026, 10, 21, 10, 0));
    int c = f_calls;
    price_feed_tick(lt(2026, 10, 21, 10, 1));
    CHECK(!url_has("entsoe") || f_calls == c);           /* Tibber is fine: not needed */

    f_push(200, b2);                                     /* 13:00: Tibber still without tomorrow */
    price_feed_tick(lt(2026, 10, 21, 13, 0));
    CHECK(url_has("tibber"));
    size_t p = en_head(b1, sizeof(b1));
    p += en_series(b1 + p, sizeof(b1) - p, EN_PX_HDR, "price.amount", t0, 192, 900, 100.0, 1.0, 0);
    snprintf(b1 + p, sizeof(b1) - p, EN_END);
    f_push(200, b1);
    price_feed_tick(lt(2026, 10, 21, 13, 1));
    CHECK(url_has("entsoe"));
    price_feed_get(&ps);
    CHECK(strcmp(ps.src, "tibber") == 0);
    CHECK_I(ps.total.n, 192);
    CHECK_F(ps.total.v[1], 25.1, 1e-3);                  /* Tibber's */
    CHECK_F(ps.energy.v[100], 20.0, 1e-3);               /* ENTSO-E's tomorrow */
    c = f_calls;
    price_feed_tick(lt(2026, 10, 21, 13, 2));
    CHECK(!url_has("energy-charts.info/price"));
}

/* Wind, sun and load from ENTSO-E: three requests, the shares computed,
 * Energy-Charts' mix not asked. */
static void test_entsoe_mix(void)
{
    static char g0[80 * 1024], g1[32 * 1024], g2[32 * 1024];
    reset(false);
    en_cfg();
    int64_t t0 = lt(2026, 10, 21, 0, 0), now = lt(2026, 10, 21, 14, 0);
    s_enp.day = t0; s_enp.tomorrow = true; s_enp.last_try = s_enp.last_ok = now;   /* prices are in */
#define PSR(t) "    <MktPSRType>\n      <psrType>" t "</psrType>\n    </MktPSRType>\n"
    size_t p = en_head(g0, sizeof(g0));
    p += en_series(g0 + p, sizeof(g0) - p, PSR("B16"), "quantity", t0, 192, 900, 4000.0, 0.0, 0);   /* sun 4 GW */
    p += en_series(g0 + p, sizeof(g0) - p, PSR("B19"), "quantity", t0, 192, 900, 10000.0, 0.0, 0);  /* wind on land */
    p += en_series(g0 + p, sizeof(g0) - p, PSR("B18"), "quantity", t0, 192, 900, 2000.0, 0.0, 0);   /* wind at sea */
    p += en_series(g0 + p, sizeof(g0) - p, PSR("B01"), "quantity", t0, 192, 900, 7000.0, 0.0, 0);   /* something else */
    snprintf(g0 + p, sizeof(g0) - p, EN_END);
    p = en_head(g1, sizeof(g1));                         /* intraday: the sun, 8:00-12:00 only, 6 GW */
    p += en_series(g1 + p, sizeof(g1) - p, PSR("B16"), "quantity", t0 + 8 * 3600, 16, 900, 6000.0, 0.0, 0);
    snprintf(g1 + p, sizeof(g1) - p, EN_END);
    p = en_head(g2, sizeof(g2));
    p += en_series(g2 + p, sizeof(g2) - p, "", "quantity", t0, 192, 900, 50000.0, 0.0, 0);          /* load 50 GW */
    snprintf(g2 + p, sizeof(g2) - p, EN_END);
    f_push(200, g0); f_push(200, g1); f_push(200, g2);
    price_feed_tick(now);
    CHECK(url_has("documentType=A69&processType=A01&in_Domain=10Y1001A1001A82H&periodStart=202610202200"));
    price_feed_get_mix(&gm);
    CHECK_I(gm.fetched, 0);                              /* nothing published mid-round */
    price_feed_tick(now + 10);
    CHECK(url_has("documentType=A69&processType=A40"));
    CHECK(strcmp(f_accept, "application/xml") == 0);
    price_feed_tick(now + 20);
    CHECK(url_has("documentType=A65&processType=A01&outBiddingZone_Domain=10Y1001A1001A82H"));
    CHECK_I(f_calls, 3);
    price_feed_get_mix(&gm);
    CHECK(strcmp(gm.src, "entsoe") == 0);
    CHECK(gm.err[0] == '\0');
    CHECK_I(gm.ren.n, 192);
    CHECK_F(gm.solar_gw.v[0], 4.0, 1e-3);
    CHECK_F(gm.solar_gw.v[32], 6.0, 1e-3);               /* intraday over day-ahead */
    CHECK_F(gm.solar_gw.v[47], 6.0, 1e-3);
    CHECK_F(gm.solar_gw.v[48], 4.0, 1e-3);
    CHECK_F(gm.wind_on_gw.v[100], 10.0, 1e-3);
    CHECK_F(gm.wind_off_gw.v[100], 2.0, 1e-3);
    CHECK_F(gm.ren.v[0], 32.0, 1e-3);                    /* (4 + 10 + 2) / 50 */
    CHECK_F(gm.ren.v[40], 36.0, 1e-3);
    CHECK_F(gm.solar.v[40], 12.0, 1e-3);
    CHECK_F(gm.wind_on.v[191], 20.0, 1e-3);
    CHECK(s_enm.tomorrow);

    /* nothing more for 3 h: neither ENTSO-E nor Energy-Charts' mix or SMARD */
    int c = f_calls;
    for (int64_t t = now + 30; t < now + 3 * 3600; t += 600) price_feed_tick(t);
    CHECK_I(f_calls, c);
    pf_src_t src[PF_SRC_N];
    price_feed_sources(now + 60, src);
    CHECK(src[PF_SRC_EN_MIX].used && !src[PF_SRC_MIX].used && !src[PF_SRC_SMARD].used);
    CHECK_I(src[PF_SRC_EN_MIX].next, now + 20 + 3 * 3600);

    /* no intraday forecast is no failure; no load forecast is */
    reset(false);
    en_cfg();
    s_enp.day = t0; s_enp.tomorrow = true; s_enp.last_try = s_enp.last_ok = now;
    f_push(200, g0); f_push(200, EN_NODATA); f_push(200, EN_NODATA);
    price_feed_tick(now); price_feed_tick(now + 10); price_feed_tick(now + 20);
    CHECK_I(s_enm_stage, 2);
    CHECK(strcmp(s_enm.err, "ENTSO-E: keine Lastprognose") == 0);
    /* ... the round resumes at the load after the pause, and is published */
    f_push(200, g2);
    price_feed_tick(now + 20 + 301);
    CHECK(url_has("documentType=A65"));
    price_feed_get_mix(&gm);
    CHECK(strcmp(gm.src, "entsoe") == 0);
    CHECK_F(gm.solar_gw.v[40], 4.0, 1e-3);

    /* ENTSO-E down twice: Energy-Charts' mix is asked again */
    reset(false);
    en_cfg();
    s_enp.day = t0; s_enp.tomorrow = true; s_enp.last_try = s_enp.last_ok = now;
    price_feed_tick(now);                                /* no connection */
    CHECK_I(s_enm.fails, 1);
    c = f_calls;
    price_feed_tick(now + 60);
    CHECK_I(f_calls, c);                                 /* one failure: wait */
    price_feed_tick(now + 301);
    CHECK_I(s_enm.fails, 2);
    f_push(200, mix_body(b3, sizeof(b3), t0, 96));
    price_feed_tick(now + 311);
    CHECK(url_has("ren_share_forecast"));
    price_feed_get_mix(&gm);
    CHECK(strcmp(gm.src, "energy-charts") == 0);
#undef PSR
}

int main(void)
{
    setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1);
    tzset();
    RUN(test_before_first_tick);
    RUN(test_iso);
    RUN(test_tibber_today);
    RUN(test_tibber_tomorrow);
    RUN(test_tibber_before_t0);
    RUN(test_tibber_hourly);
    RUN(test_tibber_errors);
    RUN(test_energy_charts);
    RUN(test_fallback);
    RUN(test_ec_fills_a_late_tomorrow);
    RUN(test_rev_follows_the_content);
    RUN(test_mix);
    RUN(test_schedule_price);
    RUN(test_schedule_mix);
    RUN(test_schedule_tick);
    RUN(test_generation);
    RUN(test_generation_evening);
    RUN(test_generation_backoff);
    RUN(test_dst);
    RUN(test_no_clock);
    RUN(test_too_big);
    RUN(test_epex_extends_tibber);
    RUN(test_epex_alone);
    RUN(test_smard_stands_in_for_energy_charts);
    RUN(test_entsoe_prices);
    RUN(test_entsoe_which_series);
    RUN(test_entsoe_errors);
    RUN(test_entsoe_after_tibber);
    RUN(test_entsoe_mix);
    return t_report("price_feed");
}
