#include "meter_web.h"
#include "webauth.h"
#include "modbus_tcp.h"
#include "modbus_rtu.h"
#include "mb_trace.h"
#include "sock_census.h"
#include "nvs_store.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "meter_web";

/* esp_http_server dispatches requests from a single task, so handlers never run
 * concurrently -- a static response buffer avoids putting 3 kB on the (6 kB)
 * server stack. */
#define JSON_CAP  3840
/* Never start another device row without this much room left: the served +
 * manip tail that follows the loop is ~600 B (with the request/answer
 * counters and the last answer sent) and must always fit. Cap and tail grew
 * by the same 256 B, so the room for device rows is what it was. (The cap
 * alone grew by another 256 B for "bat_has" and "last": 8 rows x 26 B.) */
#define JSON_TAIL 956
static EXT_RAM_BSS_ATTR char s_json[JSON_CAP];

/* Append to `buf` and return the new offset, saturating at cap-1 instead of
 * running past it. snprintf returns what it WOULD have written, so tracking the
 * offset with a bare `o += snprintf(...)` lets `o` overshoot `cap` and turns
 * the next `cap - o` into a huge size_t -- this keeps that impossible. */
static int jcat(char *buf, size_t cap, int o, const char *fmt, ...)
{
    if (o < 0 || (size_t)o >= cap) return (int)cap - 1;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + o, cap - (size_t)o, fmt, ap);
    va_end(ap);
    if (n < 0) return o;
    o += n;
    return ((size_t)o >= cap) ? (int)cap - 1 : o;
}

/* Copy a user-configured label/IP into a JSON string body. Device names come
 * from the on-device settings UI, so a quote or backslash in one must not be
 * able to break the document. */
static void jesc(char *dst, size_t cap, const char *src)
{
    size_t o = 0;
    for (; src && *src && o + 2 < cap; src++) {
        unsigned char c = (unsigned char)*src;
        if (c == '"' || c == '\\') { dst[o++] = '\\'; dst[o++] = (char)c; }
        else if (c >= 0x20)          { dst[o++] = (char)c; }
        /* control characters are simply dropped */
    }
    dst[o] = '\0';
}

/* The page itself lives in the /deye hub (deye.html, tab "meter"). Keep /meter
 * as a bookmarkable alias that redirects there rather than serving a second
 * copy of the same markup. */
static esp_err_t page_handler(httpd_req_t *req)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "/deye#meter");
    return httpd_resp_send(req, NULL, 0);
}

/* Parse a float query parameter, or `def` if absent/invalid. */
static float qparam_f(const char *q, const char *key, float def)
{
    char v[20];
    if (httpd_query_key_value(q, key, v, sizeof(v)) != ESP_OK) return def;
    char *end = NULL;
    float f = strtof(v, &end);
    return (end && end != v) ? f : def;
}

static int qparam_i(const char *q, const char *key, int def)
{
    char v[20];
    if (httpd_query_key_value(q, key, v, sizeof(v)) != ESP_OK) return def;
    return atoi(v);
}

/* GET /api/meter -> everything the page shows, in one poll. */
static esp_err_t values_handler(httpd_req_t *req)
{
    mb_dev_live_t dl[MB_MAX_DEVICES];
    int n = modbus_tcp_get_device_live(dl, MB_MAX_DEVICES);
    int gslot = modbus_tcp_grid_slot();

    mb_served_t sv;
    modbus_rtu_get_served(&sv);
    mb_manip_cfg_t m;
    modbus_rtu_get_manip(&m);

    int o = 0;
    o = jcat(s_json, JSON_CAP, o, "{\"meters\":[");
    for (int i = 0; i < n; i++) {
        if (o > JSON_CAP - JSON_TAIL) break;
        mb_phases_t ph;
        bool has = modbus_tcp_get_phases(i, &ph);
        char name[2 * sizeof(dl[i].name)], ip[2 * sizeof(dl[i].ip)];
        jesc(name, sizeof(name), dl[i].name);
        jesc(ip,   sizeof(ip),   dl[i].ip);

        /* rc = numeric mb_role_t so the page can decide per role what "power"
         * means without matching German labels; pv/w/soc mirror /api/devices:
         * for a Fronius INVERTER the production is pv, w is the hybrid's
         * battery, soc its state of charge. ptot stays the meter total.
         * grid = has the grid-meter role, act = the one that steers the Deye.
         * pv_ok / bat_ok / soc_ok say whether pv / w (as BATTERY power) / soc
         * were measured in the last round: the numbers start at 0, and a
         * hybrid whose DC or SoC read failed still answers -- "Akku 0 W" or
         * "0 %" on the page was a missing value, not a measurement. Same
         * names as /api/devices.
         * bat_has is something else: whether the device HAS a battery
         * (mb_dev_has_battery) -- the page shows the battery line by this
         * and never by the two flags, which only say whether a battery that
         * exists could be measured. last = which of pv / w / soc the last
         * ANSWERED round measured (bit 0 / 1 / 2, mb_dev_last_mask): what a
         * device that has gone quiet is shown with as its last reading. */
        o = jcat(s_json, JSON_CAP, o,
                 "%s{\"idx\":%d,\"id\":\"%08lx\",\"name\":\"%s\",\"ip\":\"%s\",\"slave\":%u,"
                 "\"mfr\":\"%s\",\"role\":\"%s\",\"rc\":%u,\"grid\":%d,\"act\":%d,\"conn\":%d,"
                 "\"phases\":%d,\"age\":%u,\"ptot\":%.0f,"
                 "\"pv\":%.0f,\"w\":%.0f,\"soc\":%.0f,\"inv\":%d,"
                 "\"pv_ok\":%s,\"bat_ok\":%s,\"soc_ok\":%s,\"bat_has\":%s,\"last\":%u",
                 i ? "," : "", i, (unsigned long)mb_dev_id(dl[i].ip, dl[i].port, dl[i].slave),
                 name, ip, dl[i].slave,
                 modbus_tcp_mfr_name(dl[i].mfr), modbus_tcp_role_name(dl[i].role),
                 dl[i].role, dl[i].role == MB_ROLE_GRID ? 1 : 0, i == gslot ? 1 : 0,
                 dl[i].connected ? 1 : 0,
                 has ? 1 : 0, (unsigned)(has ? ph.age_ms : 0),
                 has ? ph.p_total : dl[i].w,
                 dl[i].pv_w, dl[i].w, dl[i].soc, dl[i].invert ? 1 : 0,
                 mb_dev_pv_ok(&dl[i])  ? "true" : "false",
                 mb_dev_bat_ok(&dl[i]) ? "true" : "false",
                 mb_dev_soc_ok(&dl[i]) ? "true" : "false",
                 dl[i].bat_has         ? "true" : "false",
                 mb_dev_last_mask(&dl[i]));
        if (has)
            o = jcat(s_json, JSON_CAP, o,
                     ",\"v\":[%.1f,%.1f,%.1f],\"i\":[%.2f,%.2f,%.2f],"
                     "\"p\":[%.0f,%.0f,%.0f]",
                     ph.v[0], ph.v[1], ph.v[2], ph.i[0], ph.i[1], ph.i[2],
                     ph.p[0], ph.p[1], ph.p[2]);
        mb_energy_t en;
        if (modbus_tcp_get_energy(i, &en))
            o = jcat(s_json, JSON_CAP, o, ",\"imp_kwh\":%.2f,\"exp_kwh\":%.2f,\"en_age\":%u",
                     en.import_kwh, en.export_kwh, (unsigned)en.age_ms);
        o = jcat(s_json, JSON_CAP, o, "}");
    }
    o = jcat(s_json, JSON_CAP, o,
             "],\"served\":{\"fresh\":%d,\"per_phase\":%d,\"est\":%d,\"slave\":%d,"
             "\"quiet\":%d,\"hold\":%u,\"stale\":%u,"
             "\"sp\":%d,\"req\":%u,\"age\":%u,\"ans\":%u,\"ans_age\":%u,\"skip\":%u,"
             "\"real\":[%.0f,%.0f,%.0f],\"real_total\":%.0f,"
             "\"p\":[%.0f,%.0f,%.0f],\"total\":%.0f,"
             "\"v\":[%.1f,%.1f,%.1f],\"i\":[%.2f,%.2f,%.2f],",
             sv.fresh ? 1 : 0, sv.per_phase ? 1 : 0, sv.phase_est ? 1 : 0, sv.slave_running ? 1 : 0,
             sv.quiet ? 1 : 0, (unsigned)sv.hold_s, (unsigned)sv.stale_s,
             /* req/age = valid requests the Deye SENT; ans/ans_age = answers
              * we gave; skip = requests left unanswered on purpose (quiet). */
             sv.setpoint, (unsigned)sv.requests, (unsigned)sv.age_ms,
             (unsigned)sv.answered, (unsigned)sv.answer_age_ms, (unsigned)sv.skipped,
             sv.real_p[0], sv.real_p[1], sv.real_p[2], sv.real_total,
             sv.served_p[0], sv.served_p[1], sv.served_p[2], sv.served_total,
             sv.served_v[0], sv.served_v[1], sv.served_v[2],
             sv.served_i[0], sv.served_i[1], sv.served_i[2]);
    /* p/total above are a preview, recomputed for this request. `sent` is the
     * last answer that really went to the Deye (ok = 0: none since boot;
     * fresh = 0: it was the 0 W bridge). */
    o = jcat(s_json, JSON_CAP, o,
             "\"sent\":{\"ok\":%d,\"fresh\":%d,\"p\":[%.0f,%.0f,%.0f],\"total\":%.0f}},",
             sv.sent_valid ? 1 : 0, sv.sent_fresh ? 1 : 0,
             sv.sent_p[0], sv.sent_p[1], sv.sent_p[2], sv.sent_total);
    o = jcat(s_json, JSON_CAP, o,
             "\"manip\":{\"en\":%d,\"ph\":[{\"mode\":%u,\"val\":%.1f},"
             "{\"mode\":%u,\"val\":%.1f},{\"mode\":%u,\"val\":%.1f}]}}",
             m.enabled ? 1 : 0,
             m.ph[0].mode, m.ph[0].value,
             m.ph[1].mode, m.ph[1].value,
             m.ph[2].mode, m.ph[2].value);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, s_json);
}

/* GET /api/meter/compare -> the grid meters side by side.
 *
 * Reading only: nothing here touches which meter steers. Every enabled device
 * with role "Netz" (up to MB_CMP_METERS) is polled anyway; modbus_tcp files
 * its readings in 2-s sections over the last ten minutes, and this evaluates
 * every pair of them (mb_cmp_eval, modbus_tcp.h):
 *   diff_w / absdiff_w   mean deviation b - a (and its magnitude), total and
 *                        per phase -- a single swapped phase shows here
 *   sign                 sections in which the two contradict in sign
 *   miss_a / miss_b      sections without a reading of that meter (dropouts)
 *   pairs / pairs_ph     sections both delivered a total / their phases in
 * Next to it, which device steers (`ctrl`) and whose energy counters go to
 * Home Assistant over MQTT (`mqtt_energy`): the first enabled Eltako with
 * role "Netz" (mqtt_fwd.c, en_slots) -- that can be another device than the
 * one that steers. -1 = none. */
static esp_err_t compare_handler(httpd_req_t *req)
{
    mb_dev_live_t dl[MB_MAX_DEVICES];
    int n = modbus_tcp_get_device_live(dl, MB_MAX_DEVICES);
    int ctrl = modbus_tcp_grid_slot();
    int mqtt = -1;
    for (int i = 0; i < n && mqtt < 0; i++)
        if (dl[i].enabled && dl[i].mfr == MB_MFR_ELTAKO && dl[i].role == MB_ROLE_GRID) mqtt = i;

    uint8_t slot[MB_CMP_METERS] = { 0 };
    int nm = modbus_tcp_cmp_meters(slot);
    int64_t now_ms = 0;
    mb_cmp_t *ring = nm >= 2 ? modbus_tcp_cmp_snapshot(&now_ms) : NULL;

    int o = 0;
    o = jcat(s_json, JSON_CAP, o,
             "{\"available\":%s,\"slot_ms\":%d,\"window_max_s\":%d,"
             "\"ctrl\":%d,\"mqtt_energy\":%d,\"same\":%s,\"meters\":[",
             ring ? "true" : "false", MB_CMP_SLOT_MS,
             (MB_CMP_SLOTS - 1) * (MB_CMP_SLOT_MS / 1000), ctrl, mqtt,
             (ctrl >= 0 && ctrl == mqtt) ? "true" : "false");
    bool first = true;
    for (int k = 0; k < nm; k++) {
        int i = slot[k];
        if (i >= n) continue;
        char name[2 * sizeof(dl[i].name)], ip[2 * sizeof(dl[i].ip)];
        jesc(name, sizeof(name), dl[i].name);
        jesc(ip,   sizeof(ip),   dl[i].ip);
        o = jcat(s_json, JSON_CAP, o,
                 "%s{\"idx\":%d,\"name\":\"%s\",\"ip\":\"%s\",\"slave\":%u,\"mfr\":\"%s\","
                 "\"conn\":%d,\"inv\":%d,\"ctrl\":%d,\"mqtt_energy\":%d}",
                 first ? "" : ",", i, name, ip, dl[i].slave, modbus_tcp_mfr_name(dl[i].mfr),
                 dl[i].connected ? 1 : 0, dl[i].invert ? 1 : 0,
                 i == ctrl ? 1 : 0, i == mqtt ? 1 : 0);
        first = false;
    }
    o = jcat(s_json, JSON_CAP, o, "],\"pairs\":[");
    first = true;
    for (int a = 0; ring && a < nm; a++) {
        for (int b = a + 1; b < nm; b++) {
            mb_cmp_result_t r;
            mb_cmp_eval(ring, a, b, now_ms, &r);
            o = jcat(s_json, JSON_CAP, o,
                     "%s{\"a\":%d,\"b\":%d,\"window_s\":%u,\"slots\":%u,"
                     "\"pairs\":%u,\"pairs_ph\":%u,\"miss_a\":%u,\"miss_b\":%u,"
                     "\"mean_a_w\":%.0f,\"mean_b_w\":%.0f,\"diff_w\":%.1f,\"absdiff_w\":%.1f,"
                     "\"sign\":%u,\"phase\":[",
                     first ? "" : ",", slot[a], slot[b], (unsigned)r.window_s, (unsigned)r.slots,
                     (unsigned)r.pairs, (unsigned)r.pairs_ph, (unsigned)r.miss_a, (unsigned)r.miss_b,
                     r.mean_a_w, r.mean_b_w, r.diff_w, r.absdiff_w, (unsigned)r.sign);
            for (int k = 0; k < 3; k++)
                o = jcat(s_json, JSON_CAP, o, "%s{\"diff_w\":%.1f,\"absdiff_w\":%.1f,\"sign\":%u}",
                         k ? "," : "", r.ph_diff_w[k], r.ph_absdiff_w[k], (unsigned)r.ph_sign[k]);
            o = jcat(s_json, JSON_CAP, o, "]}");
            first = false;
        }
    }
    o = jcat(s_json, JSON_CAP, o, "]}");
    free(ring);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, s_json);
}

/* These endpoints CHANGE something and were reachable with GET only. A GET is
 * supposed to be safe to repeat and to fetch ahead: a link preview, a browser
 * prefetch or a crawler on the LAN could move the setpoint (RFC 9110, 9.2.1).
 * They are registered for POST now, with the same parameters in the query
 * string and the same password check. GET keeps working in this release so
 * existing home-automation calls do not break -- it leaves one warning per
 * endpoint in the log and will be removed. */
static void get_deprecated(httpd_req_t *req, bool *warned, const char *uri)
{
    if (req->method != HTTP_GET || *warned) return;
    *warned = true;
    ESP_LOGW(TAG, "GET %s changes state -- deprecated, use POST with the same "
                  "parameters; GET will be removed in a later release", uri);
}

/* GET /api/meter/manip?en=&m1=&v1=&m2=&v2=&m3=&v3=[&sp=]
 *
 * Every parameter is optional and defaults to the value in force, so the page
 * can send a single knob. `sp` additionally moves the grid setpoint. */
static esp_err_t manip_handler(httpd_req_t *req)
{
    /* This is a WRITING endpoint: it changes what the inverter is told and
     * moves the grid setpoint. */
    if (!web_auth_ok(req)) return ESP_OK;
    static bool warned;
    get_deprecated(req, &warned, "/api/meter/manip");

    char q[160];
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK)
        return httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"no query\"}");

    mb_manip_cfg_t m;
    modbus_rtu_get_manip(&m);

    m.enabled = qparam_i(q, "en", m.enabled) ? 1 : 0;
    for (int k = 0; k < 3; k++) {
        char km[4] = { 'm', (char)('1' + k), 0 };
        char kv[4] = { 'v', (char)('1' + k), 0 };
        int mode = qparam_i(q, km, m.ph[k].mode);
        if (mode < 0 || mode >= MB_PH_MODE_COUNT)
            return httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"bad mode\"}");
        m.ph[k].mode  = (uint8_t)mode;
        m.ph[k].value = qparam_f(q, kv, m.ph[k].value);
    }

    /* Setpoint is a separate NVS value but belongs to the same control chain --
     * accept it here so the page has one place to steer from. */
    char spv[16];
    if (httpd_query_key_value(q, "sp", spv, sizeof(spv)) == ESP_OK) {
        int sp = atoi(spv);
        if (sp < -30000 || sp > 30000)
            return httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"bad sp\"}");
        modbus_rtu_set_grid_setpoint(sp);
    }

    esp_err_t e = modbus_rtu_set_manip(&m);
    ESP_LOGW(TAG, "manip set via web: en=%u", m.enabled);

    char buf[64];
    snprintf(buf, sizeof(buf), "{\"ok\":%s}", e == ESP_OK ? "true" : "false");
    return httpd_resp_sendstr(req, buf);
}

/* POST /api/meter/src?idx=N (GET: deprecated) -> make device slot N the grid meter the Deye
 * regulates on (modbus_tcp_set_grid_meter). Writing: it changes the value
 * the inverter steers by. */
static esp_err_t src_handler(httpd_req_t *req)
{
    if (!web_auth_ok(req)) return ESP_OK;
    static bool warned;
    get_deprecated(req, &warned, "/api/meter/src");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    char q[32];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK)
        return httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"no query\"}");
    /* gain=NN: damping for a late meter, in percent (tuning, RAM only). */
    int gain = qparam_i(q, "gain", -1);
    if (gain >= 0) {
        modbus_tcp_set_slow_gain_pct(gain);
        if (qparam_i(q, "idx", -1) < 0) {
            char b[48];
            snprintf(b, sizeof(b), "{\"ok\":true,\"gain\":%d}", modbus_tcp_get_slow_gain_pct());
            return httpd_resp_sendstr(req, b);
        }
    }
    int idx = qparam_i(q, "idx", -1);
    esp_err_t e = modbus_tcp_set_grid_meter(idx);
    if (e == ESP_ERR_INVALID_ARG)
        return httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"kein aktiver Netz-Zaehler\"}");
    ESP_LOGW(TAG, "grid meter for the Deye set via web: slot %d", idx);
    return httpd_resp_sendstr(req, e == ESP_OK ? "{\"ok\":true}" : "{\"ok\":false,\"err\":\"NVS\"}");
}

/* GET /api/mbtrace[?n=30]  ·  POST /api/mbtrace?level=off|errors|all[&dev=0,4|*]
 * (level/dev over GET still work, deprecated)
 *
 * The Modbus-TCP trace (mb_trace.h): what goes out over MQTT, the per-device
 * counters since boot, and the last n records of every device. level/dev
 * change the MQTT output (and are kept in NVS), which is why they need the
 * web password when one is set; reading is open like the rest of /api. */
#define TRACE_JSON_CAP  16384
#define TRACE_MAX_RECS  40
static EXT_RAM_BSS_ATTR char      s_tj[TRACE_JSON_CAP];
static EXT_RAM_BSS_ATTR mbt_rec_t s_trecs[TRACE_MAX_RECS];

static esp_err_t trace_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    char q[64] = "";
    int nrec = 30;
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        char lv[12], dv[20];
        bool has_l = httpd_query_key_value(q, "level", lv, sizeof(lv)) == ESP_OK;
        bool has_d = httpd_query_key_value(q, "dev",   dv, sizeof(dv)) == ESP_OK;
        if (has_l || has_d) {
            if (!web_auth_ok(req)) return ESP_OK;
            static bool warned;
            get_deprecated(req, &warned, "/api/mbtrace?level=/dev=");
            uint8_t cl, cm;
            mbt_get_cfg(&cl, &cm);
            int l = has_l ? mbt_level_parse(lv) : cl;
            int m = has_d ? mbt_mask_parse(dv) : cm;
            if (l < 0 || m < 0)
                return httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"level=off|errors|all, dev=0,4|*\"}");
            mbt_set_cfg((uint8_t)l, (uint8_t)m);
            nvs_store_set_mbt((uint8_t)l, (uint8_t)m);
            ESP_LOGI(TAG, "Modbus trace via web -> %s, devices 0x%02x", mbt_level_name(l), m);
        }
        nrec = qparam_i(q, "n", nrec);
        if (nrec < 0) nrec = 0;
        if (nrec > TRACE_MAX_RECS) nrec = TRACE_MAX_RECS;
    }

    uint8_t lvl, mask;
    mbt_get_cfg(&lvl, &mask);
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    mb_dev_live_t dl[MB_MAX_DEVICES];
    int nd = modbus_tcp_get_device_live(dl, MB_MAX_DEVICES);

    int o = jcat(s_tj, TRACE_JSON_CAP, 0, "{\"level\":\"%s\",\"mask\":%u,\"up\":%lu,\"since_boot\":[",
                 mbt_level_name(lvl), mask, (unsigned long)now);
    bool first = true;
    for (int d = 0; d < nd && d < MBT_DEVS; d++) {
        mbt_stats_t st;
        if (!mbt_stats(d, false, false, now, &st)) continue;
        if (!st.req && !st.conn_ok && !st.conn_fail) continue;
        char nm[2 * sizeof(dl[d].name)];
        jesc(nm, sizeof(nm), dl[d].name[0] ? dl[d].name : modbus_tcp_mfr_name(dl[d].mfr));
        o = jcat(s_tj, TRACE_JSON_CAP, o, "%s", first ? "" : ",");
        int n = mbt_stats_json(d, &st, now, nm, NULL, s_tj + o, TRACE_JSON_CAP - (size_t)o);
        if (n > 0) { o += n; first = false; }
    }
    o = jcat(s_tj, TRACE_JSON_CAP, o, "],\"recent\":[");

    /* The last nrec records, newest last: walk back from the end of the ring
     * in steps, then print in order. */
    uint32_t last = mbt_last_seq();
    uint32_t from = last > (uint32_t)nrec ? last - (uint32_t)nrec : 0;
    int n = nrec ? mbt_since(from, s_trecs, nrec, NULL) : 0;
    for (int i = 0; i < n; i++) {
        const mbt_rec_t *r = &s_trecs[i];
        char nm[2 * sizeof(dl[0].name)] = "", ip[2 * sizeof(dl[0].ip)] = "";
        if (r->dev < nd) {
            jesc(nm, sizeof(nm), dl[r->dev].name[0] ? dl[r->dev].name : modbus_tcp_mfr_name(dl[r->dev].mfr));
            jesc(ip, sizeof(ip), dl[r->dev].ip);
        }
        if (o > TRACE_JSON_CAP - 400) break;
        o = jcat(s_tj, TRACE_JSON_CAP, o, "%s", i ? "," : "");
        int k = mbt_rec_json(r, nm, ip, s_tj + o, TRACE_JSON_CAP - (size_t)o);
        if (k > 0) o += k;
    }
    o = jcat(s_tj, TRACE_JSON_CAP, o, "],\"sockets\":");
    int k = sock_census_json(s_tj + o, TRACE_JSON_CAP - (size_t)o);
    o = k > 0 ? o + k : jcat(s_tj, TRACE_JSON_CAP, o, "null");
    o = jcat(s_tj, TRACE_JSON_CAP, o, "}");
    return httpd_resp_sendstr(req, s_tj);
}

void meter_web_register(httpd_handle_t server)
{
    httpd_uri_t page  = { .uri = "/meter",            .method = HTTP_GET, .handler = page_handler };
    httpd_uri_t vals  = { .uri = "/api/meter",        .method = HTTP_GET, .handler = values_handler };
    httpd_uri_t manip = { .uri = "/api/meter/manip",  .method = HTTP_GET, .handler = manip_handler };
    httpd_register_uri_handler(server, &page);
    httpd_register_uri_handler(server, &vals);
    httpd_register_uri_handler(server, &manip);
    httpd_uri_t src   = { .uri = "/api/meter/src",    .method = HTTP_GET, .handler = src_handler };
    httpd_register_uri_handler(server, &src);
    httpd_uri_t trc   = { .uri = "/api/mbtrace",      .method = HTTP_GET, .handler = trace_handler };
    httpd_register_uri_handler(server, &trc);
    httpd_uri_t cmp   = { .uri = "/api/meter/compare", .method = HTTP_GET, .handler = compare_handler };
    httpd_register_uri_handler(server, &cmp);
    /* The same handlers for POST, parameters still in the query string: what
     * changes something belongs on POST (see get_deprecated). */
    httpd_uri_t manip_p = { .uri = "/api/meter/manip", .method = HTTP_POST, .handler = manip_handler };
    httpd_uri_t src_p   = { .uri = "/api/meter/src",   .method = HTTP_POST, .handler = src_handler };
    httpd_uri_t trc_p   = { .uri = "/api/mbtrace",     .method = HTTP_POST, .handler = trace_handler };
    httpd_register_uri_handler(server, &manip_p);
    httpd_register_uri_handler(server, &src_p);
    httpd_register_uri_handler(server, &trc_p);
    ESP_LOGI(TAG, "/meter routes registered");
}
