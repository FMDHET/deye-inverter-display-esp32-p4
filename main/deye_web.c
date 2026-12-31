#include "deye_web.h"
#include "modbus_rtu.h"
#include "deye_ctrl.h"
#include "webauth.h"
#include "modbus_gw.h"
#include "modbus_tcp.h"
#include "fronius_meter.h"
#include "eff_sweep.h"
#include "nvs_store.h"
#include "em_cfg.h"
#include "https_get.h"
#include "esp_freertos_hooks.h"
#include "energy_mgr.h"
#include "price_feed.h"
#include "pv_forecast.h"
#include "load_profile.h"
#include "load_hist.h"
#include "em_hist.h"
#include "bat_lock.h"
#include "deye_force.h"
#include "fronius_storage.h"
#include "bat_cost.h"
#include "load_weather.h"
#include "em_savings.h"
#include "ctl_log.h"
#include "ctl_who.h"
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_attr.h"
#include "lwip/inet.h"

#include <stdarg.h>
#include <stddef.h>
#include <math.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "deye_web";

/* deye.html via EMBED_TXTFILES. */
extern const char deye_html_start[] asm("_binary_deye_html_start");

static esp_err_t page_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, deye_html_start, HTTPD_RESP_USE_STRLEN);
}

/* Parse an integer query parameter, or `def` if absent/invalid. */
static int qparam_int(httpd_req_t *req, const char *key, int def)
{
    char q[96], v[16];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK) return def;
    if (httpd_query_key_value(q, key, v, sizeof(v)) != ESP_OK)   return def;
    return atoi(v);
}

/* GET /deye/read?addr=&count= -> {"ok":true,"addr":N,"vals":[...]} */
static esp_err_t read_handler(httpd_req_t *req)
{
    int addr  = qparam_int(req, "addr",  -1);
    int count = qparam_int(req, "count",  1);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    if (addr < 0 || addr > 65535 || count < 1 || count > 64)
        return httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"bad args\"}");

    uint16_t vals[64];
    int rc = modbus_rtu_deye_read((uint16_t)addr, (uint16_t)count, vals);

    char buf[760];
    int o = 0;
    if (rc != 0) {
        o += snprintf(buf + o, sizeof(buf) - o,
                      "{\"ok\":false,\"rc\":%d,\"addr\":%d}", rc, addr);
    } else {
        o += snprintf(buf + o, sizeof(buf) - o,
                      "{\"ok\":true,\"addr\":%d,\"data\":[", addr);
        for (int i = 0; i < count && o < (int)sizeof(buf) - 12; i++)
            o += snprintf(buf + o, sizeof(buf) - o, "%s%u", i ? "," : "", vals[i]);
        o += snprintf(buf + o, sizeof(buf) - o, "]}");
    }
    return httpd_resp_sendstr(req, buf);
}

/* These endpoints CHANGE something and were reachable with GET only. A GET is
 * supposed to be safe to repeat and to fetch ahead: a link preview, a browser
 * prefetch or a crawler on the LAN could write a register (RFC 9110, 9.2.1).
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

/* POST /deye/write?addr=&val=[&n=] -> {"ok":bool,"rc":N} (FC06 single register).
 * GET: deprecated, see above. */
static esp_err_t write_handler(httpd_req_t *req)
{
    /* Writing arbitrary registers into the inverter -- the most dangerous
     * endpoint on the device. */
    if (!web_auth_ok(req)) return ESP_OK;
    static bool warned;
    get_deprecated(req, &warned, "/deye/write");

    int addr = qparam_int(req, "addr", -1);
    int val  = qparam_int(req, "val",  -1);
    /* n > 1: the same value into addr .. addr+n-1 (e.g. all six TOU power
     * registers 154..159 at once), one write each, stopping at the first
     * failure -- `done` says how far it got. */
    int n    = qparam_int(req, "n", 1);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    if (addr < 0 || addr > 65535 || val < 0 || val > 65535 || n < 1 || n > 64 || addr + n - 1 > 65535)
        return httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"bad args (n 1..64)\"}");

    int rc = 0, done = 0;
    for (; done < n; done++) {
        rc = modbus_rtu_deye_write((uint16_t)(addr + done), (uint16_t)val);
        if (rc != 0) break;
    }
    if (n == 1) ESP_LOGW(TAG, "write reg %d = %d -> rc=%d", addr, val, rc);
    else        ESP_LOGW(TAG, "write regs %d..%d = %d -> %d of %d, rc=%d", addr, addr + n - 1, val, done, n, rc);

    char buf[128];
    snprintf(buf, sizeof(buf), "{\"ok\":%s,\"rc\":%d,\"addr\":%d,\"val\":%d,\"n\":%d,\"done\":%d}",
             rc == 0 ? "true" : "false", rc, addr, val, n, done);
    return httpd_resp_sendstr(req, buf);
}

/* ------------------- live values the Deye reports -------------------- */

/* esp_http_server dispatches from a single task, so handlers never run
 * concurrently -- a static buffer keeps ~1.5 kB off the (6 kB) server stack. */
#define LIVE_CAP 3072
static EXT_RAM_BSS_ATTR char s_live_json[LIVE_CAP];

/* Append, saturating at cap-1. snprintf returns what it WOULD have written, so
 * a bare `o += snprintf(...)` lets `o` run past `cap` and turns the next
 * `cap - o` into a huge size_t. Same helper as meter_web.c's jcat(). */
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

/* Price of the stored energy (bat_cost.h) as one JSON object:
 * {"on":1,"feedin":11,"grid_ct":28.4,"grid_live":1,"since":…,"deye":{…},"byd":{…}}
 * per battery: ct per kWh delivered, grid share %, content kWh, value EUR,
 * efficiencies and the charged energy by source since `since`. Unknown = null. */
static int jnumf(char *b, size_t cap, int o, const char *k, float v, int dec)
{
    return isfinite(v) ? jcat(b, cap, o, "\"%s\":%.*f", k, dec, v) : jcat(b, cap, o, "\"%s\":null", k);
}

static int bc_bat_json(char *b, size_t cap, int o, const char *key, const bat_cost_bat_t *v)
{
    o = jcat(b, cap, o, "\"%s\":{\"ok\":%d,", key, v->valid ? 1 : 0);
    o = jnumf(b, cap, o, "ct", v->out_ct, 2);          o = jcat(b, cap, o, ",");
    o = jnumf(b, cap, o, "grid", v->grid_pct, 1);      o = jcat(b, cap, o, ",");
    o = jnumf(b, cap, o, "kwh", v->content_kwh, 2);    o = jcat(b, cap, o, ",");
    o = jnumf(b, cap, o, "eur", v->value_eur, 2);
    return jcat(b, cap, o, ",\"eta_c\":%.4f,\"eta_d\":%.4f,\"eta_meas\":%d,"
                "\"pv_kwh\":%.3f,\"grid_kwh\":%.3f,\"other_kwh\":%.3f,\"cost_eur\":%.2f}",
                v->eta_c, v->eta_d, v->eta_measured ? 1 : 0,
                v->st.pv_kwh, v->st.grid_kwh, v->st.other_kwh, v->st.cost_ct / 100.0);
}

static int bc_json(char *b, size_t cap, int o)
{
    bat_cost_status_t bs;
    bat_cost_get(&bs);
    o = jcat(b, cap, o, "{\"on\":%d,\"feedin\":%.2f,\"grid_ct\":%.2f,\"grid_live\":%d,\"since\":%lld,",
             bs.active ? 1 : 0, bs.feedin_ct, bs.grid_ct, bs.grid_live ? 1 : 0, (long long)bs.since);
    o = bc_bat_json(b, cap, o, "deye", &bs.deye);
    o = jcat(b, cap, o, ",");
    o = bc_bat_json(b, cap, o, "byd", &bs.byd);
    return jcat(b, cap, o, "}");
}

/* GET /api/deye/live -> the inverter's own measurements, already scaled.
 *
 * `blocks` is the bitmask of register ranges that answered in the last poll
 * round; the page uses it to mark a group as stale instead of showing the
 * carried-over values as if they were current. */
static esp_err_t live_handler(httpd_req_t *req)
{
    mb_deye_live_t l;
    modbus_rtu_get_deye_live(&l);

    int o = 0;
    o = jcat(s_live_json, LIVE_CAP, o,
             "{\"valid\":%d,\"online\":%d,\"blocks\":%u,\"age\":%u,\"bus\":%d,",
             l.valid ? 1 : 0, l.online ? 1 : 0, l.blocks, (unsigned)l.age_ms,
             modbus_rtu_deye_bus());   /* the control bus these values and every
                                        * Deye write belong to, -1 = none */
    o = jcat(s_live_json, LIVE_CAP, o,
             "\"bat\":{\"soc\":");
    /* No valid SoC (register 588 not a percentage, F04): null, never "nan". */
    o = (l.bat_soc_ok && isfinite(l.bat_soc))
        ? jcat(s_live_json, LIVE_CAP, o, "%.0f", l.bat_soc)
        : jcat(s_live_json, LIVE_CAP, o, "null");
    o = jcat(s_live_json, LIVE_CAP, o,
             ",\"p\":%.0f,\"v\":%.2f,\"i\":%.2f,\"t\":%.1f},",
             l.bat_p, l.bat_v, l.bat_i, l.bat_temp);
    o = jcat(s_live_json, LIVE_CAP, o,
             "\"pv\":{\"total\":%.0f,\"p\":[%.0f,%.0f,%.0f,%.0f],"
             "\"v\":[%.1f,%.1f,%.1f,%.1f],\"i\":[%.1f,%.1f,%.1f,%.1f]},",
             l.pv_total, l.pv_p[0], l.pv_p[1], l.pv_p[2], l.pv_p[3],
             l.pv_v[0], l.pv_v[1], l.pv_v[2], l.pv_v[3],
             l.pv_i[0], l.pv_i[1], l.pv_i[2], l.pv_i[3]);
    o = jcat(s_live_json, LIVE_CAP, o,
             "\"inv\":{\"total\":%.0f,\"freq\":%.2f,\"p\":[%.0f,%.0f,%.0f],"
             "\"v\":[%.1f,%.1f,%.1f],\"i\":[%.2f,%.2f,%.2f]},",
             l.inv_total, l.inv_freq, l.inv_p[0], l.inv_p[1], l.inv_p[2],
             l.inv_v[0], l.inv_v[1], l.inv_v[2],
             l.inv_i[0], l.inv_i[1], l.inv_i[2]);
    o = jcat(s_live_json, LIVE_CAP, o,
             "\"load\":{\"total\":%.0f,\"freq\":%.2f,\"p\":[%.0f,%.0f,%.0f],"
             "\"v\":[%.1f,%.1f,%.1f],\"i\":[%.2f,%.2f,%.2f],"
             "\"ups_total\":%.0f,\"ups\":[%.0f,%.0f,%.0f]},",
             l.load_total, l.load_freq, l.load_p[0], l.load_p[1], l.load_p[2],
             l.load_v[0], l.load_v[1], l.load_v[2],
             l.load_i[0], l.load_i[1], l.load_i[2],
             l.ups_total, l.ups_p[0], l.ups_p[1], l.ups_p[2]);
    o = jcat(s_live_json, LIVE_CAP, o,
             "\"grid\":{\"freq\":%.2f,\"v\":[%.1f,%.1f,%.1f],"
             "\"ct_total\":%.0f,\"ct\":[%.0f,%.0f,%.0f],"
             "\"total\":%.0f,\"p\":[%.0f,%.0f,%.0f],"
             "\"inner_total\":%.0f,\"inner\":[%.0f,%.0f,%.0f]},",
             l.grid_freq, l.grid_v[0], l.grid_v[1], l.grid_v[2],
             l.grid_ct_total, l.grid_ct_p[0], l.grid_ct_p[1], l.grid_ct_p[2],
             l.grid_total, l.grid_p[0], l.grid_p[1], l.grid_p[2],
             l.grid_inner_total, l.grid_inner_p[0], l.grid_inner_p[1], l.grid_inner_p[2]);
    o = jcat(s_live_json, LIVE_CAP, o,
             "\"eff\":{\"ok\":%d,\"since\":%u,\"dis_since\":%u,\"dis_full\":%d,\"full\":%u,"
             "\"dis_dc\":%.1f,\"dis_ac\":%.1f,\"chg_ac\":%.1f,\"chg_dc\":%.1f,"
             "\"lt\":{\"dis_dc\":%.0f,\"dis_ac\":%.0f,\"chg_ac\":%.0f,\"chg_dc\":%.0f,"
             "\"start\":%lld}},",
             l.eff_ok ? 1 : 0, (unsigned)l.eff_s, (unsigned)l.eff_dis_s,
             l.eff_dis_full ? 1 : 0, (unsigned)l.full_s,
             l.e_dis_dc, l.e_dis_ac, l.e_chg_ac, l.e_chg_dc,
             l.lt.dis_dc, l.lt.dis_ac, l.lt.chg_ac, l.lt.chg_dc, (long long)l.lt.start);
    if (l.ectr_ok)
        o = jcat(s_live_json, LIVE_CAP, o,
                 "\"ectr\":{\"chg_kwh\":%.1f,\"dis_kwh\":%.1f,\"age\":%u},",
                 l.bat_chg_kwh, l.bat_dis_kwh, (unsigned)l.ectr_age_ms);
    o = jcat(s_live_json, LIVE_CAP, o, "\"bc\":");
    o = bc_json(s_live_json, LIVE_CAP, o);
    o = jcat(s_live_json, LIVE_CAP, o, ",");
    /* Battery mode: what is in force, how long it still has, and whether its
     * register writes actually verified -- a forced mode whose writes failed
     * used to look exactly like one that worked. */
    deye_ctrl_status_t cs;
    deye_ctrl_get_status(&cs);
    o = jcat(s_live_json, LIVE_CAP, o,
             "\"ctrl\":{\"mode\":%d,\"mode_name\":\"%s\",\"power\":%d,\"user_power\":%d,"
             "\"age\":%u,\"left\":%u,\"checked\":%u,\"failed\":%u,\"writes\":%u,"
             "\"src\":%u,\"src_name\":\"%s\",\"seq\":%u,\"confirmed\":%u,\"pending\":%u,"
             "\"confirmed_w\":%d,\"fail_reg\":%u,\"owed\":%u,\"owed_mode\":%u,\"owed_tries\":%u,"
             "\"owed_s\":%u,\"retry_in\":%u,\"state\":%u,\"rev\":%u,\"confirmed_soc\":%u,"
             "\"target_moved\":%u,\"tgt_bus\":%u,\"tgt_slave\":%u,"
             "\"unchecked\":%u,\"unchecked_txt\":\"%s\",\"writer_ok\":%u}}",
             (int)cs.mode, deye_ctrl_mode_name(cs.mode), cs.power_w, cs.user_power_w,
             (unsigned)cs.age_s, (unsigned)cs.left_s,
             (unsigned)cs.checked, (unsigned)cs.failed, (unsigned)cs.writes,
             (unsigned)cs.src, deye_ctrl_src_name((deye_src_t)cs.src), (unsigned)cs.seq,
             (unsigned)cs.confirmed, (unsigned)cs.pending, cs.confirmed_w, (unsigned)cs.fail_reg,
             (unsigned)cs.owed, (unsigned)cs.owed_mode, (unsigned)cs.owed_tries,
             (unsigned)cs.owed_s, (unsigned)cs.retry_in_s, (unsigned)cs.state, (unsigned)cs.rev,
             (unsigned)cs.confirmed_soc, (unsigned)cs.target_moved, (unsigned)cs.tgt_bus, (unsigned)cs.tgt_slave,
             (unsigned)cs.unchecked, deye_ctrl_unchecked_de(cs.unchecked), (unsigned)cs.writer_ok);
    (void)o;

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, s_live_json);
}

/* POST /api/deye/eff/reset -> start the efficiency statistic from zero. */
static esp_err_t eff_reset_handler(httpd_req_t *req)
{
    if (!web_auth_ok(req)) return ESP_OK;
    modbus_rtu_reset_deye_eff();
    ESP_LOGI(TAG, "efficiency statistic reset");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":1}");
}

/* ---------------- efficiency by power + sweep ----------------
 * GET  /api/deye/eff/curve  -> the curve (mb_eff_curve_t) and the sweep.
 * POST /api/deye/eff/curve?cmd=reset
 *                          ?cmd=stop
 *                          ?cmd=sweep&dirs=1|2|3&p=1000,2000,..&dwell=S&settle=S&smin=%&smax=%
 *
 * Curve bins go out as [in_wh, out_wh, seconds], lower edges once in "lo";
 * sweep steps as means, so the page never divides by a count itself. */
#define CURVE_CAP 10240   /* 29 bins x 2 + up to 40 steps */
static EXT_RAM_BSS_ATTR char s_curve_json[CURVE_CAP];   /* same single-task argument as s_live_json */

static int curve_bins(char *b, int o, const char *key, const mb_eff_bin_t *bin, int n)
{
    o = jcat(b, CURVE_CAP, o, "\"%s\":[", key);
    for (int i = 0; i < n; i++)
        o = jcat(b, CURVE_CAP, o, "%s[%.1f,%.1f,%u]", i ? "," : "",
                 bin[i].in_wh, bin[i].out_wh, (unsigned)bin[i].s);
    return jcat(b, CURVE_CAP, o, "],");
}

static esp_err_t curve_get_handler(httpd_req_t *req)
{
    static EXT_RAM_BSS_ATTR mb_eff_curve_t c;          /* ~0.5 kB, off the server stack */
    static EXT_RAM_BSS_ATTR eff_sweep_status_t sw;     /* ~1.8 kB */
    modbus_rtu_get_eff_curve(&c);
    eff_sweep_get(&sw);
    char *b = s_curve_json;

    int o = jcat(b, CURVE_CAP, 0, "{\"start\":%u,\"idle_w\":%.0f,\"nvs_free\":%u,\"lo\":[",
                 (unsigned)c.start, (double)MB_EFF_IDLE_W, (unsigned)nvs_store_free_entries());
    for (int i = 0; i < MB_EFF_BINS; i++)
        o = jcat(b, CURVE_CAP, o, "%s%u", i ? "," : "", MB_EFF_BIN_LO[i]);
    o = jcat(b, CURVE_CAP, o, "],");
    o = curve_bins(b, o, "dis", c.dis, MB_EFF_BINS);
    o = curve_bins(b, o, "chg", c.chg, MB_EFF_BINS);
    o = jcat(b, CURVE_CAP, o, "\"idle\":[%.1f,%.1f,%u],",
             c.idle.in_wh, c.idle.out_wh, (unsigned)c.idle.s);

    o = jcat(b, CURVE_CAP, o,
             "\"sweep\":{\"state\":%u,\"why\":\"%s\",\"cur\":%u,\"n\":%u,\"paused\":%d,"
             "\"start\":%u,\"elapsed\":%u,\"step_s\":%u,\"left\":%u,\"writes\":%u,"
             "\"dirs\":%u,\"dwell\":%u,\"settle\":%u,\"smin\":%u,\"smax\":%u,\"steps\":[",
             sw.state, sw.why, sw.cur, sw.nsteps, sw.paused ? 1 : 0,
             (unsigned)sw.start_unix, (unsigned)sw.elapsed_s, (unsigned)sw.step_s,
             (unsigned)sw.left_s, (unsigned)sw.writes, sw.req.dirs, sw.req.dwell_s,
             sw.req.settle_s, sw.req.soc_min, sw.req.soc_max);
    for (int i = 0; i < sw.nsteps; i++) {
        const eff_sweep_step_t *p = &sw.step[i];
        float n = p->n ? (float)p->n : 1.0f, ng = p->n_grid ? (float)p->n_grid : 1.0f;
        o = jcat(b, CURVE_CAP, o,
                 "%s{\"m\":%u,\"st\":%u,\"t\":%u,\"n\":%u,\"ng\":%u,\"in\":%.1f,\"out\":%.1f,"
                 "\"ac\":%.1f,\"pv\":%.0f,\"grid\":%.1f,\"acg\":%.1f,\"soc0\":%u,\"soc1\":%u,"
                 "\"thr\":%u,\"late\":%u}",
                 i ? "," : "", p->mode, p->state, p->target_w, p->n, p->n_grid,
                 p->in_sum / n, p->out_sum / n, p->ac_sum / n, p->pv_sum / n,
                 p->grid_sum / ng, p->ac_g_sum / ng, p->soc0, p->soc1,
                 (unsigned)p->throttled, (unsigned)p->late_s);
    }
    o = jcat(b, CURVE_CAP, o, "]}}");
    (void)o;

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, b);
}

/* "1000,2000,5000" -> pow[], at most max entries. Returns the count, or -1
 * on anything that is not a list of plain numbers. httpd_query_key_value()
 * does NOT url-decode, so a browser's "%2C" for the comma is accepted too. */
static int parse_powers(const char *v, uint16_t *pow, int max)
{
    int n = 0;
    while (*v) {
        char *end = NULL;
        long w = strtol(v, &end, 10);
        if (end == v || w < 0 || w > 65535 || n >= max) return -1;
        pow[n++] = (uint16_t)w;
        v = end;
        if (*v == ',') v++;
        else if (v[0] == '%' && v[1] == '2' && (v[2] == 'C' || v[2] == 'c')) v += 3;
        else if (*v) return -1;
    }
    return n;
}

static esp_err_t curve_post_handler(httpd_req_t *req)
{
    if (!web_auth_ok(req)) return ESP_OK;
    httpd_resp_set_type(req, "application/json");
    char q[400], cmd[12] = "", v[16];   /* 20 powers ~ 120 chars, encoded ~ 160 */
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK ||
        httpd_query_key_value(q, "cmd", cmd, sizeof(cmd)) != ESP_OK)
        return httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"cmd fehlt\"}");

    if (!strcmp(cmd, "reset")) {
        if (eff_sweep_running())
            return httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"Durchlauf l\u00e4uft\"}");
        modbus_rtu_reset_eff_curve();
        ESP_LOGI(TAG, "efficiency curve reset");
        return httpd_resp_sendstr(req, "{\"ok\":true}");
    }
    if (!strcmp(cmd, "stop")) {
        eff_sweep_stop();
        ESP_LOGI(TAG, "efficiency sweep stop requested");
        return httpd_resp_sendstr(req, "{\"ok\":true}");
    }
    if (strcmp(cmd, "sweep"))
        return httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"unbekanntes cmd\"}");

    eff_sweep_req_t rq = { 0 };
    char pl[240];
    int np = httpd_query_key_value(q, "p", pl, sizeof(pl)) == ESP_OK
             ? parse_powers(pl, rq.pow, SWEEP_MAX_POWERS) : -1;
#define QI(key, def) (httpd_query_key_value(q, key, v, sizeof(v)) == ESP_OK ? atoi(v) : (def))
    int dirs = QI("dirs", 3), dwell = QI("dwell", 30), settle = QI("settle", 10);
    int smin = QI("smin", 20), smax = QI("smax", 95);
#undef QI
    char err[100] = "";
    if (np < 1) {
        snprintf(err, sizeof(err), "Leistungsliste unlesbar (z. B. 1000,2000,5000)");
    } else if (dirs < 1 || dirs > 3 || dwell < 0 || dwell > 65535 || settle < 0 || settle > 65535 ||
               smin < 0 || smin > 100 || smax < 0 || smax > 100) {
        snprintf(err, sizeof(err), "Angaben au\u00dferhalb des Bereichs");
    } else {
        rq.npow = (uint8_t)np;   rq.dirs = (uint8_t)dirs;
        rq.dwell_s = (uint16_t)dwell; rq.settle_s = (uint16_t)settle;
        rq.soc_min = (uint8_t)smin;   rq.soc_max = (uint8_t)smax;
        eff_sweep_start(&rq, err, sizeof(err));
    }
    if (err[0]) {
        char e[160];
        snprintf(e, sizeof(e), "{\"ok\":false,\"err\":\"%s\"}", err);
        return httpd_resp_sendstr(req, e);
    }
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

/* GET /api/deye/normal -> what a return to "Normal" would change: per
 * register the value in the inverter now and the one the fixed Normal
 * profile writes. Reads the inverter (a few seconds on the bus), writes
 * nothing. {"ok":true,"diff":n,"unknown":m,"rows":[{"reg","name","unit",
 * "have","normal","known","differs"}]}; have is null where the register
 * did not answer. "why"/"why_txt" say which profile "normal" is (the
 * operator's own or the fixed one, and why); "profile" as below.
 * GET /api/deye/normal?status=1 -> {"ok":true,"profile":{...}} without any
 * bus access. */
static const char *normal_reg_name(uint16_t reg, char *buf, size_t cap, const char **unit)
{
    *unit = "";
    switch (reg) {
    case 142: return "Betriebsmodus";
    case 143: *unit = "W"; return "Verkaufsgrenze";
    case 126: *unit = "W"; return "Ladeleistung";
    case 127: return "Ladeparameter (Register 127)";
    case 128: *unit = "A"; return "Ladestrom";
    default: break;
    }
    if (reg >= 166 && reg <= 171) { *unit = "%"; snprintf(buf, cap, "Zeitfenster %u Ziel-SoC", (unsigned)(reg - 165)); return buf; }
    if (reg >= 172 && reg <= 177) { snprintf(buf, cap, "Zeitfenster %u Netzladen", (unsigned)(reg - 171)); return buf; }
    snprintf(buf, cap, "Register %u", (unsigned)reg);
    return buf;
}

/* The operator's own Normal profile, as every answer of /api/deye/normal
 * carries it: "profile":{"stored","why","why_txt","bus","slave","sn",
 * "cur_bus","cur_slave","last","last_txt","vals":[{"reg","name","unit",
 * "own","fixed"}]}. why = which profile the next Normal takes
 * (deye_nprof_why_t, 1 = the own one); last = what the last Normal round
 * since boot wrote (null = none yet). No bus access. */
#define NORMAL_JSON_CAP (DEYE_NORMAL_ROWS * 330 + 900)
static EXT_RAM_BSS_ATTR char s_normal_json[NORMAL_JSON_CAP];          /* single httpd task */
static EXT_RAM_BSS_ATTR deye_nprof_status_t s_np_st;
static EXT_RAM_BSS_ATTR deye_nprof_read_t   s_np_rd;

static int normal_profile_json(char *out, size_t cap, int o)
{
    deye_nprof_status_t *st = &s_np_st;
    deye_ctrl_nprof_status(st);
    o = jcat(out, cap, o, "\"profile\":{\"stored\":%d,\"why\":%u,\"why_txt\":\"%s\",\"cur_bus\":%d,\"cur_slave\":%u,",
             st->stored ? 1 : 0, (unsigned)st->why, deye_ctrl_nprof_why_de(st->why), st->cur_bus,
             (unsigned)st->cur_slave);
    if (st->last_valid) o = jcat(out, cap, o, "\"last\":%u,\"last_txt\":\"%s\",", (unsigned)st->last_why,
                                 deye_ctrl_nprof_why_de(st->last_why));
    else                o = jcat(out, cap, o, "\"last\":null,\"last_txt\":\"\",");
    if (st->stored)     /* the serial is ten characters 0-9A-Za-z or empty (deye_ctrl) */
        o = jcat(out, cap, o, "\"bus\":%u,\"slave\":%u,\"sn\":\"%s\",", (unsigned)st->prof.bus,
                 (unsigned)st->prof.slave, st->prof.sn);
    o = jcat(out, cap, o, "\"vals\":[");
    for (int i = 0; i < DEYE_NORMAL_ROWS; i++) {
        char nb[40];
        const char *unit, *name = normal_reg_name(st->reg[i], nb, sizeof(nb), &unit);
        o = jcat(out, cap, o, "%s{\"reg\":%u,\"name\":\"%s\",\"unit\":\"%s\",\"fixed\":%u,", i ? "," : "",
                 (unsigned)st->reg[i], name, unit, (unsigned)st->fixed[i]);
        if (st->stored) o = jcat(out, cap, o, "\"own\":%u}", (unsigned)st->prof.val[i]);
        else            o = jcat(out, cap, o, "\"own\":null}");
    }
    return jcat(out, cap, o, "]}");
}

/* POST /api/deye/normal?do=read|save|delete -- the operator's own profile.
 *   do=read    reads the 17 registers from the Deye and judges each one;
 *              stores NOTHING. {"ok","err","code","token","bus","slave","sn",
 *              "rows":[{"reg","name","unit","have","store","fixed","lo","hi",
 *              "known","verdict"}],"profile":{...}}; verdict 0 ok, 1 not
 *              read, 2 outside lo..hi, 3 grid charge on -> stored as off.
 *              token != 0 only when the read may be saved.
 *   do=save&token=N  stores exactly the read that returned this token.
 *   do=delete  back to the fixed profile (always allowed).
 * Nothing is ever written to the inverter from here. */
static esp_err_t normal_post_handler(httpd_req_t *req)
{
    if (!web_auth_ok(req)) return ESP_OK;
    char *out = s_normal_json;
    const size_t cap = NORMAL_JSON_CAP;
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    char q[64] = "", cmd[12] = "", tok[16] = "";
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        httpd_query_key_value(q, "do", cmd, sizeof(cmd));
        httpd_query_key_value(q, "token", tok, sizeof(tok));
    }
    int o, e;
    if (!strcmp(cmd, "read")) {
        deye_nprof_read_t *rd = &s_np_rd;
        e = deye_ctrl_nprof_read(rd);
        o = jcat(out, cap, 0, "{\"ok\":%s,\"code\":%d,\"err\":\"%s\",\"token\":%lu,\"bus\":%u,\"slave\":%u,"
                 "\"sn\":\"%s\",\"rows\":[", e ? "false" : "true", e, deye_ctrl_nprof_err_de(e),
                 (unsigned long)rd->token, (unsigned)rd->bus, (unsigned)rd->slave, rd->sn);
        for (int i = 0; i < rd->n; i++) {
            const deye_nprof_row_t *r = &rd->row[i];
            char nb[40];
            const char *unit, *name = normal_reg_name(r->reg, nb, sizeof(nb), &unit);
            o = jcat(out, cap, o, "%s{\"reg\":%u,\"name\":\"%s\",\"unit\":\"%s\",", i ? "," : "",
                     (unsigned)r->reg, name, unit);
            if (r->known) o = jcat(out, cap, o, "\"have\":%u,\"store\":%u,", (unsigned)r->have, (unsigned)r->store);
            else          o = jcat(out, cap, o, "\"have\":null,\"store\":null,");
            o = jcat(out, cap, o, "\"fixed\":%u,\"lo\":%u,\"hi\":%u,\"known\":%d,\"verdict\":%u}",
                     (unsigned)r->fixed, (unsigned)r->lo, (unsigned)r->hi, r->known ? 1 : 0, (unsigned)r->verdict);
        }
        o = jcat(out, cap, o, "],");
    } else if (!strcmp(cmd, "save") || !strcmp(cmd, "delete")) {
        e = cmd[0] == 's' ? deye_ctrl_nprof_save((uint32_t)strtoul(tok, NULL, 10)) : deye_ctrl_nprof_delete();
        o = jcat(out, cap, 0, "{\"ok\":%s,\"code\":%d,\"err\":\"%s\",", e ? "false" : "true", e,
                 deye_ctrl_nprof_err_de(e));
    } else {
        return httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"do=read, do=save&token=N oder do=delete\"}");
    }
    o = normal_profile_json(out, cap, o);
    o = jcat(out, cap, o, "}");
    return httpd_resp_send(req, out, o);
}

static esp_err_t normal_handler(httpd_req_t *req)
{
    static EXT_RAM_BSS_ATTR deye_normal_row_t rows[DEYE_NORMAL_ROWS];
    char *out = s_normal_json;                    /* shared with the POST: single httpd task */
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    /* ?status=1: the stored profile alone, without touching the bus. */
    char q[32] = "", sv[4] = "";
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
        httpd_query_key_value(q, "status", sv, sizeof(sv)) == ESP_OK && sv[0] == '1') {
        int so = jcat(out, NORMAL_JSON_CAP, 0, "{\"ok\":true,");
        so = normal_profile_json(out, NORMAL_JSON_CAP, so);
        so = jcat(out, NORMAL_JSON_CAP, so, "}");
        return httpd_resp_send(req, out, so);
    }
    uint8_t why = DEYE_NP_NONE;
    int n = deye_ctrl_normal_preview_why(rows, DEYE_NORMAL_ROWS, &why);
    if (n < 0)
        return httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"Der Deye antwortet nicht – die Register konnten "
                                       "nicht gelesen werden. Es wurde nichts geschrieben.\"}");
    if (n > DEYE_NORMAL_ROWS) n = DEYE_NORMAL_ROWS;
    int diff = 0, unknown = 0;
    for (int i = 0; i < n; i++) {
        if (!rows[i].known) unknown++;
        else if (rows[i].have != rows[i].normal) diff++;
    }
    int o = jcat(out, NORMAL_JSON_CAP, 0, "{\"ok\":true,\"diff\":%d,\"unknown\":%d,\"why\":%u,\"why_txt\":\"%s\",\"rows\":[",
                 diff, unknown, (unsigned)why, deye_ctrl_nprof_why_de(why));
    for (int i = 0; i < n; i++) {
        char nb[40];
        const char *unit, *name = normal_reg_name(rows[i].reg, nb, sizeof(nb), &unit);
        o = jcat(out, NORMAL_JSON_CAP, o, "%s{\"reg\":%u,\"name\":\"%s\",\"unit\":\"%s\",", i ? "," : "",
                 (unsigned)rows[i].reg, name, unit);
        if (rows[i].known) o = jcat(out, NORMAL_JSON_CAP, o, "\"have\":%u,", (unsigned)rows[i].have);
        else               o = jcat(out, NORMAL_JSON_CAP, o, "\"have\":null,");
        o = jcat(out, NORMAL_JSON_CAP, o, "\"normal\":%u,\"known\":%d,\"differs\":%d}", (unsigned)rows[i].normal,
                 rows[i].known ? 1 : 0, (rows[i].known && rows[i].have != rows[i].normal) ? 1 : 0);
    }
    o = jcat(out, NORMAL_JSON_CAP, o, "],");
    o = normal_profile_json(out, NORMAL_JSON_CAP, o);
    o = jcat(out, NORMAL_JSON_CAP, o, "}");
    return httpd_resp_send(req, out, o);
}

/* ---------------- standard section order of this page ----------------
 * GET  /api/ui/order[?tab=em] -> {"order":"live,curve,..."}  ("" = built-in)
 * POST /api/ui/order?o=...[&tab=em] -> save it for every browser that has not
 *                              sorted on its own; o= empty erases it.
 * The commas may arrive as %2C: httpd_query_key_value() does not decode. */
static esp_err_t order_get_handler(httpd_req_t *req)
{
    char o[NVS_SEC_ORDER_MAX], buf[NVS_SEC_ORDER_MAX + 16], q[64] = "", tab[12] = "";
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) httpd_query_key_value(q, "tab", tab, sizeof(tab));
    nvs_store_get_sec_order_tab(tab, o, sizeof(o));
    snprintf(buf, sizeof(buf), "{\"order\":\"%s\"}", o);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, buf);
}

static esp_err_t order_post_handler(httpd_req_t *req)
{
    if (!web_auth_ok(req)) return ESP_OK;
    httpd_resp_set_type(req, "application/json");
    char q[400] = "", raw[3 * NVS_SEC_ORDER_MAX], o[NVS_SEC_ORDER_MAX];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK ||
        httpd_query_key_value(q, "o", raw, sizeof(raw)) != ESP_OK)
        raw[0] = '\0';
    size_t n = 0;
    for (const char *p = raw; *p && n + 1 < sizeof(o); p++) {
        if (p[0] == '%' && p[1] == '2' && (p[2] == 'C' || p[2] == 'c')) { o[n++] = ','; p += 2; }
        else if (p[0] == '%' && p[1] == '2' && (p[2] == 'B' || p[2] == 'b')) { o[n++] = '+'; p += 2; }
        else o[n++] = *p;
    }
    o[n] = '\0';
    char tab[12] = "";
    httpd_query_key_value(q, "tab", tab, sizeof(tab));
    if (nvs_store_set_sec_order_tab(tab, o) != ESP_OK)
        return httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"Reihenfolge ung\u00fcltig oder nicht gespeichert\"}");
    ESP_LOGI(TAG, "standard section order (%s): %s", tab[0] ? tab : "meter", o[0] ? o : "(built-in)");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

/* The longest time (ms) core 0's idle task did not run, since a minute after
 * boot: the task watchdog restarts the device at 5000 (energy_mgr.c). */
static volatile uint32_t s_idle_gap_ms;
static bool idle0_hook(void)
{
    static uint32_t last;
    uint32_t t = (uint32_t)(esp_timer_get_time() / 1000);
    if (last && t > 60000 && t - last > s_idle_gap_ms) s_idle_gap_ms = t - last;
    last = t;
    return true;
}

/* Off the httpd stack (single task, see s_live_json): on the 6 kB stack the
 * 1.8 kB JSON plus a float snprintf below it left almost no margin. Same for
 * the em_cfg_t the POST /api/em/... routes edit -- three branch-local copies of
 * it pushed em_post_handler to 2.4 kB, and with em_mgr_set_mode -> em_cfg_set
 * -> ESP_LOGI(%f) below that the server task overflowed (panics 2026-12-02/03). */
#define EM_CFG_JSON_CAP 2048
static EXT_RAM_BSS_ATTR char s_em_cfg_json[EM_CFG_JSON_CAP];
static EXT_RAM_BSS_ATTR em_cfg_t s_em_post_cfg;

/* ---------------- energy manager settings (Energie tab) ----------------
 * GET  /api/em/cfg -> everything but the Tibber token and the ENTSO-E key,
 *                     which only report whether they are set ("tok":1,
 *                     "en":1).
 * POST /api/em/cfg    JSON body, same field names; "token" and "entsoe" are
 *                     optional: absent = keep, "" = delete, else store. */
static esp_err_t em_cfg_route_get(httpd_req_t *req)
{
    em_cfg_t c;
    em_cfg_get(&c);
    char wd[16] = "null", wb[16] = "null";       /* wear per kWh, null = not computable */
    float w0 = em_cfg_wear_ct(&c, EM_THR_DEYE), w1 = em_cfg_wear_ct(&c, EM_THR_BYD);
    if (isfinite(w0)) snprintf(wd, sizeof(wd), "%.2f", w0);
    if (isfinite(w1)) snprintf(wb, sizeof(wb), "%.2f", w1);
    char *buf = s_em_cfg_json;                    /* static, see s_em_cfg_json */
    int o = snprintf(buf, EM_CFG_JSON_CAP,
        "{\"lat\":%.5f,\"lon\":%.5f,\"deye_kwh\":%.2f,\"byd_kwh\":%.2f,\"byd_res\":%u,\"byd_max\":%u,"
        "\"charge_kw\":%.2f,\"spread\":%.2f,\"cycle\":%.2f,\"soc_min\":%u,\"soc_max\":%u,"
        "\"mode\":%u,\"byd_ctrl\":%u,\"feedin\":%.2f,\"byd_eff\":%u,\"neg0\":%u,\"win_h\":%u,\"byd_plan\":%u,"
        "\"epex\":%u,\"fc_margin\":%u,\"max_chg\":%.2f,\"byd_grid\":%u,\"byd_grid_w\":%u,"
        "\"rsv_on\":%u,\"rsv_soc\":%u,\"rsv_until\":%lu,"
        "\"thr\":{\"deye\":{\"on\":%u,\"ct\":%.2f,\"w\":%u,\"soc\":%u},\"byd\":{\"on\":%u,\"ct\":%.2f,\"w\":%u,\"soc\":%u}},"
        "\"inv_deye\":%.0f,\"cyc_deye\":%u,\"inv_byd\":%.0f,\"cyc_byd\":%u,\"wear_deye\":%s,\"wear_byd\":%s,"
        "\"tok\":%d,\"en\":%d,\"max\":%d,\"planes\":[",
        c.lat, c.lon, c.deye_kwh, c.byd_kwh, c.byd_reserve_pct, c.byd_max_soc ? c.byd_max_soc : 100,
        c.charge_kw, c.min_spread_ct, c.cycle_cost_ct, c.soc_min_pct, c.soc_max_pct,
        c.mode, c.byd_ctrl, c.feedin_ct, c.byd_eff_pct, c.feedin_neg0, c.win_hours, c.byd_plan,
        c.epex_off ? 0 : 1, c.fc_margin_ct, c.max_chg_ct, c.byd_grid, c.byd_grid_w,
        c.rsv_on, c.rsv_soc, (unsigned long)c.rsv_until,
        c.thr_on[0], c.thr_ct[0], c.thr_w[0], c.thr_soc[0], c.thr_on[1], c.thr_ct[1], c.thr_w[1], c.thr_soc[1],
        c.inv_eur[0], c.cycles[0], c.inv_eur[1], c.cycles[1], wd, wb,
        c.tibber_token[0] ? 1 : 0, c.entsoe_token[0] ? 1 : 0, EM_MAX_PLANES);
    for (int i = 0; i < c.nplanes && o < (int)EM_CFG_JSON_CAP - 160; i++) {
        const em_plane_t *p = &c.plane[i];
        o += snprintf(buf + o, EM_CFG_JSON_CAP - o,
                      "%s{\"name\":\"%s\",\"kwp\":%.2f,\"tilt\":%d,\"az\":%d,\"meter\":%d,\"ac\":%.2f",
                      i ? "," : "", p->name, p->kwp, p->tilt, p->azimuth, p->meter, p->ac_w / 1000.0);
        /* mid = the measuring device itself ("id" of /api/meter); with
         * meter -1: remembered, but missing from the device list. */
        if (c.mkey[i]) o += snprintf(buf + o, EM_CFG_JSON_CAP - o, ",\"mid\":\"%08lx\"", (unsigned long)c.mkey[i]);
        o += snprintf(buf + o, EM_CFG_JSON_CAP - o, "}");
    }
    snprintf(buf + o, EM_CFG_JSON_CAP - o, "]}");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, buf);
}

static void em_local_txt(int64_t t, char *out, size_t cap);

/* The reserve's charge windows, each on its own: "nwin":2,"win":[{"from":..,
 * "to":..,"from_txt":"..","to_txt":".."},..] (no trailing comma). nwin counts
 * all windows, the list holds the first EM_RSV_WIN_MAX. */
static int em_rsv_win_json(char *b, size_t cap, int o, const em_rsv_win_t *w)
{
    o = jcat(b, cap, o, "\"nwin\":%u,\"win\":[", (unsigned)w->n);
    for (int i = 0; i < w->n && i < EM_RSV_WIN_MAX; i++) {
        char ft[24], tt[24];
        em_local_txt(w->from[i], ft, sizeof(ft));
        em_local_txt(w->to[i], tt, sizeof(tt));
        o = jcat(b, cap, o, "%s{\"from\":%lld,\"to\":%lld,\"from_txt\":\"%s\",\"to_txt\":\"%s\"}", i ? "," : "",
                 (long long)w->from[i], (long long)w->to[i], ft, tt);
    }
    return jcat(b, cap, o, "]");
}

static float jnum(const cJSON *o, const char *k, float def)
{
    const cJSON *v = cJSON_GetObjectItem(o, k);
    return cJSON_IsNumber(v) ? (float)v->valuedouble : def;
}

/* noinline: inlined, its frame (body + em_cfg_t + cJSON) sat on the stack of
 * every POST /api/em/... route, including mode -> em_cfg_set -> NVS. */
static EXT_RAM_BSS_ATTR char s_em_cfg_body[1536];

static __attribute__((noinline)) esp_err_t em_cfg_route_post(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    char *const body = s_em_cfg_body;
    if (req->content_len <= 0 || req->content_len >= sizeof(s_em_cfg_body))
        return httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"Anfrage leer oder zu groß\"}");
    int got = 0;
    while (got < (int)req->content_len) {
        int r = httpd_req_recv(req, body + got, req->content_len - got);
        if (r <= 0) return httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"Empfang abgebrochen\"}");
        got += r;
    }
    body[got] = '\0';

    cJSON *root = cJSON_Parse(body);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"kein gültiges JSON\"}");
    }
    em_cfg_t c;
    em_cfg_get(&c);
    c.lat             = jnum(root, "lat", c.lat);
    c.lon             = jnum(root, "lon", c.lon);
    c.deye_kwh        = jnum(root, "deye_kwh", c.deye_kwh);
    c.byd_kwh         = jnum(root, "byd_kwh", c.byd_kwh);
    float res         = jnum(root, "byd_res", c.byd_reserve_pct);
    c.byd_reserve_pct = (res >= 0 && res <= 100) ? (uint8_t)(res + 0.5f) : 255;
    float bmax        = jnum(root, "byd_max", c.byd_max_soc ? c.byd_max_soc : 100);
    c.byd_max_soc     = (bmax >= 0 && bmax <= 100) ? (uint8_t)(bmax + 0.5f) : 1;   /* 1: refused by em_cfg */
    c.charge_kw       = jnum(root, "charge_kw", c.charge_kw);
    c.min_spread_ct   = jnum(root, "spread", c.min_spread_ct);
    c.cycle_cost_ct   = jnum(root, "cycle", c.cycle_cost_ct);
    float smin = jnum(root, "soc_min", c.soc_min_pct), smax = jnum(root, "soc_max", c.soc_max_pct);
    float md   = jnum(root, "mode", c.mode), bc = jnum(root, "byd_ctrl", c.byd_ctrl);
    c.soc_min_pct = (smin >= 0 && smin <= 100) ? (uint8_t)(smin + 0.5f) : 255;
    c.soc_max_pct = (smax >= 0 && smax <= 100) ? (uint8_t)(smax + 0.5f) : 255;
    c.mode        = (md >= 0 && md <= 9) ? (uint8_t)md : 255;
    c.byd_ctrl    = bc ? 1 : 0;
    c.feedin_ct   = jnum(root, "feedin", c.feedin_ct);
    float be      = jnum(root, "byd_eff", c.byd_eff_pct);
    c.byd_eff_pct = (be >= 0 && be <= 100) ? (uint8_t)(be + 0.5f) : 1;     /* 1: refused by em_cfg */
    c.feedin_neg0 = jnum(root, "neg0", c.feedin_neg0) ? 1 : 0;
    c.byd_plan    = jnum(root, "byd_plan", c.byd_plan) ? 1 : 0;
    float wh      = jnum(root, "win_h", c.win_hours);
    c.win_hours   = (wh >= 0 && wh <= 99) ? (uint8_t)(wh + 0.5f) : 99;          /* 99: refused by em_cfg */
    c.epex_off    = jnum(root, "epex", !c.epex_off) ? 0 : 1;
    float fm      = jnum(root, "fc_margin", c.fc_margin_ct);
    c.fc_margin_ct = (fm >= 0 && fm <= 200) ? (uint8_t)(fm + 0.5f) : 200;       /* 200: refused by em_cfg */
    c.max_chg_ct  = jnum(root, "max_chg", c.max_chg_ct);
    c.byd_grid    = jnum(root, "byd_grid", c.byd_grid) ? 1 : 0;
    c.inv_eur[EM_THR_DEYE] = jnum(root, "inv_deye", c.inv_eur[EM_THR_DEYE]);
    c.inv_eur[EM_THR_BYD]  = jnum(root, "inv_byd", c.inv_eur[EM_THR_BYD]);
    float cy0 = jnum(root, "cyc_deye", c.cycles[EM_THR_DEYE]), cy1 = jnum(root, "cyc_byd", c.cycles[EM_THR_BYD]);
    c.cycles[EM_THR_DEYE] = (cy0 >= 0 && cy0 <= 60000) ? (uint16_t)(cy0 + 0.5f) : 60000;   /* 60000: refused */
    c.cycles[EM_THR_BYD]  = (cy1 >= 0 && cy1 <= 60000) ? (uint16_t)(cy1 + 0.5f) : 60000;
    float gw      = jnum(root, "byd_grid_w", c.byd_grid_w);
    c.byd_grid_w  = (gw >= 100 && gw <= 10000) ? (uint16_t)(gw + 0.5f) : 1;     /* 1: refused by em_cfg */

    char err[120] = "";
    /* 4.4 the one-off reserve. The deadline is unix seconds: NOT through
     * jnum(), whose float would round it by up to two minutes. */
    bool rsv_touched = false;
    {
        const cJSON *ro = cJSON_GetObjectItem(root, "rsv_on");
        const cJSON *rs = cJSON_GetObjectItem(root, "rsv_soc");
        const cJSON *ru = cJSON_GetObjectItem(root, "rsv_until");
        if (cJSON_IsNumber(ro) || cJSON_IsBool(ro)) { c.rsv_on = (cJSON_IsTrue(ro) || ro->valuedouble != 0) ? 1 : 0; rsv_touched = true; }
        if (cJSON_IsNumber(rs)) { c.rsv_soc = (rs->valuedouble >= 0 && rs->valuedouble <= 100) ? (uint8_t)(rs->valuedouble + 0.5) : 255; rsv_touched = true; }
        if (cJSON_IsNumber(ru)) {
            if (ru->valuedouble >= 0 && ru->valuedouble <= 4294967295.0) c.rsv_until = (uint32_t)ru->valuedouble;
            else snprintf(err, sizeof(err), "Termin ungültig");
            rsv_touched = true;
        }
        if (!err[0] && rsv_touched && c.rsv_on) em_cfg_rsv_check(&c, (int64_t)time(NULL), err, sizeof(err));
    }
    const cJSON *pl = cJSON_GetObjectItem(root, "planes");
    if (cJSON_IsArray(pl)) {
        int n = cJSON_GetArraySize(pl);
        if (n > EM_MAX_PLANES) snprintf(err, sizeof(err), "höchstens %d PV-Felder", EM_MAX_PLANES);
        else {
            uint32_t known[EM_MAX_PLANES];
            memcpy(known, c.mkey, sizeof(known));
            c.nplanes = (uint8_t)n;
            for (int i = 0; i < n; i++) {
                const cJSON *p = cJSON_GetArrayItem(pl, i);
                em_plane_t *d = &c.plane[i];
                memset(d, 0, sizeof(*d));
                const cJSON *nm = cJSON_GetObjectItem(p, "name");
                if (cJSON_IsString(nm)) snprintf(d->name, sizeof(d->name), "%s", nm->valuestring);
                d->kwp     = jnum(p, "kwp", 0.0f);
                float t    = jnum(p, "tilt", -1.0f), a = jnum(p, "az", -1.0f), m = jnum(p, "meter", -1.0f);
                d->tilt    = (t >= -1 && t <= 1000) ? (int16_t)lroundf(t) : -1;
                d->azimuth = (a >= -1 && a <= 1000) ? (int16_t)lroundf(a) : -1;
                d->meter   = (m >= -1 && m <= 127) ? (int8_t)lroundf(m) : -2;
                /* mid names the device itself and wins over its place, which
                 * may have changed since the page was loaded. */
                const cJSON *jm = cJSON_GetObjectItem(p, "mid");
                c.mkey[i] = cJSON_IsString(jm) ? (uint32_t)strtoul(jm->valuestring, NULL, 16) : 0;
                if (c.mkey[i]) {
                    d->meter = (int8_t)em_cfg_dev_find(c.mkey[i]);
                    bool mine = false;
                    for (int k = 0; k < EM_MAX_PLANES; k++) mine |= known[k] == c.mkey[i];
                    if (d->meter < 0 && !mine)
                        snprintf(err, sizeof(err), "Messgerät nicht mehr in der Geräteliste – Seite neu laden");
                }
                float ac   = jnum(p, "ac", 0.0f);          /* kW, missing = no limit */
                d->ac_w    = (ac >= 0.0f && ac <= 65.0f) ? (uint16_t)lroundf(ac * 1000.0f) : 65535;
            }
        }
    }
    /* C4: ONE save. Settings and token are validated together and only then
     * stored and taken over together -- the settings used to be in force
     * already when the token check refused the request afterwards. */
    const cJSON *tok = cJSON_GetObjectItem(root, "token");
    const cJSON *ent = cJSON_GetObjectItem(root, "entsoe");     /* the ENTSO-E key, same rules */
    if (!err[0]) em_cfg_set_all2(&c, cJSON_IsString(tok) ? tok->valuestring : NULL,
                                 cJSON_IsString(ent) ? ent->valuestring : NULL, err, sizeof(err));
    cJSON_Delete(root);

    if (err[0]) {
        char e[200];
        snprintf(e, sizeof(e), "{\"ok\":false,\"err\":\"%s\"}", err);
        return httpd_resp_sendstr(req, e);
    }
    pv_forecast_request();            /* planes or location may have changed */
    em_mgr_request("plan");
    if (rsv_touched && c.rsv_on) {
        /* What the reserve will do, at once: reachable or not, the grid
         * energy and the charge window -- before the next plan has run. */
        em_rsv_out_t r;
        int64_t t0 = 0;
        static EXT_RAM_BSS_ATTR em_rsv_win_t win;    /* single httpd task */
        static EXT_RAM_BSS_ATTR char e[640];
        if (em_mgr_rsv_preview(c.rsv_soc, c.rsv_until, &r, &t0, &win)) {
            int o = snprintf(e, sizeof(e), "{\"ok\":true,\"rsv\":{\"state\":%u,\"short\":%d,\"soc_at\":%.1f,\"grid_kwh\":%.2f,"
                     "\"cost_ct\":%.1f,\"slots\":%u,\"from\":%lld,\"to\":%lld,\"mode\":%u,",
                     r.state, r.unreachable ? 1 : 0, isfinite(r.soc_at_pct) ? (double)r.soc_at_pct : -1.0,
                     isfinite(r.grid_kwh) ? (double)r.grid_kwh : 0.0, isfinite(r.cost_ct) ? (double)r.cost_ct : 0.0,
                     r.slots, r.first >= 0 ? (long long)(t0 + (int64_t)r.first * EM_SLOT_S) : 0LL,
                     r.last >= 0 ? (long long)(t0 + (int64_t)(r.last + 1) * EM_SLOT_S) : 0LL, (unsigned)c.mode);
            o = em_rsv_win_json(e, sizeof(e), o, &win);
            snprintf(e + o, sizeof(e) - (size_t)o, "}}");
            return httpd_resp_sendstr(req, e);
        }
        /* B1/B2: stored, but there is nothing to compute it on right now (no
         * prices, or the manager is off) -- its own state, not silence. */
        snprintf(e, sizeof(e), "{\"ok\":true,\"rsv\":{\"state\":%u,\"short\":0,\"soc_at\":-1.0,\"grid_kwh\":0.00,"
                 "\"cost_ct\":0.0,\"slots\":0,\"from\":0,\"to\":0,\"mode\":%u,\"nwin\":0,\"win\":[]}}",
                 (unsigned)EM_RSV_NOCALC, (unsigned)c.mode);
        return httpd_resp_sendstr(req, e);
    }
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

/* ---------- the energy manager's data: /api/em/<what> ----------
 * One GET and one POST handler dispatch on the path (wildcard match), so the
 * whole family costs two of the server's handler slots. The documents are
 * large (576 slots per series), so they are built in one PSRAM buffer; the
 * server runs one handler at a time, so one buffer is enough. */
#define EM_JSON_CAP (80 * 1024)
static char *s_emj;

/* Series as a JSON array, null for unknown, from slot offset `from`. */
static int em_arr(char *b, int o, const char *key, const em_series_t *s, int dec)
{
    o = jcat(b, EM_JSON_CAP, o, "\"%s\":[", key);
    for (int i = 0; i < s->n; i++) {
        float v = s->v[i];
        o = isnan(v) ? jcat(b, EM_JSON_CAP, o, "%snull", i ? "," : "")
                     : jcat(b, EM_JSON_CAP, o, "%s%.*f", i ? "," : "", dec, v);
    }
    return jcat(b, EM_JSON_CAP, o, "]");
}

static int em_num(char *b, int o, const char *key, float v, int dec)
{
    return isnan(v) ? jcat(b, EM_JSON_CAP, o, "\"%s\":null", key)
                    : jcat(b, EM_JSON_CAP, o, "\"%s\":%.*f", key, dec, v);
}

/* Strings that come from feeds (error texts) may hold quotes. */
static int em_str(char *b, int o, const char *key, const char *s)
{
    o = jcat(b, EM_JSON_CAP, o, "\"%s\":\"", key);
    for (; s && *s; s++) {
        if (*s == '"' || *s == '\\') o = jcat(b, EM_JSON_CAP, o, "\\%c", *s);
        else if ((unsigned char)*s >= 0x20) o = jcat(b, EM_JSON_CAP, o, "%c", *s);
    }
    return jcat(b, EM_JSON_CAP, o, "\"");
}

static int em_prices(char *b)
{
    static EXT_RAM_BSS_ATTR price_set_t ps;
    static EXT_RAM_BSS_ATTR grid_mix_t mx;
    price_feed_get(&ps);
    price_feed_get_mix(&mx);
    int o = jcat(b, EM_JSON_CAP, 0, "{");
    o = em_str(b, o, "src", ps.src);
    o = jcat(b, EM_JSON_CAP, o, ",\"fetched\":%lld,", (long long)ps.fetched);
    o = em_str(b, o, "err", ps.err);
    o = jcat(b, EM_JSON_CAP, o, ",\"tomorrow\":%d,\"t0\":%lld,\"step\":%d,\"known\":%u,\"fc_fetched\":%lld,",
             ps.tomorrow ? 1 : 0, (long long)ps.total.t0, EM_SLOT_S, ps.known, (long long)ps.fc_fetched);
    o = em_arr(b, o, "total", &ps.total, 2);
    o = jcat(b, EM_JSON_CAP, o, ",");
    o = em_arr(b, o, "energy", &ps.energy, 2);
    o = jcat(b, EM_JSON_CAP, o, ",\"mix\":{\"t0\":%lld,\"step\":%d,\"fetched\":%lld,", (long long)mx.ren.t0, EM_SLOT_S, (long long)mx.fetched);
    o = em_str(b, o, "err", mx.err);
    o = jcat(b, EM_JSON_CAP, o, ",");
    o = em_str(b, o, "src", mx.src);
    o = jcat(b, EM_JSON_CAP, o, ",");
    o = em_arr(b, o, "ren", &mx.ren, 1);      o = jcat(b, EM_JSON_CAP, o, ",");
    o = em_arr(b, o, "solar", &mx.solar, 1);  o = jcat(b, EM_JSON_CAP, o, ",");
    o = em_arr(b, o, "wind_on", &mx.wind_on, 1); o = jcat(b, EM_JSON_CAP, o, ",");
    o = em_arr(b, o, "wind_off", &mx.wind_off, 1);
    /* Generation in GW on the same grid as the shares (both start at local
     * midnight). Wind = onshore + offshore; a missing offshore value counts
     * as 0 (it is the small part), a missing onshore one as unknown. */
    static EXT_RAM_BSS_ATTR em_series_t wind;
    wind = mx.wind_on_gw;
    for (int i = 0; i < wind.n; i++) {
        float off = em_series_at(&mx.wind_off_gw, wind.t0 + (int64_t)i * EM_SLOT_S);
        if (!isnan(wind.v[i]) && !isnan(off)) wind.v[i] += off;
    }
    o = jcat(b, EM_JSON_CAP, o, ",\"gen_t0\":%lld,\"gen_fetched\":%lld,", (long long)wind.t0, (long long)mx.gen_fetched);
    o = em_arr(b, o, "wind_gw", &wind, 2);    o = jcat(b, EM_JSON_CAP, o, ",");
    o = em_arr(b, o, "solar_gw", &mx.solar_gw, 2);
    o = jcat(b, EM_JSON_CAP, o, "}");

    /* Is each source reachable: last attempt, last success, next attempt. */
    static const char *const SRC_NAME[PF_SRC_N] = { "Tibber", "Energy-Charts Preise", "Energy-Charts Strommix",
                                                     "Energy-Charts Erzeugung", "EPEX Predictor (Prognose)",
                                                     "SMARD Strommix (Ersatz)", "ENTSO-E Preise",
                                                     "ENTSO-E Wind, Sonne, Last" };
    static const char *const SRC_HOST[PF_SRC_N] = { "api.tibber.com", "api.energy-charts.info",
                                                     "api.energy-charts.info", "api.energy-charts.info",
                                                     "epexpredictor.batzill.com", "www.smard.de",
                                                     "web-api.tp.entsoe.eu", "web-api.tp.entsoe.eu" };
    _Static_assert(PF_SRC_N == 8, "a name and a host for every price source");
    static EXT_RAM_BSS_ATTR pf_src_t src[PF_SRC_N];
    static EXT_RAM_BSS_ATTR pv_fc_t pv;
    int64_t now = time(NULL);
    price_feed_sources(now, src);
    pv_forecast_get(&pv);
    o = jcat(b, EM_JSON_CAP, o, ",\"now\":%lld,\"sources\":[", (long long)now);
    for (int i = 0; i < PF_SRC_N; i++) {
        const pf_src_t *q = &src[i];
        o = jcat(b, EM_JSON_CAP, o, "%s{\"name\":\"%s\",\"host\":\"%s\",\"used\":%d,\"last_try\":%lld,"
                 "\"last_ok\":%lld,\"next\":%lld,\"fails\":%u,\"r429\":%d,\"tomorrow\":%d,\"stage\":%u,",
                 i ? "," : "", SRC_NAME[i], SRC_HOST[i], q->used ? 1 : 0, (long long)q->last_try,
                 (long long)q->last_ok, (long long)q->next, q->fails, q->r429 ? 1 : 0, q->tomorrow ? 1 : 0, q->stage);
        o = em_str(b, o, "err", q->err);
        o = jcat(b, EM_JSON_CAP, o, "}");
    }
    /* Open-Meteo (weather for the PV forecast) keeps only its last success. */
    o = jcat(b, EM_JSON_CAP, o, ",{\"name\":\"Open-Meteo Wetter\",\"host\":\"api.open-meteo.com\",\"used\":1,\"tomorrow\":1,"
             "\"last_ok\":%lld,\"fails\":%d,", (long long)pv.fetched, pv.err[0] ? 1 : 0);
    o = em_str(b, o, "err", pv.err);
    static EXT_RAM_BSS_ATTR pv_dwd_t dw;
    pv_forecast_get_dwd(&dw);
    o = jcat(b, EM_JSON_CAP, o, "},{\"name\":\"DWD MOSMIX Wetter (Vergleich)\",\"host\":\"api.brightsky.dev\",\"used\":%d,"
             "\"tomorrow\":1,\"last_ok\":%lld,\"next\":%lld,\"fails\":%d,", dw.n ? 1 : 0, (long long)dw.fetched,
             (long long)dw.next, dw.err[0] ? 1 : 0);
    o = em_str(b, o, "err", dw.err);
    return jcat(b, EM_JSON_CAP, o, "}]}");
}

static int em_forecast(char *b)
{
    static EXT_RAM_BSS_ATTR pv_fc_t pv;
    pv_forecast_get(&pv);
    int o = jcat(b, EM_JSON_CAP, 0, "{\"fetched\":%lld,", (long long)pv.fetched);
    o = em_str(b, o, "err", pv.err);
    o = jcat(b, EM_JSON_CAP, o, ",\"t0\":%lld,\"step\":%d,\"meas_t0\":%lld,",
             (long long)pv.total_kw.t0, EM_SLOT_S, (long long)pv.meas_t0);
    o = em_arr(b, o, "total", &pv.total_kw, 3);
    /* The DWD's forecast for the same planes, same grid (pv_forecast.h). */
    static EXT_RAM_BSS_ATTR pv_dwd_t dw;
    pv_forecast_get_dwd(&dw);
    o = jcat(b, EM_JSON_CAP, o, ",\"dwd\":{\"fetched\":%lld,\"t0\":%lld,", (long long)dw.fetched, (long long)dw.total_kw.t0);
    o = em_str(b, o, "station", dw.station); o = jcat(b, EM_JSON_CAP, o, ",");
    o = em_num(b, o, "dist_km", dw.dist_km, 1); o = jcat(b, EM_JSON_CAP, o, ",");
    o = em_str(b, o, "err", dw.err); o = jcat(b, EM_JSON_CAP, o, ",");
    o = em_arr(b, o, "total", &dw.total_kw, 2);
    o = jcat(b, EM_JSON_CAP, o, ",\"planes\":[");
    for (int i = 0; i < dw.n; i++) {
        o = jcat(b, EM_JSON_CAP, o, "%s{", i ? "," : "");
        o = em_num(b, o, "kwh_today", dw.kwh_today[i], 2);       o = jcat(b, EM_JSON_CAP, o, ",");
        o = em_num(b, o, "kwh_tomorrow", dw.kwh_tomorrow[i], 2); o = jcat(b, EM_JSON_CAP, o, ",");
        o = em_arr(b, o, "kw", &dw.kw[i], 2);
        o = jcat(b, EM_JSON_CAP, o, "}");
    }
    o = jcat(b, EM_JSON_CAP, o, "]},\"planes\":[");
    for (int i = 0; i < pv.n; i++) {
        const pv_plane_fc_t *p = &pv.p[i];
        o = jcat(b, EM_JSON_CAP, o, "%s{", i ? "," : "");
        o = em_str(b, o, "name", p->name);
        o = jcat(b, EM_JSON_CAP, o, ",");
        o = em_num(b, o, "cal", p->cal, 3);              o = jcat(b, EM_JSON_CAP, o, ",");
        o = em_num(b, o, "kwh_today", p->kwh_today, 2);  o = jcat(b, EM_JSON_CAP, o, ",");
        o = em_num(b, o, "kwh_tomorrow", p->kwh_tomorrow, 2); o = jcat(b, EM_JSON_CAP, o, ",");
        o = em_num(b, o, "meas_kwh_today", p->meas_kwh_today, 2); o = jcat(b, EM_JSON_CAP, o, ",");
        o = em_arr(b, o, "kw", &p->kw, 3);
        /* measured today, per quarter hour from meas_t0: kWh and coverage % */
        int mn = pv.meas_t0 ? pv.meas_n : 0;
        o = jcat(b, EM_JSON_CAP, o, ",\"mkwh\":[");
        for (int k = 0; k < mn; k++)
            o = isnan(p->meas_kwh[k]) ? jcat(b, EM_JSON_CAP, o, "%snull", k ? "," : "")
                                      : jcat(b, EM_JSON_CAP, o, "%s%.4f", k ? "," : "", p->meas_kwh[k]);
        o = jcat(b, EM_JSON_CAP, o, "],\"mcov\":[");
        for (int k = 0; k < mn; k++) o = jcat(b, EM_JSON_CAP, o, "%s%u", k ? "," : "", p->meas_cov[k]);
        o = jcat(b, EM_JSON_CAP, o, "]}");
    }
    return jcat(b, EM_JSON_CAP, o, "]}");
}

static int em_load(char *b)
{
    static EXT_RAM_BSS_ATTR load_profile_t lp;
    load_profile_get(&lp);
    int o = jcat(b, EM_JSON_CAP, 0, "{\"days_wd\":%u,\"days_we\":%u,\"wd\":[", lp.days_wd, lp.days_we);
    for (int i = 0; i < 96; i++)
        o = isnan(lp.wd_kw[i]) ? jcat(b, EM_JSON_CAP, o, "%snull", i ? "," : "")
                               : jcat(b, EM_JSON_CAP, o, "%s%.3f", i ? "," : "", lp.wd_kw[i]);
    o = jcat(b, EM_JSON_CAP, o, "],\"we\":[");
    for (int i = 0; i < 96; i++)
        o = isnan(lp.we_kw[i]) ? jcat(b, EM_JSON_CAP, o, "%snull", i ? "," : "")
                               : jcat(b, EM_JSON_CAP, o, "%s%.3f", i ? "," : "", lp.we_kw[i]);
    /* The long-term record: where the profiles come from, how far it goes
     * back, and today so far. */
    char from[16] = "";
    if (lp.hist_oldest) {
        int y, m, d;
        load_hist_date(lp.hist_oldest, &y, &m, &d);
        snprintf(from, sizeof(from), "%04d-%02d-%02d", y % 10000, m % 100, d % 100);
    }
    o = jcat(b, EM_JSON_CAP, o, "],\"src\":[%u,%u],\"avg_days\":[%u,%u],\"hist_ok\":%d,\"hist_days\":%u,"
             "\"hist_from\":\"%s\",\"today\":[",
             lp.src[0], lp.src[1], lp.avg_days[0], lp.avg_days[1], lp.hist_ok ? 1 : 0, lp.hist_days, from);
    for (int i = 0; i < 96; i++)
        o = isnan(lp.today_kw[i]) ? jcat(b, EM_JSON_CAP, o, "%snull", i ? "," : "")
                                  : jcat(b, EM_JSON_CAP, o, "%s%.3f", i ? "," : "", lp.today_kw[i]);
    /* Load against the weather (load_weather.h) */
    static EXT_RAM_BSS_ATTR load_weather_t wx;
    load_weather_get(&wx);
    o = jcat(b, EM_JSON_CAP, o, "],\"wx\":{\"ok\":%d,\"alpha\":%.4f,\"beta\":%.5f,\"r2\":%.3f,\"n\":%d,"
             "\"kwh_per_k\":%.3f,\"fetched\":%lld,\"days\":[",
             wx.m.ok ? 1 : 0, wx.m.alpha, wx.m.beta, wx.m.r2, wx.m.n, wx.kwh_per_k, (long long)wx.fetched);
    for (int i = 0; i < LW_FC_DAYS; i++) {
        o = jcat(b, EM_JSON_CAP, o, "%s{\"day\":%ld,", i ? "," : "", (long)wx.day[i]);
        o = em_num(b, o, "t", wx.t_mean[i], 1);
        o = jcat(b, EM_JSON_CAP, o, ",\"f\":%.3f}", wx.factor[i]);
    }
    o = jcat(b, EM_JSON_CAP, o, "],");
    o = em_str(b, o, "err", wx.err);
    return jcat(b, EM_JSON_CAP, o, "}}");
}

/* GET /api/em/savings: per local day (oldest first, today last) what the
 * grid cost, what it would have cost without batteries, and the change of
 * the stored energy at what it cost (em_savings.h); ct and kWh. slots of
 * slots_exp quarter hours counted (92/96/100 with the clock change),
 * slots_due of them over; soc_gap: a battery's SoC at a day boundary is
 * missing. cov_s: seconds that went into the sums (against slots_due x 900);
 * slots_part counted for their measured time only, slots_skip left out for
 * too little of it, slots_nocov older records without that information,
 * slots_noprice recorded but left out because no price was known for them
 * (F11: unpriced, not valued with a neighbouring quarter hour's price).
 * basis: what the days WITHOUT "fest" are valued with -- today's battery
 * price (ct per DC kWh) and feed-in settings, so those are an estimate.
 *
 * fest = 1: the result stored when the day closed (em_savings.h), valued
 * with "mit" (deye_ct, byd_ct, feedin_ct, feedin_neg0 of then; fest_seit =
 * unix time it was stored); "neu" is the same day recomputed with today's
 * settings, for comparison only. fest = 0: recomputed, "mit" = today's.
 * imp_ct / rev_ct: import cost and feed-in revenue over the grid's own
 * measured time; slots_split: quarter hours with import and export counted
 * apart; cov_grid_s / cov_pv_s / cov_house_s: measured seconds per quantity. */
static int em_savings_json(char *b)
{
    static EXT_RAM_BSS_ATTR em_sav_day_t d[EM_SAV_DAYS];
    int n = em_savings_get(d, EM_SAV_DAYS);
    int o = jcat(b, EM_JSON_CAP, 0, "{\"days\":[");
    for (int i = 0; i < n; i++) {
        o = jcat(b, EM_JSON_CAP, o, "%s{\"t0\":%lld,\"slots\":%u,\"slots_exp\":%u,\"slots_due\":%u,\"soc_gap\":%d,"
                 "\"cost\":%.1f,\"base\":%.1f,\"stored\":%.1f,"
                 "\"imp\":%.2f,\"exp\":%.2f,\"pv\":%.2f,\"house\":%.2f,"
                 "\"cov_s\":%lu,\"slots_part\":%u,\"slots_skip\":%u,\"slots_nocov\":%u,\"slots_noprice\":%u",
                 i ? "," : "", (long long)d[i].t0, (unsigned)d[i].slots, (unsigned)d[i].exp_slots,
                 (unsigned)d[i].due_slots, (d[i].flags & EM_SAV_F_SOC_GAP) ? 1 : 0,
                 d[i].cost_ct, d[i].base_ct, d[i].stored_ct,
                 d[i].imp_kwh, d[i].exp_kwh, d[i].pv_kwh, d[i].house_kwh,
                 (unsigned long)d[i].cov_s, (unsigned)d[i].part_slots, (unsigned)d[i].skip_slots,
                 (unsigned)d[i].nocov_slots, (unsigned)d[i].noprice_slots);
        bool fest = (d[i].flags & EM_SAV_F_STORED) != 0;
        o = jcat(b, EM_JSON_CAP, o, ",\"imp_ct\":%.1f,\"rev_ct\":%.1f,\"slots_split\":%u,"
                 "\"cov_grid_s\":%lu,\"cov_pv_s\":%lu,\"cov_house_s\":%lu,\"fest\":%d,\"fest_seit\":%lld,\"mit\":{",
                 d[i].imp_ct, d[i].rev_ct, (unsigned)d[i].split_slots, (unsigned long)d[i].cov_grid_s,
                 (unsigned long)d[i].cov_pv_s, (unsigned long)d[i].cov_house_s, fest ? 1 : 0,
                 (long long)d[i].closed_at);
        o = em_num(b, o, "deye_ct", d[i].v_deye_ct, 2); o = jcat(b, EM_JSON_CAP, o, ",");
        o = em_num(b, o, "byd_ct", d[i].v_byd_ct, 2);   o = jcat(b, EM_JSON_CAP, o, ",");
        o = em_num(b, o, "feedin_ct", d[i].feedin_ct, 2);
        o = jcat(b, EM_JSON_CAP, o, ",\"feedin_neg0\":%d}", d[i].feedin_neg0 ? 1 : 0);
        if (fest)
            o = jcat(b, EM_JSON_CAP, o, ",\"neu\":{\"cost\":%.1f,\"base\":%.1f,\"stored\":%.1f}",
                     d[i].now_cost_ct, d[i].now_base_ct, d[i].now_stored_ct);
        o = jcat(b, EM_JSON_CAP, o, "}");
    }
    em_sav_basis_t bs;
    em_savings_basis(&bs);
    o = jcat(b, EM_JSON_CAP, o, "],\"estimate\":1,\"basis\":{");
    o = em_num(b, o, "deye_ct", bs.deye_ct, 2); o = jcat(b, EM_JSON_CAP, o, ",");
    o = em_num(b, o, "byd_ct", bs.byd_ct, 2);   o = jcat(b, EM_JSON_CAP, o, ",");
    o = em_num(b, o, "feedin_ct", bs.feedin_ct, 2);
    return jcat(b, EM_JSON_CAP, o, ",\"feedin_neg0\":%d}}", bs.feedin_neg0 ? 1 : 0);
}

/* GET /api/em/loadhist?off=0&n=14: stored days, newest first -- date,
 * weekday (0 = Sunday), energy, and the 96 quarter-hour means in W. At most
 * 31 days per call (~17 kB); `total` tells how many there are. */
static int em_loadhist(httpd_req_t *req, char *b)
{
    char q[48] = "", v[12];
    int off = 0, n = 14;
    httpd_req_get_url_query_str(req, q, sizeof(q));
    if (httpd_query_key_value(q, "off", v, sizeof(v)) == ESP_OK) off = atoi(v);
    if (httpd_query_key_value(q, "n", v, sizeof(v)) == ESP_OK) n = atoi(v);
    if (off < 0) off = 0;
    if (n < 1) n = 1;
    if (n > 31) n = 31;
    int32_t oldest = 0;
    int total = load_hist_count(&oldest);
    int o = jcat(b, EM_JSON_CAP, 0, "{\"total\":%d,\"off\":%d,\"days\":[", total, off);
    static EXT_RAM_BSS_ATTR lh_day_t d;
    for (int k = 0; k < n && load_hist_get(off + k, &d); k++) {
        int y, m, dd;
        load_hist_date(d.day, &y, &m, &dd);
        double kwh = 0.0;
        for (int i = 0; i < LH_SLOTS; i++) if (d.w[i] != LH_NONE) kwh += d.w[i] / 4000.0;
        o = jcat(b, EM_JSON_CAP, o, "%s{\"date\":\"%04d-%02d-%02d\",\"wd\":%u,\"kwh\":%.2f,\"w\":[",
                 k ? "," : "", y % 10000, m % 100, dd % 100, d.wday, kwh);
        for (int i = 0; i < LH_SLOTS; i++)
            o = d.w[i] == LH_NONE ? jcat(b, EM_JSON_CAP, o, "%snull", i ? "," : "")
                                  : jcat(b, EM_JSON_CAP, o, "%s%u", i ? "," : "", d.w[i]);
        o = jcat(b, EM_JSON_CAP, o, "]}");
    }
    return jcat(b, EM_JSON_CAP, o, "]}");
}

/* GET /api/em/hist?from=<unix>&n=<slots>: what happened per quarter hour
 * (em_hist.h) from `from` on, at most EM_MAX_SLOTS. Without `from`: since
 * local midnight. null where nothing was recorded. */
static int em_hist_json(httpd_req_t *req, char *b)
{
    char q[64] = "", v[24];
    int64_t now = time(NULL), from = 0;
    int n = 0;
    httpd_req_get_url_query_str(req, q, sizeof(q));
    if (httpd_query_key_value(q, "from", v, sizeof(v)) == ESP_OK) from = atoll(v);
    if (httpd_query_key_value(q, "n", v, sizeof(v)) == ESP_OK) n = atoi(v);
    if (from <= 0) {
        time_t tt = (time_t)now;
        struct tm tm;
        localtime_r(&tt, &tm);
        tm.tm_hour = tm.tm_min = tm.tm_sec = 0;
        tm.tm_isdst = -1;
        from = (int64_t)mktime(&tm);
    }
    from = em_slot_floor(from);
    if (n <= 0) n = (int)((now - from) / EM_SLOT_S) + 1;
    if (n > EM_MAX_SLOTS) n = EM_MAX_SLOTS;
    if (n < 1) n = 1;
    static EXT_RAM_BSS_ATTR eh_slot_t h[EM_MAX_SLOTS];
    int found = em_hist_range(from, n, h);
    int64_t oldest = 0;
    int total = em_hist_count(&oldest);
    int o = jcat(b, EM_JSON_CAP, 0, "{\"t0\":%lld,\"step\":%d,\"n\":%d,\"found\":%d,\"total\":%d,\"oldest\":%lld",
                 (long long)from, EM_SLOT_S, n, found, total, (long long)oldest);
    o = jcat(b, EM_JSON_CAP, o, ",\"act\":[");
    for (int i = 0; i < n; i++)
        o = h[i].valid && h[i].act != EH_ACT_NONE ? jcat(b, EM_JSON_CAP, o, "%s%u", i ? "," : "", h[i].act)
                                                  : jcat(b, EM_JSON_CAP, o, "%snull", i ? "," : "");
    o = jcat(b, EM_JSON_CAP, o, "],\"flags\":[");
    for (int i = 0; i < n; i++)
        o = h[i].valid ? jcat(b, EM_JSON_CAP, o, "%s%u", i ? "," : "", h[i].flags | (h[i].mode << 4))
                       : jcat(b, EM_JSON_CAP, o, "%snull", i ? "," : "");
    /* flags: bit 0 plan active, bit 1 paused, bits 4.. EM_MODE_*.
     * cov: seconds of the slot with grid, PV and house all measured; src /
     * conf: EH_SRC_* / EH_CONF_* of the Deye order. null = not recorded
     * (older records). */
    o = jcat(b, EM_JSON_CAP, o, "],\"cov\":[");
    for (int i = 0; i < n; i++)
        o = h[i].valid && h[i].cov_known ? jcat(b, EM_JSON_CAP, o, "%s%u", i ? "," : "", (unsigned)h[i].cov_s)
                                         : jcat(b, EM_JSON_CAP, o, "%snull", i ? "," : "");
    o = jcat(b, EM_JSON_CAP, o, "],\"src\":[");
    for (int i = 0; i < n; i++)
        o = h[i].valid && h[i].src != EH_SRC_UNKNOWN ? jcat(b, EM_JSON_CAP, o, "%s%u", i ? "," : "", (unsigned)h[i].src)
                                                     : jcat(b, EM_JSON_CAP, o, "%snull", i ? "," : "");
    o = jcat(b, EM_JSON_CAP, o, "],\"conf\":[");
    for (int i = 0; i < n; i++)
        o = h[i].valid && h[i].conf != EH_CONF_UNKNOWN ? jcat(b, EM_JSON_CAP, o, "%s%u", i ? "," : "", (unsigned)h[i].conf)
                                                       : jcat(b, EM_JSON_CAP, o, "%snull", i ? "," : "");
    /* From the second record (em_hist.h, `side`); null on slots without one.
     * byd_src / byd_conf / byd_kind: EH_BSRC_* / EH_CONF_* / EH_BKIND_* of the
     * BYD order; cov_grid, cov_pv, cov_house, cov_bat: seconds each was
     * measured; imp_wh / exp_wh: grid energy by direction over the grid's
     * own measured time. */
    static const struct { const char *key; size_t off; } B[] = {
        { "byd_src", offsetof(eh_slot_t, byd_src) }, { "byd_conf", offsetof(eh_slot_t, byd_conf) },
        { "byd_kind", offsetof(eh_slot_t, byd_kind) },
    };
    for (size_t f = 0; f < sizeof(B) / sizeof(B[0]); f++) {
        o = jcat(b, EM_JSON_CAP, o, "],\"%s\":[", B[f].key);
        for (int i = 0; i < n; i++) {
            unsigned x = *((const uint8_t *)&h[i] + B[f].off);
            /* a recorded order: the source says so (kind and conf may be 0) */
            o = h[i].valid && h[i].side && h[i].byd_src != EH_BSRC_UNKNOWN
                    ? jcat(b, EM_JSON_CAP, o, "%s%u", i ? "," : "", x)
                    : jcat(b, EM_JSON_CAP, o, "%snull", i ? "," : "");
        }
    }
    static const char *const CQ[EH_Q_N] = { [EH_Q_GRID] = "cov_grid", [EH_Q_PV] = "cov_pv",
                                            [EH_Q_HOUSE] = "cov_house", [EH_Q_BAT] = "cov_bat" };
    for (int q = 0; q < EH_Q_N; q++) {
        o = jcat(b, EM_JSON_CAP, o, "],\"%s\":[", CQ[q]);
        for (int i = 0; i < n; i++)
            o = h[i].valid && h[i].side ? jcat(b, EM_JSON_CAP, o, "%s%u", i ? "," : "", (unsigned)h[i].cov_q[q])
                                        : jcat(b, EM_JSON_CAP, o, "%snull", i ? "," : "");
    }
    static const struct { const char *key; size_t off; int dec; } F[] = {
        { "imp_wh", offsetof(eh_slot_t, imp_wh),    0 },
        { "exp_wh", offsetof(eh_slot_t, exp_wh),    0 },
        { "soc",   offsetof(eh_slot_t, deye_soc),   1 },
        { "byd",   offsetof(eh_slot_t, byd_soc),    1 },
        { "bat",   offsetof(eh_slot_t, deye_bat_w), 0 },
        { "grid",  offsetof(eh_slot_t, grid_w),     0 },
        { "pv",    offsetof(eh_slot_t, pv_w),       0 },
        { "house", offsetof(eh_slot_t, house_w),    0 },
        { "price", offsetof(eh_slot_t, price_ct),   2 },
    };
    for (size_t f = 0; f < sizeof(F) / sizeof(F[0]); f++) {
        o = jcat(b, EM_JSON_CAP, o, "],\"%s\":[", F[f].key);
        for (int i = 0; i < n; i++) {
            float x = *(const float *)((const char *)&h[i] + F[f].off);
            o = !h[i].valid || isnan(x) ? jcat(b, EM_JSON_CAP, o, "%snull", i ? "," : "")
                                        : jcat(b, EM_JSON_CAP, o, "%s%.*f", i ? "," : "", F[f].dec, x);
        }
    }
    return jcat(b, EM_JSON_CAP, o, "]}");
}

/* GET /api/em/hist.csv?days=<n> | ?from=<unix>[&to=<unix>]: the quarter-hour
 * record as a CSV download, for working on a past day at the computer.
 * days = local days back including today (default 7, 0 = everything
 * stored); from/to are unix times, `to` exclusive (default: now -- the
 * running quarter hour is not in the record yet). One row for EVERY quarter
 * hour of the span, so a gap is a row with aufgezeichnet = 0 and empty
 * fields. Comma separated, decimal point; local time plus its UTC offset
 * (the hour repeated at the end of summer time stays unambiguous).
 *
 * plan_aktiv (formerly "ausgefuehrt"): the plan was active for most of the
 * quarter hour -- NOT that the inverter took the order. What was in force is
 * in the last three columns, empty for records from before they were kept:
 * auftrag_quelle (who ordered the Deye), auftrag_bestaetigt (bestaetigt /
 * ausstehend / fehlgeschlagen) and abdeckung_s (seconds of the 900 in which
 * grid, PV and house were all measured).
 *
 * Behind them, from the second record (em_hist.h): byd_auftrag_quelle (who
 * ordered the BYD), byd_auftrag_bestaetigt, byd_auftrag_art (sperre / laden
 * / entladen), the seconds each quantity was measured (messzeit_*_s) and
 * the grid energy by direction (netz_bezug_wh, netz_einspeisung_wh). A
 * quarter hour from before these were kept says "nicht_aufgezeichnet" in
 * the two BYD order columns and leaves the rest empty. New columns are only
 * ever added at the end.
 *
 * Streamed in chunks of EM_CSV_STEP rows through the PSRAM buffer `b`
 * (EM_JSON_CAP): a year is ~3 MB and never in memory at once, nothing big
 * is on the handler's stack. */
#define EM_CSV_STEP 128
static esp_err_t em_hist_csv(httpd_req_t *req, char *b)
{
    char q[96] = "", v[24];
    int64_t now = time(NULL), from = 0, to = 0;
    int days = 7;
    httpd_req_get_url_query_str(req, q, sizeof(q));
    if (httpd_query_key_value(q, "from", v, sizeof(v)) == ESP_OK) from = atoll(v);
    if (httpd_query_key_value(q, "to", v, sizeof(v)) == ESP_OK)   to = atoll(v);
    if (httpd_query_key_value(q, "days", v, sizeof(v)) == ESP_OK) days = atoi(v);
    int64_t oldest = 0;
    int total = em_hist_count(&oldest);
    if (to <= 0 || to > now) to = now;
    to = em_slot_floor(to);
    if (from <= 0) {
        if (days <= 0) {
            from = oldest;
        } else {
            time_t tt = (time_t)now;
            struct tm tm;
            localtime_r(&tt, &tm);
            tm.tm_hour = tm.tm_min = tm.tm_sec = 0;
            tm.tm_mday -= days > 400 ? 399 : days - 1;
            tm.tm_isdst = -1;
            from = (int64_t)mktime(&tm);
        }
    }
    from = em_slot_floor(from);
    if (from < oldest) from = oldest;          /* nothing before the oldest record */
    if (total <= 0) from = to;                 /* empty record: the header only    */

    httpd_resp_set_type(req, "text/csv; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"deye-verlauf.csv\"");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    int o = jcat(b, EM_JSON_CAP, 0, "zeit_lokal,utc_offset,unix,aufgezeichnet,preis_ct,plan,plan_aktiv,pausiert,"
                 "betriebsart,deye_soc,byd_soc,deye_akku_w,netz_w,pv_w,haus_w,"
                 "auftrag_quelle,auftrag_bestaetigt,abdeckung_s,"
                 "byd_auftrag_quelle,byd_auftrag_bestaetigt,byd_auftrag_art,"
                 "messzeit_netz_s,messzeit_pv_s,messzeit_haus_s,messzeit_deye_akku_s,"
                 "netz_bezug_wh,netz_einspeisung_wh\r\n");
    static const char *const BSRC[]  = { "nicht_aufgezeichnet", "niemand", "plan", "preisschwelle", "web", "mqtt",
                                         "display", "sperre_von_hand", "ruecknahme", "unbenannt" };
    static const char *const BKIND[] = { "", "sperre", "laden", "entladen" };
    static const char *const SRC[]  = { "", "niemand", "display", "mqtt", "web", "preisschwelle", "plan",
                                        "leistungsdurchlauf", "system" };
    static const char *const CONF[] = { "", "bestaetigt", "ausstehend", "fehlgeschlagen" };
    static EXT_RAM_BSS_ATTR eh_slot_t h[EM_CSV_STEP];
    static const char *const ACT[]  = { "normal", "halten", "laden" };
    static const char *const MODE[] = { "aus", "nur_planen", "automatik" };
    static const struct { size_t off; int dec; } F[] = {
        { offsetof(eh_slot_t, deye_soc),   1 },
        { offsetof(eh_slot_t, byd_soc),    1 },
        { offsetof(eh_slot_t, deye_bat_w), 0 },
        { offsetof(eh_slot_t, grid_w),     0 },
        { offsetof(eh_slot_t, pv_w),       0 },
        { offsetof(eh_slot_t, house_w),    0 },
    };
    for (int64_t t = from; t < to; t += (int64_t)EM_CSV_STEP * EM_SLOT_S) {
        int64_t left = (to - t) / EM_SLOT_S;
        int n = left > EM_CSV_STEP ? EM_CSV_STEP : (int)left;
        em_hist_range(t, n, h);
        for (int i = 0; i < n; i++) {
            time_t tt = (time_t)(t + (int64_t)i * EM_SLOT_S);
            struct tm l, g;
            localtime_r(&tt, &l);
            gmtime_r(&tt, &g);
            /* local minus UTC in minutes, from the two broken-down times */
            int dd  = l.tm_year != g.tm_year ? (l.tm_year > g.tm_year ? 1 : -1) : l.tm_yday - g.tm_yday;
            int off = dd * 1440 + (l.tm_hour - g.tm_hour) * 60 + (l.tm_min - g.tm_min);
            int ao  = off < 0 ? -off : off;
            o = jcat(b, EM_JSON_CAP, o, "%04d-%02d-%02d %02d:%02d,%c%02d:%02d,%lld,%d,",
                     l.tm_year + 1900, l.tm_mon + 1, l.tm_mday, l.tm_hour, l.tm_min,
                     off < 0 ? '-' : '+', ao / 60, ao % 60, (long long)tt, h[i].valid ? 1 : 0);
            const eh_slot_t *s = &h[i];
            if (!s->valid) { o = jcat(b, EM_JSON_CAP, o, ",,,,,,,,,,,,,,,,,,,,,,\r\n"); continue; }
            if (!isnan(s->price_ct)) o = jcat(b, EM_JSON_CAP, o, "%.2f", s->price_ct);
            o = jcat(b, EM_JSON_CAP, o, ",%s,%d,%d,", s->act <= 2 ? ACT[s->act] : "",
                     (s->flags & EH_F_ACTING) ? 1 : 0, (s->flags & EH_F_PAUSED) ? 1 : 0);
            if (s->mode <= 2) o = jcat(b, EM_JSON_CAP, o, "%s", MODE[s->mode]);
            else              o = jcat(b, EM_JSON_CAP, o, "%u", (unsigned)s->mode);
            for (size_t f = 0; f < sizeof(F) / sizeof(F[0]); f++) {
                float x = *(const float *)((const char *)s + F[f].off);
                o = isnan(x) ? jcat(b, EM_JSON_CAP, o, ",") : jcat(b, EM_JSON_CAP, o, ",%.*f", F[f].dec, x);
            }
            if (s->src < sizeof(SRC) / sizeof(SRC[0])) o = jcat(b, EM_JSON_CAP, o, ",%s", SRC[s->src]);
            else                                       o = jcat(b, EM_JSON_CAP, o, ",%u", (unsigned)s->src);
            o = jcat(b, EM_JSON_CAP, o, ",%s,", CONF[s->conf & 3]);
            if (s->cov_known) o = jcat(b, EM_JSON_CAP, o, "%u", (unsigned)s->cov_s);
            if (!s->side || s->byd_src == EH_BSRC_UNKNOWN) {
                o = jcat(b, EM_JSON_CAP, o, ",%s,%s,", BSRC[0], BSRC[0]);
            } else {
                if (s->byd_src < sizeof(BSRC) / sizeof(BSRC[0])) o = jcat(b, EM_JSON_CAP, o, ",%s", BSRC[s->byd_src]);
                else                                             o = jcat(b, EM_JSON_CAP, o, ",%u", (unsigned)s->byd_src);
                o = jcat(b, EM_JSON_CAP, o, ",%s,%s", CONF[s->byd_conf & 3], BKIND[s->byd_kind & 3]);
            }
            if (s->side) {
                o = jcat(b, EM_JSON_CAP, o, ",%u,%u,%u,%u", (unsigned)s->cov_q[EH_Q_GRID], (unsigned)s->cov_q[EH_Q_PV],
                         (unsigned)s->cov_q[EH_Q_HOUSE], (unsigned)s->cov_q[EH_Q_BAT]);
                o = isnan(s->imp_wh) ? jcat(b, EM_JSON_CAP, o, ",") : jcat(b, EM_JSON_CAP, o, ",%.0f", s->imp_wh);
                o = isnan(s->exp_wh) ? jcat(b, EM_JSON_CAP, o, ",") : jcat(b, EM_JSON_CAP, o, ",%.0f", s->exp_wh);
            } else {
                o = jcat(b, EM_JSON_CAP, o, ",,,,,,");
            }
            o = jcat(b, EM_JSON_CAP, o, "\r\n");
        }
        if (httpd_resp_send_chunk(req, b, o) != ESP_OK) return ESP_FAIL;
        o = 0;
    }
    if (o > 0 && httpd_resp_send_chunk(req, b, o) != ESP_OK) return ESP_FAIL;   /* header only */
    return httpd_resp_send_chunk(req, NULL, 0);
}

/* "rsv":{...} for /api/em/plan and /api/em/who (no trailing comma). Three
 * states apart (B2): stored / soc / until come straight from the SETTINGS
 * (in every mode; the delete button follows `stored`), `state` is the
 * computed reachability (EM_RSV_*: 2 and 6 = not computable now), `exec`
 * what the automation does about it (EM_RSV_X_*), `mode` the manager's. */
static int em_rsv_json(char *b, int o, const em_status_t *st)
{
    static EXT_RAM_BSS_ATTR em_cfg_t rc;         /* single httpd task */
    em_cfg_get(&rc);
    bool stored = rc.rsv_on != 0;
    int64_t until = stored ? (int64_t)rc.rsv_until : 0;
    /* Deleted or changed a moment ago and the manager has not been round
     * yet: nothing computed is shown next to another target. */
    bool same = stored && st->rsv_stored && st->rsv_until == until && st->rsv_soc == rc.rsv_soc;
    uint8_t state = !stored ? EM_RSV_OFF : same ? st->rsv_state : EM_RSV_NOCALC;
    uint8_t exec  = !stored ? EM_RSV_X_NONE : same ? st->rsv_exec
                  : rc.mode == EM_MODE_OFF ? EM_RSV_X_OFF : rc.mode != EM_MODE_AUTO ? EM_RSV_X_PLAN : EM_RSV_X_WAIT;
    bool calc = same && (state == EM_RSV_OK || state == EM_RSV_SHORT);
    char ut[24], ft[24], tt[24];
    em_local_txt(until, ut, sizeof(ut));
    em_local_txt(calc ? st->rsv_from : 0, ft, sizeof(ft));
    em_local_txt(calc ? st->rsv_to : 0, tt, sizeof(tt));
    o = jcat(b, EM_JSON_CAP, o, "\"rsv\":{\"stored\":%d,\"state\":%u,\"exec\":%u,\"mode\":%u,\"soc\":%u,"
             "\"until\":%lld,\"until_txt\":\"%s\",\"soc_at\":%.1f,\"grid_kwh\":%.2f,\"cost_ct\":%.1f,\"slots\":%u,"
             "\"from\":%lld,\"to\":%lld,\"from_txt\":\"%s\",\"to_txt\":\"%s\",",
             stored ? 1 : 0, (unsigned)state, (unsigned)exec, (unsigned)rc.mode, (unsigned)rc.rsv_soc,
             (long long)until, ut,
             calc && isfinite(st->rsv_soc_at) ? (double)st->rsv_soc_at : -1.0,
             calc && isfinite(st->rsv_grid_kwh) ? (double)st->rsv_grid_kwh : 0.0,
             calc && isfinite(st->rsv_cost_ct) ? (double)st->rsv_cost_ct : 0.0, calc ? (unsigned)st->rsv_slots : 0u,
             calc ? (long long)st->rsv_from : 0LL, calc ? (long long)st->rsv_to : 0LL, ft, tt);
    static const em_rsv_win_t none;
    o = em_rsv_win_json(b, EM_JSON_CAP, o, calc ? &st->rsv_win : &none);
    /* F18: past its deadline, its deletion refused by the store (retried) */
    o = jcat(b, EM_JSON_CAP, o, ",\"del_pending\":%d", stored && st->rsv_del_pending ? 1 : 0);
    return jcat(b, EM_JSON_CAP, o, "}");
}

static int em_plan_json(char *b)
{
    static EXT_RAM_BSS_ATTR em_plan_t p;
    static EXT_RAM_BSS_ATTR em_status_t st;
    static EXT_RAM_BSS_ATTR fronius_storage_status_t fs;
    em_mgr_get_plan(&p);
    em_mgr_get_status(&st);
    fronius_storage_get(&fs);
    int o = jcat(b, EM_JSON_CAP, 0, "{\"mode\":%u,\"updated\":%lld,\"acting\":%d,\"paused\":%d,\"refused\":%d,",
                 st.mode, (long long)st.updated, st.acting ? 1 : 0, st.paused ? 1 : 0, st.refused ? 1 : 0);
    o = em_rsv_json(b, o, &st);
    o = jcat(b, EM_JSON_CAP, o, ",");
    o = em_str(b, o, "err", st.err);
    o = jcat(b, EM_JSON_CAP, o, ",\"t0\":%lld,\"step\":%d,\"n\":%u,\"act\":[", (long long)p.t0, EM_SLOT_S, p.n);
    for (int i = 0; i < p.n; i++) o = jcat(b, EM_JSON_CAP, o, "%s%u", i ? "," : "", p.s[i].act);
    o = jcat(b, EM_JSON_CAP, o, "],\"kw\":[");
    for (int i = 0; i < p.n; i++) o = jcat(b, EM_JSON_CAP, o, "%s%.2f", i ? "," : "", p.s[i].charge_kw);
    o = jcat(b, EM_JSON_CAP, o, "],\"soc\":[");
    for (int i = 0; i < p.n; i++) o = jcat(b, EM_JSON_CAP, o, "%s%.1f", i ? "," : "", p.s[i].soc_end);
    o = jcat(b, EM_JSON_CAP, o, "],\"grid\":[");
    for (int i = 0; i < p.n; i++) o = jcat(b, EM_JSON_CAP, o, "%s%.2f", i ? "," : "", p.s[i].grid_kw);
    o = jcat(b, EM_JSON_CAP, o, "],\"for\":[");
    for (int i = 0; i < p.n; i++) o = jcat(b, EM_JSON_CAP, o, "%s%d", i ? "," : "", p.s[i].for_slot);
    /* The BYD's grid charge, on the plan's grid (1 = charge from the grid). */
    {
        static EXT_RAM_BSS_ATTR uint8_t bc[EM_MAX_SLOTS];
        int64_t bt0 = 0;
        uint16_t bn = em_mgr_get_byd_chg(bc, &bt0);
        o = jcat(b, EM_JSON_CAP, o, "],\"bydc\":[");
        for (int i = 0; i < p.n; i++) {
            int64_t t = p.t0 + (int64_t)i * EM_SLOT_S;
            int k = bn && t >= bt0 ? (int)((t - bt0) / EM_SLOT_S) : -1;
            o = jcat(b, EM_JSON_CAP, o, "%s%u", i ? "," : "", k >= 0 && k < bn ? bc[k] : 0);
        }
    }
    o = jcat(b, EM_JSON_CAP, o, "],\"fc_from\":%lld,\"steps\":%lu,\"cut\":%d,"
             "\"plan_ms\":%lu,\"tls_ms\":%lu,\"tls_max\":%lu,\"idle_gap\":%lu,",
             (long long)st.fc_from, (unsigned long)st.plan_steps, st.plan_cut ? 1 : 0,
             (unsigned long)st.plan_ms, (unsigned long)https_open_ms(false), (unsigned long)https_open_ms(true),
             (unsigned long)s_idle_gap_ms);
    o = jcat(b, EM_JSON_CAP, o, "\"byd_grid\":{\"on\":%d,\"now\":%d,\"ours\":%d,\"from\":%lld,\"to\":%lld,",
             st.byd_grid_on ? 1 : 0, st.byd_chg_now ? 1 : 0, st.byd_chg_ours ? 1 : 0,
             (long long)st.byd_chg_from, (long long)st.byd_chg_to);
    o = em_num(b, o, "need", st.byd_chg_need, 2);
    o = jcat(b, EM_JSON_CAP, o, "},\"run\":{\"deye\":{\"by\":%u,\"w\":%d,\"until\":%lld,\"soc\":%d},\"byd\":{\"by\":%u}",
             st.deye_run_by, st.deye_run_w, (long long)st.deye_run_until, st.deye_run_soc, st.byd_run_by);
    o = jcat(b, EM_JSON_CAP, o, "},\"thr\":{\"deye\":{\"active\":%d,\"full\":%d},\"byd\":{\"active\":%d,\"full\":%d}",
             st.thr_active[0] ? 1 : 0, st.thr_full[0] ? 1 : 0, st.thr_active[1] ? 1 : 0, st.thr_full[1] ? 1 : 0);
    o = jcat(b, EM_JSON_CAP, o, "},\"cost_plan\":%.1f,\"cost_base\":%.1f,\"now\":{\"act\":%u,",
             p.n ? p.cost_plan_ct : 0.0f, p.n ? p.cost_base_ct : 0.0f, st.act_now);
    o = em_str(b, o, "why", st.why);
    o = jcat(b, EM_JSON_CAP, o, ",");
    o = em_num(b, o, "price", st.price_now_ct, 2);  o = jcat(b, EM_JSON_CAP, o, ",");
    o = em_num(b, o, "ren", st.ren_now_pct, 1);     o = jcat(b, EM_JSON_CAP, o, ",");
    o = em_num(b, o, "solar", st.solar_now_pct, 1); o = jcat(b, EM_JSON_CAP, o, ",");
    o = em_num(b, o, "wind", st.wind_now_pct, 1);
    o = jcat(b, EM_JSON_CAP, o, "},");
    o = em_num(b, o, "saving", st.saving_ct, 1);          o = jcat(b, EM_JSON_CAP, o, ",");
    o = em_num(b, o, "pv_today", st.pv_today_kwh, 2);     o = jcat(b, EM_JSON_CAP, o, ",");
    o = em_num(b, o, "pv_tomorrow", st.pv_tomorrow_kwh, 2); o = jcat(b, EM_JSON_CAP, o, ",");
    o = em_num(b, o, "deye_soc", st.deye_soc, 1);
    o = jcat(b, EM_JSON_CAP, o, ",\"next_charge\":[%lld,%lld],\"price\":[", (long long)st.next_charge_from, (long long)st.next_charge_to);
    /* The prices the plan used, for the page's bar chart. */
    static EXT_RAM_BSS_ATTR price_set_t ps;
    price_feed_get(&ps);
    for (int i = 0; i < p.n; i++) {
        float v = em_series_at(&ps.total, p.t0 + (int64_t)i * EM_SLOT_S);
        o = isnan(v) ? jcat(b, EM_JSON_CAP, o, "%snull", i ? "," : "")
                     : jcat(b, EM_JSON_CAP, o, "%s%.2f", i ? "," : "", v);
    }
    bat_lock_t ld, lb;
    bat_lock_get(BAT_DEYE, &ld);
    bat_lock_get(BAT_BYD, &lb);
    em_cfg_t lcfg;
    em_cfg_get(&lcfg);
    /* Deye: `held` only ever meant "the lock timer runs", i.e. the lock was
     * ASKED for. Whether it reaches the inverter is three more questions
     * (mb_hold_state_t): req = requested (operator lock or the manager's
     * hold), sent = the last meter answer carried the correction, effect =
     * what the battery register shows (0 unknown, 1 not discharging, 2 still
     * discharging within the tolerance, 3 discharging past it), warn = the
     * last of these, dis_s = for how long, why = what keeps the correction
     * from being sent. */
    mb_hold_state_t hs;
    modbus_rtu_get_hold_state(&hs);
    o = jcat(b, EM_JSON_CAP, o, "],\"lock\":{\"deye\":{\"on\":%d,\"until\":%lld,\"held\":%d,"
             "\"req\":%d,\"sent\":%d,\"effect\":%u,\"warn\":%d,\"dis_s\":%u,\"why\":\"%s\"},"
             "\"byd\":{\"on\":%d,\"until\":%lld,\"held\":%d,\"allowed\":%d}}",
             ld.on ? 1 : 0, (long long)ld.until, modbus_rtu_lock_active() ? 1 : 0,
             hs.requested ? 1 : 0, hs.sent ? 1 : 0, (unsigned)hs.effect, hs.violated ? 1 : 0,
             (unsigned)hs.discharge_s, hs.requested ? modbus_rtu_hold_why_text(hs.why) : "",
             lb.on ? 1 : 0, (long long)lb.until, fs.blocked && fs.lock_req ? 1 : 0, lcfg.byd_ctrl ? 1 : 0);
    deye_force_t dfo;
    deye_force_get(&dfo);
    o = jcat(b, EM_JSON_CAP, o, ",\"deye_force\":{\"mode\":%u,\"w\":%u,\"until\":%lld,\"soc\":%u,\"active\":%d,",
             dfo.mode, dfo.w, (long long)dfo.until, dfo.soc, dfo.active ? 1 : 0);
    o = em_str(b, o, "end", dfo.end);
    o = jcat(b, EM_JSON_CAP, o, "}");
    o = jcat(b, EM_JSON_CAP, o, ",\"byd\":{\"ok\":%d,", fs.ok ? 1 : 0);
    o = em_num(b, o, "soc", em_byd_soc_now(), 1);
    o = jcat(b, EM_JSON_CAP, o, ",\"blocked\":%d,\"no_revert\":%d,\"forcing\":%d,\"force\":%u,"
             "\"force_w\":%u,\"force_until\":%lld,\"force_soc\":%.0f,",
             fs.blocked ? 1 : 0, fs.no_revert ? 1 : 0, fs.forcing ? 1 : 0, fs.force,
             fs.force_w, (long long)fs.force_until, fs.force ? (double)fs.force_soc : 0.0);
    o = jcat(b, EM_JSON_CAP, o, "\"cap\":%u,\"cap_on\":%d,",
             fs.cap_pct ? fs.cap_pct : 100, fs.cap_on ? 1 : 0);
    o = em_str(b, o, "force_end", fs.force_end);
    o = jcat(b, EM_JSON_CAP, o, ",");
    /* A discharge held without a measured SoC: say so while the grace runs. */
    o = em_str(b, o, "force_note", fs.force_note);
    o = jcat(b, EM_JSON_CAP, o, ",\"soc_valid\":%d,\"force_soc_lost\":%d,\"force_soc_until\":%lld,",
             fs.soc_valid ? 1 : 0, fs.force_soc_lost ? 1 : 0, (long long)fs.force_soc_until);
    o = em_str(b, o, "err", fs.err);
    o = jcat(b, EM_JSON_CAP, o, "}");
    /* Signals for flexible loads, the BYD plan, the problems (energy_mgr.h) */
    o = jcat(b, EM_JSON_CAP, o, ",\"sig\":{\"cheap\":%d,\"win\":[%lld,%lld],\"win_h\":%u,",
             st.cheap_now ? 1 : 0, (long long)st.win_from, (long long)st.win_to,
             lcfg.win_hours ? lcfg.win_hours : EM_DEF_WIN_HOURS);
    o = em_num(b, o, "win_ct", st.win_ct, 2);          o = jcat(b, EM_JSON_CAP, o, ",");
    o = jcat(b, EM_JSON_CAP, o, "\"surplus\":%d,", st.surplus_on ? 1 : 0);
    o = em_num(b, o, "surplus_kw", st.surplus_kw, 2);
    o = jcat(b, EM_JSON_CAP, o, "},\"byd_plan\":{\"on\":%d,\"hold\":%d,",
             st.byd_plan_on ? 1 : 0, st.byd_hold_now ? 1 : 0);
    o = em_num(b, o, "thr", st.byd_thr_ct, 1);
    o = jcat(b, EM_JSON_CAP, o, "},\"loss_meas\":%d,", st.loss_measured ? 1 : 0);
    o = em_num(b, o, "load_factor", st.load_factor, 3);
    o = jcat(b, EM_JSON_CAP, o, ",\"problem\":%d,", st.problem ? 1 : 0);
    o = em_str(b, o, "problems", st.problems);
    return jcat(b, EM_JSON_CAP, o, "}");
}

static int em_fronius(char *b)
{
    static EXT_RAM_BSS_ATTR fronius_storage_status_t fs;
    fronius_storage_get(&fs);
    int o = jcat(b, EM_JSON_CAP, 0, "{\"ok\":%d,", fs.ok ? 1 : 0);
    o = em_str(b, o, "ip", fs.ip);
    o = jcat(b, EM_JSON_CAP, o, ",\"addr\":%u,", fs.addr);
    o = em_num(b, o, "soc", fs.soc_pct, 2);         o = jcat(b, EM_JSON_CAP, o, ",");
    o = em_num(b, o, "reserve", fs.reserve_pct, 2); o = jcat(b, EM_JSON_CAP, o, ",");
    o = em_num(b, o, "out_rte", fs.out_rte_pct, 2); o = jcat(b, EM_JSON_CAP, o, ",");
    o = em_num(b, o, "in_rte", fs.in_rte_pct, 2);   o = jcat(b, EM_JSON_CAP, o, ",");
    o = em_num(b, o, "wchamax", fs.wchamax_w, 0);
    o = jcat(b, EM_JSON_CAP, o, ",\"ctl_mod\":%u,\"rvrt\":%u,\"cha_st\":%u,\"grid_charge\":%u,\"blocked\":%d,\"read_at\":%lld,"
             "\"no_revert\":%d,\"owed\":%d,",
             fs.ctl_mod, fs.rvrt_s, fs.cha_st, fs.grid_charge, fs.blocked ? 1 : 0, (long long)fs.read_at,
             fs.no_revert ? 1 : 0, fs.owed ? 1 : 0);
    o = jcat(b, EM_JSON_CAP, o, "\"restore_needed\":%d,\"restore_failed\":%d,\"restore_confirmed\":%d,"
             "\"restore_tries\":%u,\"restore_last\":%lld,\"dev_pending\":%d,\"nvs_pending\":%d,"
             "\"force_seq\":%u,\"force_src\":%u,",
             fs.restore_needed ? 1 : 0, fs.restore_failed ? 1 : 0, fs.restore_confirmed ? 1 : 0,
             (unsigned)fs.restore_tries, (long long)fs.restore_last, fs.dev_pending ? 1 : 0, fs.nvs_pending ? 1 : 0,
             (unsigned)fs.force_seq, (unsigned)fs.force_src);
    o = em_str(b, o, "restore_err", fs.restore_err); o = jcat(b, EM_JSON_CAP, o, ",");
    o = jcat(b, EM_JSON_CAP, o, "\"forcing\":%d,\"force\":%u,\"force_w\":%u,\"force_until\":%lld,",
             fs.forcing ? 1 : 0, fs.force, fs.force_w, (long long)fs.force_until);
    o = em_num(b, o, "force_soc", fs.force ? fs.force_soc : NAN, 0); o = jcat(b, EM_JSON_CAP, o, ",");
    /* the operator's base values while a setting of ours is in force (%) */
    o = jcat(b, EM_JSON_CAP, o, "\"base_known\":%d,\"cap\":%u,\"cap_on\":%d,\"lock_req\":%d,",
             fs.base_known ? 1 : 0, fs.cap_pct ? fs.cap_pct : 100, fs.cap_on ? 1 : 0, fs.lock_req ? 1 : 0);
    if (fs.base_known) {
        o = em_num(b, o, "base_out", (int16_t)fs.base_out / 100.0f, 2); o = jcat(b, EM_JSON_CAP, o, ",");
        o = em_num(b, o, "base_in", fs.base_in == 0xFFFF ? NAN : (int16_t)fs.base_in / 100.0f, 2);
        o = jcat(b, EM_JSON_CAP, o, ",");
    }
    o = em_str(b, o, "force_end", fs.force_end);                   o = jcat(b, EM_JSON_CAP, o, ",");
    o = em_str(b, o, "force_note", fs.force_note);
    o = jcat(b, EM_JSON_CAP, o, ",\"soc_valid\":%d,\"force_soc_lost\":%d,\"force_soc_until\":%lld,",
             fs.soc_valid ? 1 : 0, fs.force_soc_lost ? 1 : 0, (long long)fs.force_soc_until);
    /* requested (force*) against confirmed by read-back (force_conf*); an
     * err belongs to the requested order only when force_try equals force_seq */
    o = jcat(b, EM_JSON_CAP, o, "\"force_conf_seq\":%u,\"force_conf\":%u,\"force_conf_w\":%u,\"force_try\":%u,",
             (unsigned)fs.force_conf_seq, (unsigned)fs.force_conf, (unsigned)fs.force_conf_w,
             (unsigned)fs.force_try_seq);
    /* whose originals are on record, against who answers at that address */
    o = jcat(b, EM_JSON_CAP, o, "\"ident\":%u,\"dev_swapped\":%d,\"can_discard\":%d,\"can_adopt\":%d,",
             (unsigned)fs.ident, fs.dev_swapped ? 1 : 0, fs.can_discard ? 1 : 0, fs.can_adopt ? 1 : 0);
    o = em_str(b, o, "restore_sn", fs.restore_sn); o = jcat(b, EM_JSON_CAP, o, ",");
    o = em_str(b, o, "dev_sn", fs.dev_sn);         o = jcat(b, EM_JSON_CAP, o, ",");
    o = em_str(b, o, "err", fs.err);
    return jcat(b, EM_JSON_CAP, o, "}");
}

/* GET /api/em/who -> who regulates each battery right now (ctl_who.h), the
 * automation's state and the last control decisions (ctl_log.h, newest
 * first). The same sentences the touch display shows. */
static int em_who_one(char *b, int o, const char *key, const ctl_who_t *w)
{
    o = jcat(b, EM_JSON_CAP, o, "\"%s\":{\"show\":%d,\"level\":%u,", key, w->show ? 1 : 0, (unsigned)w->level);
    o = em_str(b, o, "line", w->line);
    o = jcat(b, EM_JSON_CAP, o, ",");
    o = em_str(b, o, "detail", w->detail);
    return jcat(b, EM_JSON_CAP, o, "}");
}

/* The facts behind a battery's line (ctl_who_facts_t), as "<key>_facts":
 * dev (text), soc (%, null = none valid since the start), soc_age (s, null),
 * req / conf (CTL_REQ_*: 0 none, 1 charge, 2 discharge, 3 BYD block),
 * req_w, conf_w (W, -1 = none), conf_age (s, null), confirmed (0/1),
 * undo (ctl_undo_t), undo_txt. */
static int em_who_facts(char *b, int o, const char *key, const ctl_who_facts_t *f)
{
    o = jcat(b, EM_JSON_CAP, o, "\"%s_facts\":{", key);
    o = em_str(b, o, "dev", f->dev);
    o = jcat(b, EM_JSON_CAP, o, ",");
    o = em_num(b, o, "soc", f->soc_pct, 1);
    o = f->soc_age_s == UINT32_MAX ? jcat(b, EM_JSON_CAP, o, ",\"soc_age\":null")
                                   : jcat(b, EM_JSON_CAP, o, ",\"soc_age\":%u", (unsigned)f->soc_age_s);
    o = jcat(b, EM_JSON_CAP, o, ",\"req\":%u,\"req_w\":%ld,\"conf\":%u,\"conf_w\":%ld,", (unsigned)f->req,
             (long)f->req_w, (unsigned)f->conf, (long)f->conf_w);
    o = f->conf_age_s == UINT32_MAX ? jcat(b, EM_JSON_CAP, o, "\"conf_age\":null")
                                    : jcat(b, EM_JSON_CAP, o, "\"conf_age\":%u", (unsigned)f->conf_age_s);
    o = jcat(b, EM_JSON_CAP, o, ",\"confirmed\":%d,\"undo\":%u,", f->confirmed ? 1 : 0, (unsigned)f->undo);
    o = em_str(b, o, "undo_txt", f->undo_txt);
    return jcat(b, EM_JSON_CAP, o, "}");
}

/* A unix time as the plant's clock shows it, "Di 22.12. 06:00"; "" for 0.
 * The page prints this instead of converting in the browser, whose time zone
 * may not be the plant's. */
static void em_local_txt(int64_t t, char *out, size_t cap)
{
    static const char *const WD[] = { "So", "Mo", "Di", "Mi", "Do", "Fr", "Sa" };
    out[0] = '\0';
    if (t <= 0) return;
    time_t tt = (time_t)t;
    struct tm tm;
    localtime_r(&tt, &tm);
    snprintf(out, cap, "%s %02d.%02d. %02d:%02d", WD[tm.tm_wday % 7], tm.tm_mday % 100, (tm.tm_mon + 1) % 100,
             tm.tm_hour % 100, tm.tm_min % 100);
}

/* pause_until / pause_next6 are unix times, the *_txt beside them the same
 * moments in the plant's local time. pause_next6: where "bis 06:00 Uhr"
 * would end if asked now (0 without a set clock). pause_volatile: the pause
 * is kept in RAM only and ends with a restart. */
static int em_who(char *b)
{
    static EXT_RAM_BSS_ATTR ctl_who_t w;
    static EXT_RAM_BSS_ATTR ctl_log_entry_t log[CTL_LOG_N];
    int64_t pu = em_mgr_pause_until(), p6 = em_mgr_next_hour(6);
    char put[24], p6t[24];
    em_local_txt(pu, put, sizeof(put));
    em_local_txt(p6, p6t, sizeof(p6t));
    int o = jcat(b, EM_JSON_CAP, 0, "{\"now\":%lld,\"pause_until\":%lld,\"pause_until_txt\":\"%s\","
                 "\"pause_next6\":%lld,\"pause_next6_txt\":\"%s\",\"pause_volatile\":1,",
                 (long long)time(NULL), (long long)pu, put, (long long)p6, p6t);
    {
        /* 4.4: the one-off reserve (em_rsv_json), and the states an operator
         * should see at once: fetches suspended, a battery running against
         * its confirmed order. */
        static EXT_RAM_BSS_ATTR em_status_t es;
        em_mgr_get_status(&es);
        o = em_rsv_json(b, o, &es);
        o = jcat(b, EM_JSON_CAP, o, ",\"feeds_off\":%d,\"alert_dir\":%d,\"alert_dir_byd\":%d,\"byd_plan_alone\":%d,",
                 em_mgr_feeds_suspended() ? 1 : 0, es.alert_dir ? 1 : 0, es.alert_dir_byd ? 1 : 0,
                 es.byd_plan_alone ? 1 : 0);
    }
    ctl_who_deye(&w); o = em_who_one(b, o, "deye", &w); o = jcat(b, EM_JSON_CAP, o, ",");
    ctl_who_byd(&w);  o = em_who_one(b, o, "byd", &w);  o = jcat(b, EM_JSON_CAP, o, ",");
    {
        /* Funktionswunsch: per storage the target device, the last valid SoC
         * with its age, requested against confirmed, and why an undo is open. */
        static EXT_RAM_BSS_ATTR ctl_who_facts_t f;
        ctl_who_facts_deye(&f); o = em_who_facts(b, o, "deye", &f); o = jcat(b, EM_JSON_CAP, o, ",");
        ctl_who_facts_byd(&f);  o = em_who_facts(b, o, "byd", &f);  o = jcat(b, EM_JSON_CAP, o, ",");
    }
    ctl_who_auto(&w); o = em_who_one(b, o, "auto", &w);
    o = jcat(b, EM_JSON_CAP, o, ",\"log\":[");
    int n = ctl_log_get(log, CTL_LOG_N);
    for (int i = 0; i < n; i++) {
        o = jcat(b, EM_JSON_CAP, o, "%s{\"no\":%u,\"t\":%lld,\"up\":%u,", i ? "," : "",
                 (unsigned)log[i].no, (long long)log[i].t, (unsigned)log[i].up_s);
        o = em_str(b, o, "src", log[i].src);
        o = jcat(b, EM_JSON_CAP, o, ",");
        o = em_str(b, o, "text", log[i].text);
        o = jcat(b, EM_JSON_CAP, o, "}");
    }
    return jcat(b, EM_JSON_CAP, o, "]}");
}

static esp_err_t em_get_handler(httpd_req_t *req)
{
    const char *what = req->uri + strlen("/api/em/");
    size_t wl = strcspn(what, "?");
    if (wl == 3 && !strncmp(what, "cfg", 3)) return em_cfg_route_get(req);
    if (!s_emj) s_emj = heap_caps_malloc(EM_JSON_CAP, MALLOC_CAP_SPIRAM);
    if (!s_emj) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
    if (wl == 8 && !strncmp(what, "hist.csv", 8)) return em_hist_csv(req, s_emj);
    int n = -1;
    if      (wl == 6 && !strncmp(what, "prices", 6))   n = em_prices(s_emj);
    else if (wl == 8 && !strncmp(what, "forecast", 8)) n = em_forecast(s_emj);
    else if (wl == 4 && !strncmp(what, "load", 4))     n = em_load(s_emj);
    else if (wl == 8 && !strncmp(what, "loadhist", 8)) n = em_loadhist(req, s_emj);
    else if (wl == 4 && !strncmp(what, "plan", 4))     n = em_plan_json(s_emj);
    else if (wl == 4 && !strncmp(what, "hist", 4))     n = em_hist_json(req, s_emj);
    else if (wl == 7 && !strncmp(what, "fronius", 7)) { em_mgr_want_fronius(); n = em_fronius(s_emj); }
    else if (wl == 5 && !strncmp(what, "bcost", 5))    n = bc_json(s_emj, EM_JSON_CAP, 0);
    else if (wl == 7 && !strncmp(what, "savings", 7))  n = em_savings_json(s_emj);
    else if (wl == 3 && !strncmp(what, "who", 3))      n = em_who(s_emj);
    if (n < 0) return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "unknown /api/em route");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, s_emj, n);
}

static esp_err_t em_post_handler(httpd_req_t *req)
{
    if (!web_auth_ok(req)) return ESP_OK;
    const char *what = req->uri + strlen("/api/em/");
    size_t wl = strcspn(what, "?");
    if (wl == 3 && !strncmp(what, "cfg", 3)) return em_cfg_route_post(req);
    httpd_resp_set_type(req, "application/json");
    char q[160] = "", v[16] = "", err[120] = "", okmsg[48] = "";
    httpd_req_get_url_query_str(req, q, sizeof(q));
    if (wl == 4 && !strncmp(what, "mode", 4)) {
        if (httpd_query_key_value(q, "m", v, sizeof(v)) != ESP_OK || v[0] < '0' || v[0] > '2' || v[1])
            snprintf(err, sizeof(err), "m=0 (aus), 1 (nur planen) oder 2 (Automatik)");
        else em_mgr_set_mode((uint8_t)(v[0] - '0'), err, sizeof(err));
    } else if (wl == 5 && !strncmp(what, "pause", 5)) {
        /* "No automatic charging until ...": min=1…1440, min=0 lifts it;
         * until_hour=0…23 instead: until the next hh:00 of the plant's clock,
         * worked out here (the browser's "tomorrow 6 o'clock" was cut at 24 h
         * and used the browser's time zone). */
        if (httpd_query_key_value(q, "until_hour", v, sizeof(v)) == ESP_OK) {
            char *end = v;
            long hh = strtol(v, &end, 10);
            if (end == v || *end || hh < 0 || hh > 23) {
                snprintf(err, sizeof(err), "until_hour=0…23");
            } else {
                int64_t until = em_mgr_next_hour((int)hh);
                esp_err_t e = until > 0 ? em_mgr_pause_to(until) : ESP_ERR_INVALID_STATE;
                if (e == ESP_ERR_INVALID_STATE) snprintf(err, sizeof(err), "Uhrzeit noch nicht gestellt");
                else if (e != ESP_OK)           snprintf(err, sizeof(err), "Pause bis %02ld:00 Uhr nicht möglich", hh);
                else {
                    char tx[24];
                    em_local_txt(until, tx, sizeof(tx));
                    snprintf(okmsg, sizeof(okmsg), "Pause bis %s", tx);
                }
            }
        } else {
            long mi = httpd_query_key_value(q, "min", v, sizeof(v)) == ESP_OK ? strtol(v, NULL, 10) : -1;
            esp_err_t e = (mi < 0 || mi > EM_PAUSE_MAX_MIN) ? ESP_ERR_INVALID_ARG : em_mgr_pause((uint32_t)mi);
            if (e == ESP_ERR_INVALID_STATE)  snprintf(err, sizeof(err), "Uhrzeit noch nicht gestellt");
            else if (e != ESP_OK)            snprintf(err, sizeof(err), "min=1…%d, min=0 hebt die Pause auf", EM_PAUSE_MAX_MIN);
        }
    } else if (wl == 4 && !strncmp(what, "deye", 4)) {
        /* The Deye's forced mode: cmd=charge|discharge&w=…&min=…&soc=…, cmd=stop. */
        char cmd[12] = "";
        httpd_query_key_value(q, "cmd", cmd, sizeof(cmd));
        if (!strcmp(cmd, "stop")) {
            deye_force_set(DEYE_FORCE_OFF, 0, 0, 0, 0);
        } else if (!strcmp(cmd, "charge") || !strcmp(cmd, "discharge")) {
            bool chg = cmd[0] == 'c';
            long w  = httpd_query_key_value(q, "w", v, sizeof(v)) == ESP_OK ? strtol(v, NULL, 10) : -1;
            long mi = httpd_query_key_value(q, "min", v, sizeof(v)) == ESP_OK ? strtol(v, NULL, 10) : 0;
            long sc = httpd_query_key_value(q, "soc", v, sizeof(v)) == ESP_OK ? strtol(v, NULL, 10) : (chg ? 100 : 20);
            esp_err_t e = (w < 0 || w > 65535 || mi < 0 || mi > 65535 || sc < 0 || sc > 255) ? ESP_ERR_INVALID_ARG
                        : deye_force_set(chg ? DEYE_FORCE_CHARGE : DEYE_FORCE_DISCHARGE,
                                         (uint16_t)w, (uint16_t)mi, (uint8_t)sc, (int64_t)time(NULL));
            if (e == ESP_ERR_INVALID_ARG)
                snprintf(err, sizeof(err), "w=%d…%d, min=1…%d, soc=10…100", DEYE_FORCE_MIN_W, DEYE_POWER_MAX, DEYE_FORCE_MAX_MIN);
            /* One code, one text per cause (F16): "no SoC" and "no bus"
             * shared ESP_ERR_NOT_FOUND, and "clock not set" shared
             * ESP_ERR_INVALID_STATE with "undo owed elsewhere". */
            else if (e != ESP_OK)                snprintf(err, sizeof(err), "%s", deye_ctrl_refusal_de(e));
        } else {
            snprintf(err, sizeof(err), "cmd=charge|discharge&w=…&min=…&soc=… oder cmd=stop");
        }
    } else if (wl == 3 && !strncmp(what, "thr", 3)) {
        /* "Charge below X ct": bat=deye|byd, on=0|1, ct (end price, may be
         * negative), w, soc. Missing values keep what is set. */
        char bt[8] = "deye";
        httpd_query_key_value(q, "bat", bt, sizeof(bt));
        int b = !strcmp(bt, "byd") ? EM_THR_BYD : EM_THR_DEYE;
        em_cfg_t *const c = &s_em_post_cfg;
        em_cfg_get(c);
        if (httpd_query_key_value(q, "on", v, sizeof(v)) == ESP_OK) c->thr_on[b] = v[0] == '1';
        if (httpd_query_key_value(q, "ct", v, sizeof(v)) == ESP_OK) {
            for (char *p = v; *p; p++) if (*p == ',') *p = '.';
            char *end;
            float x = strtof(v, &end);
            c->thr_ct[b] = (end != v && *end == '\0') ? x : NAN;     /* NAN: refused by em_cfg */
        }
        if (httpd_query_key_value(q, "w", v, sizeof(v)) == ESP_OK) {
            long w = strtol(v, NULL, 10);
            c->thr_w[b] = (w >= 0 && w <= 65535) ? (uint16_t)w : 0;
        }
        if (httpd_query_key_value(q, "soc", v, sizeof(v)) == ESP_OK) {
            long sc = strtol(v, NULL, 10);
            c->thr_soc[b] = (sc >= 0 && sc <= 255) ? (uint8_t)sc : 0;
        }
        if (b == EM_THR_BYD && c->thr_on[b] && !c->byd_ctrl)
            snprintf(err, sizeof(err), "Erst in den Einstellungen „BYD-Entladung sperren erlaubt“ setzen");
        else if (em_cfg_set(c, err, sizeof(err)) == ESP_OK)
            em_mgr_request("plan");
    } else if (wl == 4 && !strncmp(what, "lock", 4)) {
        /* The operator's battery locks: bat=deye|byd (missing: deye), on=1
         * (min=0 or missing: until lifted, else 1..1440 minutes), on=0 lifts. */
        char bt[8] = "deye";
        httpd_query_key_value(q, "bat", bt, sizeof(bt));
        bool byd = !strcmp(bt, "byd");
        bool on = httpd_query_key_value(q, "on", v, sizeof(v)) == ESP_OK && v[0] == '1';
        long mi = httpd_query_key_value(q, "min", v, sizeof(v)) == ESP_OK ? strtol(v, NULL, 10) : 0;
        em_cfg_t *const c = &s_em_post_cfg;
        em_cfg_get(c);
        esp_err_t e = (!byd && strcmp(bt, "deye")) || mi < 0 ? ESP_ERR_INVALID_ARG
                    : (byd && on && !c->byd_ctrl) ? ESP_ERR_NOT_ALLOWED
                    : bat_lock_set(byd ? BAT_BYD : BAT_DEYE, on, (uint32_t)mi, (int64_t)time(NULL));
        if (byd) em_mgr_want_fronius();
        if (e == ESP_ERR_INVALID_ARG)        snprintf(err, sizeof(err), "bat=deye|byd, min=0 (bis aufgehoben) oder 1…%d", BAT_LOCK_MAX_MIN);
        else if (e == ESP_ERR_NOT_ALLOWED)   snprintf(err, sizeof(err), "BYD-Steuerung ist in den Einstellungen nicht erlaubt");
        else if (e == ESP_ERR_INVALID_STATE) snprintf(err, sizeof(err), "Uhrzeit noch nicht gestellt");
        else if (e != ESP_OK)                snprintf(err, sizeof(err), "abgelehnt");
    } else if (wl == 7 && !strncmp(what, "refresh", 7)) {
        if (httpd_query_key_value(q, "what", v, sizeof(v)) != ESP_OK) snprintf(v, sizeof(v), "all");
        if (strcmp(v, "prices") && strcmp(v, "forecast") && strcmp(v, "plan") && strcmp(v, "all"))
            snprintf(err, sizeof(err), "what=prices, forecast, plan oder all");
        else em_mgr_request(v);
    } else if (wl == 7 && !strncmp(what, "fronius", 7)) {
        em_mgr_want_fronius();
        em_cfg_t *const c = &s_em_post_cfg;
        em_cfg_get(c);
        char cmd[16] = "";
        httpd_query_key_value(q, "cmd", cmd, sizeof(cmd));
        if (!strcmp(cmd, "discard") || !strcmp(cmd, "adopt")) {
            /* The operator's decision about an open restore that cannot go on
             * by itself (another inverter at the address, or the old one gone).
             * Also with the BYD control switched off: the record is there
             * either way. confirm=1 is the page's confirmation dialog; adopt
             * names the inverter the operator saw (sn = status dev_sn). */
            static EXT_RAM_BSS_ATTR fronius_storage_status_t ds;   /* httpd runs one handler at a time */
            fronius_storage_get(&ds);                              /* what is decided about, for the log */
            char sn[32] = "";
            httpd_query_key_value(q, "sn", sn, sizeof(sn));
            bool conf = httpd_query_key_value(q, "confirm", v, sizeof(v)) == ESP_OK && !strcmp(v, "1");
            bool adopt = cmd[0] == 'a';
            esp_err_t e = !conf ? ESP_ERR_INVALID_ARG
                        : adopt ? fronius_storage_restore_adopt(sn) : fronius_storage_restore_discard();
            if (!conf)
                snprintf(err, sizeof(err), "confirm=1 fehlt");
            else if (e == ESP_ERR_INVALID_STATE)
                snprintf(err, sizeof(err), "derzeit nicht möglich");
            else if (e == ESP_ERR_INVALID_ARG)
                snprintf(err, sizeof(err), "sn passt nicht zum Gerät, das jetzt antwortet");
            else if (e == ESP_ERR_TIMEOUT)
                snprintf(err, sizeof(err), "BYD-Steuerung beschäftigt – bitte erneut versuchen");
            else if (e != ESP_OK)
                snprintf(err, sizeof(err), "nicht gespeichert – nichts geändert");
            else if (adopt) {
                ctl_log("Bedienung", "Fronius %.31s: Ausgangswerte von Gerät %.31s auf Gerät %.31s übertragen",
                        ds.ip, ds.restore_sn[0] ? ds.restore_sn : "?", sn);
                snprintf(okmsg, sizeof(okmsg), "wird geschrieben (innerhalb 10 s)");
            } else {
                ctl_log("Bedienung", "Fronius %.31s: offene Rücknahme für Gerät %.31s verworfen, nichts geschrieben",
                        ds.ip, ds.restore_sn[0] ? ds.restore_sn : "(ohne Seriennummer)");
                snprintf(okmsg, sizeof(okmsg), "Rücknahme verworfen");
            }
        } else if (!c->byd_ctrl) {
            snprintf(err, sizeof(err), "BYD-Steuerung ist in den Einstellungen nicht erlaubt");
        } else if (!strcmp(cmd, "block")) {
            /* The operator's BYD lock (bat_lock); min as in /api/em/lock. */
            int on = httpd_query_key_value(q, "on", v, sizeof(v)) == ESP_OK && v[0] == '1';
            long mi = httpd_query_key_value(q, "min", v, sizeof(v)) == ESP_OK ? strtol(v, NULL, 10) : 0;
            if (mi < 0 || bat_lock_set(BAT_BYD, on, (uint32_t)mi, (int64_t)time(NULL)) != ESP_OK)
                snprintf(err, sizeof(err), "abgelehnt");
        } else if (!strcmp(cmd, "reserve")) {
            float pct = httpd_query_key_value(q, "pct", v, sizeof(v)) == ESP_OK ? strtof(v, NULL) : -1.0f;
            if (!(pct >= 0.0f && pct <= 100.0f)) snprintf(err, sizeof(err), "pct=0…100");
            else if (fronius_storage_set_reserve(pct) != ESP_OK) snprintf(err, sizeof(err), "Reserve nicht übernommen");
        } else if (!strcmp(cmd, "charge") || !strcmp(cmd, "discharge")) {
            /* Forced operation: w (W), min (minutes, 0/missing = 60), soc (%,
             * charge stops at >=, discharge at <=; default 100 / 20). */
            bool chg = cmd[0] == 'c';
            long w = httpd_query_key_value(q, "w", v, sizeof(v)) == ESP_OK ? strtol(v, NULL, 10) : -1;
            long mi = httpd_query_key_value(q, "min", v, sizeof(v)) == ESP_OK ? strtol(v, NULL, 10) : 0;
            float soc = httpd_query_key_value(q, "soc", v, sizeof(v)) == ESP_OK ? strtof(v, NULL)
                                                                                 : (chg ? 100.0f : 20.0f);
            int64_t now = (int64_t)time(NULL);
            if (now < 1700000000LL)
                snprintf(err, sizeof(err), "Uhrzeit noch nicht gestellt");
            else if (w < FRONIUS_FORCE_MIN_W || w > FRONIUS_FORCE_MAX_W)
                snprintf(err, sizeof(err), "w=%d…%d", FRONIUS_FORCE_MIN_W, FRONIUS_FORCE_MAX_W);
            else if (mi < 0 || mi > FRONIUS_FORCE_MAX_MIN)
                snprintf(err, sizeof(err), "min=1…%d", FRONIUS_FORCE_MAX_MIN);
            else if (!(soc >= 0.0f && soc <= 100.0f))
                snprintf(err, sizeof(err), "soc=0…100");
            else {
                esp_err_t fe = fronius_storage_force_start(chg ? FRONIUS_FORCE_CHARGE : FRONIUS_FORCE_DISCHARGE,
                                                           (uint16_t)w, (uint16_t)mi, soc, now, FRONIUS_SRC_WEB, NULL);
                if (fe == ESP_ERR_INVALID_STATE)
                    snprintf(err, sizeof(err), "Fronius ersetzt – erst Rücknahme am alten Gerät");
                else if (fe != ESP_OK)
                    snprintf(err, sizeof(err), "abgelehnt");
            }
        } else if (!strcmp(cmd, "set")) {
            /* The sliders of the Fronius card: reg=reserve|out|in, v in %. */
            char rg[12] = "";
            httpd_query_key_value(q, "reg", rg, sizeof(rg));
            float val = httpd_query_key_value(q, "v", v, sizeof(v)) == ESP_OK ? strtof(v, NULL) : NAN;
            int r = !strcmp(rg, "reserve") ? FRONIUS_REG_RESERVE : !strcmp(rg, "out") ? FRONIUS_REG_OUT
                  : !strcmp(rg, "in") ? FRONIUS_REG_IN : -1;
            bool as_base = false;
            esp_err_t e = r < 0 ? ESP_ERR_INVALID_ARG : fronius_storage_set((fronius_reg_t)r, val, &as_base);
            if (e == ESP_ERR_INVALID_ARG)
                snprintf(err, sizeof(err), "reg=reserve|out|in, v=0…100");
            else if (e != ESP_OK) {
                static EXT_RAM_BSS_ATTR fronius_storage_status_t fs;   /* httpd runs one handler at a time */
                fronius_storage_get(&fs);
                snprintf(err, sizeof(err), "nicht übernommen%s%.80s", fs.err[0] ? ": " : "", fs.err);
            } else if (as_base) {
                snprintf(okmsg, sizeof(okmsg), "gilt nach Ende der Sperre");
            }
        } else if (!strcmp(cmd, "stop")) {
            fronius_storage_force(FRONIUS_FORCE_OFF, 0, 0, 0, 0);
        } else {
            snprintf(err, sizeof(err), "cmd=block&on=0|1, cmd=charge|discharge&w=…&min=…&soc=…, cmd=stop "
                                       "oder cmd=reserve&pct=…");
        }
    } else if (wl == 5 && !strncmp(what, "bcost", 5)) {
        /* cmd=reset: both batteries start again at the feed-in tariff */
        char cmd[12] = "";
        httpd_query_key_value(q, "cmd", cmd, sizeof(cmd));
        if (!strcmp(cmd, "reset")) {
            bat_cost_reset();
            snprintf(okmsg, sizeof(okmsg), "beginnt neu (innerhalb 10 s)");
        } else if (!strcmp(cmd, "set")) {
            /* cmd=set&bat=deye|byd[&ct=<ct/kWh out>][&cost=<EUR, +/->] */
            char bs[8] = "", cs[16] = "", es[16] = "";
            httpd_query_key_value(q, "bat", bs, sizeof(bs));
            bool has_ct = httpd_query_key_value(q, "ct", cs, sizeof(cs)) == ESP_OK && cs[0];
            bool has_e  = httpd_query_key_value(q, "cost", es, sizeof(es)) == ESP_OK && es[0];
            int  bat    = !strcmp(bs, "deye") ? 0 : !strcmp(bs, "byd") ? 1 : -1;
            char *end1 = NULL, *end2 = NULL;
            float ct  = has_ct ? strtof(cs, &end1) : NAN;
            float eur = has_e ? strtof(es, &end2) : 0.0f;
            if (bat < 0 || (!has_ct && !has_e) || (has_ct && (!end1 || *end1)) || (has_e && (!end2 || *end2)))
                snprintf(err, sizeof(err), "cmd=set&bat=deye|byd&ct=…&cost=…");
            else if (!bat_cost_fix(bat, ct, eur))
                snprintf(err, sizeof(err), "abgelehnt: Akku noch ohne Preis, Wert unplausibel oder Korrektur l\xc3\xa4uft");
            else
                snprintf(okmsg, sizeof(okmsg), "wird innerhalb 10 s \xc3\xbc" "bernommen");
        } else {
            snprintf(err, sizeof(err), "cmd=reset oder cmd=set&bat=deye|byd&ct=…&cost=…");
        }
    } else {
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "unknown /api/em route");
    }
    if (err[0]) {
        char e[200];
        snprintf(e, sizeof(e), "{\"ok\":false,\"err\":\"%s\"}", err);
        return httpd_resp_sendstr(req, e);
    }
    if (okmsg[0]) {
        char e[120];
        snprintf(e, sizeof(e), "{\"ok\":true,\"msg\":\"%s\"}", okmsg);
        return httpd_resp_sendstr(req, e);
    }
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

/* ---------------- the Deye as a Fronius producer meter ----------------
 * Configuration and status for the "Fronius" tab of /deye (fronius_meter.h).
 * The meter lives on the TCP bridge's listener, so its port is the bridge's
 * and is only reported here, not set. */

static int frm_json(char *buf, size_t cap)
{
    mb_rtu_cfg_t c;
    modbus_rtu_get_cfg(&c);
    fronius_meter_status_t f;
    fronius_meter_get_status(&f);
    modbus_gw_status_t g;
    modbus_gw_get_status(&g);
    struct in_addr ip = { .s_addr = f.client_ip };
    char ipbuf[16] = "";
    if (f.client_ip) inet_ntoa_r(ip, ipbuf, sizeof(ipbuf));
    return snprintf(buf, cap,
        "{\"en\":%d,\"unit\":%u,\"sn\":%lu,\"snt\":\"%s\",\"port\":%u,\"gw\":%d,\"listening\":%d,"
        "\"fresh\":%d,\"req\":%u,\"ok\":%u,\"ex\":%u,\"silent\":%u,"
        "\"age\":%u,\"client\":\"%s\",\"p\":[%.0f,%.0f,%.0f],\"total\":%.0f,"
        "\"imp_kwh\":%.3f,\"exp_kwh\":%.3f}",
        c.frm_enabled ? 1 : 0, (unsigned)c.frm_unit, (unsigned long)c.frm_serial,
        c.frm_serial_txt, (unsigned)c.gw_port,
        c.gw_enabled ? 1 : 0, g.running ? 1 : 0, f.fresh ? 1 : 0,
        (unsigned)f.requests, (unsigned)f.answered, (unsigned)f.exceptions,
        (unsigned)f.silent, (unsigned)f.age_ms, ipbuf,
        f.p[0], f.p[1], f.p[2], f.p_total, f.import_kwh, f.export_kwh);
}

/* String query parameter; false if absent. */
static bool qparam_str(httpd_req_t *req, const char *key, char *out, size_t len)
{
    char q[160];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK) return false;
    return httpd_query_key_value(q, key, out, len) == ESP_OK;
}

/* GET /api/frm -> configuration + live status. */
static esp_err_t frm_handler(httpd_req_t *req)
{
    char buf[440];
    frm_json(buf, sizeof(buf));
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, buf);
}

/* POST /api/frm/set?en=0|1&unit=N&sn=<number>&snt=<7 chars>  (GET: deprecated)
 *   -> {"ok":true,"st":{...}} or {"ok":false,"err":".."}.
 * Every parameter optional; a missing one keeps its value. */
static esp_err_t frm_set_handler(httpd_req_t *req)
{
    if (!web_auth_ok(req)) return ESP_OK;
    static bool warned;
    get_deprecated(req, &warned, "/api/frm/set");
    mb_rtu_cfg_t c;
    modbus_rtu_get_cfg(&c);
    int en   = qparam_int(req, "en",   c.frm_enabled);
    int unit = qparam_int(req, "unit", c.frm_unit);

    httpd_resp_set_type(req, "application/json");
    const char *err = NULL;
    char v[24];
    if (qparam_str(req, "sn", v, sizeof(v))) {
        char *end = NULL;
        unsigned long long sn = strtoull(v, &end, 10);
        if (!v[0] || *end || sn < 1 || sn > 0xFFFFFFFFull) err = "Seriennummer: Zahl von 1 bis 4294967295";
        else c.frm_serial = (uint32_t)sn;
    }
    if (!err && qparam_str(req, "snt", v, sizeof(v))) {
        if (!frm_serial_txt_ok(v)) {
            err = "Seriennummer-Text: genau 7 Buchstaben oder Ziffern";
        } else {
            memset(c.frm_serial_txt, 0, sizeof(c.frm_serial_txt));
            memcpy(c.frm_serial_txt, v, FRM_SERIAL_TXT_LEN);
        }
    }
    if (err) {
        /* reported below */
    } else if (unit < 1 || unit > 247) {
        err = "Unit-ID 1 bis 247";
    } else {
        /* A unit id that a bridged bus answers under would take that device
         * off the bridge -- most likely the Deye itself. */
        for (int i = 0; i < MB_RTU_BUSES && c.gw_enabled; i++) {
            if (modbus_rtu_bus_can_gateway(i) && c.bus[i].slave_id == unit) {
                err = "Unit-ID ist die Slave-ID eines gebr\u00fcckten RS485-Busses";
                break;
            }
        }
    }
    if (err) {
        char e[120];
        snprintf(e, sizeof(e), "{\"ok\":false,\"err\":\"%s\"}", err);
        return httpd_resp_sendstr(req, e);
    }

    c.frm_enabled = en ? 1 : 0;
    c.frm_unit    = (uint8_t)unit;
    if (modbus_rtu_set_cfg(&c) != ESP_OK)
        return httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"Speichern fehlgeschlagen\"}");
    ESP_LOGI(TAG, "producer meter set via web: en=%d unit=%d serial %lu / %s",
             c.frm_enabled, unit, (unsigned long)c.frm_serial, c.frm_serial_txt);

    char buf[460];
    int o = snprintf(buf, sizeof(buf), "{\"ok\":true,\"st\":");
    o += frm_json(buf + o, sizeof(buf) - o - 2);
    snprintf(buf + o, sizeof(buf) - o, "}");
    return httpd_resp_sendstr(req, buf);
}

/* ---------------- the Deye bridge (Modbus-TCP -> RS485) ----------------
 * "Deye-Bridge" sub-card of the Modbus-TCP tab on /deye (modbus_gw.h). The
 * same fields as the "Mod RTU" tab on the display; the bus roles themselves
 * stay there, this page only picks which master buses are bridged. */

/* The ports the display's dropdown offers. The web form is held to the same
 * list: a port outside it would show as 502 on the display, and its next save
 * there would silently write 502 back. */
static const uint16_t GW_WEB_PORTS[] = { 502, 503, 1502, 5020 };

static int gw_json(char *buf, size_t cap)
{
    mb_rtu_cfg_t c;
    modbus_rtu_get_cfg(&c);
    modbus_gw_status_t g;
    modbus_gw_get_status(&g);
    int o = snprintf(buf, cap,
        "{\"en\":%d,\"port\":%u,\"tmo\":%u,\"mask\":%u,\"maxcl\":%u,"
        "\"listening\":%d,\"clients\":%u,\"ok\":%lu,\"err\":%lu,\"rej\":%lu,\"errno\":%ld,"
        "\"frm_en\":%d,\"frm_unit\":%u,\"bus\":[",
        c.gw_enabled ? 1 : 0, (unsigned)c.gw_port, (unsigned)c.gw_timeout_ms,
        (unsigned)c.gw_bus_mask, (unsigned)c.gw_max_clients,
        g.running ? 1 : 0, (unsigned)g.clients, (unsigned long)g.req_ok,
        (unsigned long)g.req_err, (unsigned long)g.conn_rej, (long)g.last_errno,
        c.frm_enabled ? 1 : 0, (unsigned)c.frm_unit);
    for (int i = 0; i < MB_RTU_BUSES && o < (int)cap; i++) {
        o += snprintf(buf + o, cap - o,
                      "%s{\"en\":%d,\"role\":%u,\"id\":%u,\"baud\":%lu,\"gw\":%d}",
                      i ? "," : "", c.bus[i].enabled ? 1 : 0, (unsigned)c.bus[i].role,
                      (unsigned)c.bus[i].slave_id, (unsigned long)c.bus[i].baud,
                      modbus_rtu_bus_can_gateway(i) ? 1 : 0);
    }
    if (o < (int)cap) o += snprintf(buf + o, cap - o, "]}");
    return o;
}

/* GET /api/gw -> configuration + live status of the bridge. */
static esp_err_t gw_handler(httpd_req_t *req)
{
    char buf[512];
    gw_json(buf, sizeof(buf));
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, buf);
}

/* POST /api/gw/set?en=0|1&port=N&mask=0..3&tmo=ms  (GET: deprecated)
 *   -> {"ok":true,"st":{...}} or {"ok":false,"err":".."}.
 * Every parameter optional; a missing one keeps its value. */
static esp_err_t gw_set_handler(httpd_req_t *req)
{
    if (!web_auth_ok(req)) return ESP_OK;
    static bool warned;
    get_deprecated(req, &warned, "/api/gw/set");
    mb_rtu_cfg_t c;
    modbus_rtu_get_cfg(&c);
    int en   = qparam_int(req, "en",   c.gw_enabled);
    int port = qparam_int(req, "port", c.gw_port);
    int mask = qparam_int(req, "mask", c.gw_bus_mask);
    int tmo  = qparam_int(req, "tmo",  c.gw_timeout_ms);

    httpd_resp_set_type(req, "application/json");
    const char *err = NULL;
    bool port_ok = false;
    for (size_t i = 0; i < sizeof(GW_WEB_PORTS) / sizeof(GW_WEB_PORTS[0]); i++)
        if (port == GW_WEB_PORTS[i]) port_ok = true;
    if (!port_ok) {
        err = "Port 502, 503, 1502 oder 5020";
    } else if (mask < 0 || mask >= (1 << MB_RTU_BUSES)) {
        err = "Busauswahl ungültig";
    } else if (tmo < 100 || tmo > 5000) {
        err = "Antwortzeit 100 bis 5000 ms";
    } else if (en && c.frm_enabled) {
        /* The Fronius simulator takes its unit id out before the bus routing,
         * so a bridged bus under the same id would simply vanish. Same rule as
         * frm_set_handler(), checked from this side. */
        for (int i = 0; i < MB_RTU_BUSES; i++) {
            if ((mask & (1 << i)) && c.bus[i].enabled && c.bus[i].role == MB_RTU_MASTER &&
                c.bus[i].slave_id == c.frm_unit) {
                err = "Slave-ID eines Busses ist die Unit-ID des Fronius-Simulators";
                break;
            }
        }
    }
    if (err) {
        char e[120];
        snprintf(e, sizeof(e), "{\"ok\":false,\"err\":\"%s\"}", err);
        return httpd_resp_sendstr(req, e);
    }

    c.gw_enabled    = en ? 1 : 0;
    c.gw_port       = (uint16_t)port;
    c.gw_bus_mask   = (uint8_t)mask;
    c.gw_timeout_ms = (uint16_t)tmo;
    if (modbus_rtu_set_cfg(&c) != ESP_OK)
        return httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"Speichern fehlgeschlagen\"}");
    ESP_LOGI(TAG, "bridge set via web: en=%d port=%d mask=%d tmo=%d", en ? 1 : 0, port, mask, tmo);

    char buf[540];
    int o = snprintf(buf, sizeof(buf), "{\"ok\":true,\"st\":");
    o += gw_json(buf + o, sizeof(buf) - o - 2);
    snprintf(buf + o, sizeof(buf) - o, "}");
    return httpd_resp_sendstr(req, buf);
}

/* GET /api/gw/test?unit=N&fc=3|4&reg=R&n=1..32
 * One read through EXACTLY the path a Modbus-TCP client takes after the MBAP
 * header is gone: same unit-id routing, same RS485 transaction slot, same
 * timeout. Only the TCP leg is skipped -- a loopback connection would cost a
 * socket from the 16-socket pool that is the bridge's real limit.
 *   -> {"ok":true,"bus":0,"ms":42,"regs":[...]}  or {"ok":false,"err":".."} */
#define GW_TEST_MAX_REGS 32

static esp_err_t gw_test_handler(httpd_req_t *req)
{
    if (!web_auth_ok(req)) return ESP_OK;
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    mb_rtu_cfg_t c;
    modbus_rtu_get_cfg(&c);
    int unit = qparam_int(req, "unit", 1);
    int fc   = qparam_int(req, "fc",   3);
    int reg  = qparam_int(req, "reg",  -1);
    int n    = qparam_int(req, "n",    1);

    char e[160];
    const char *err = NULL;
    int bus = -1;
    if (unit < 1 || unit > 247)                   err = "Unit-ID 1 bis 247";
    else if (fc != 3 && fc != 4)                  err = "nur Lesen: Funktion 3 oder 4";
    else if (reg < 0 || reg > 65535)              err = "Register 0 bis 65535";
    else if (n < 1 || n > GW_TEST_MAX_REGS)       err = "Anzahl 1 bis 32";
    else if (reg + n > 65536)                     err = "Bereich endet hinter Register 65535";
    else if (!c.gw_enabled)                       err = "Bridge ist aus";
    else if (c.frm_enabled && unit == c.frm_unit) err = "diese Unit-ID beantwortet der Fronius-Simulator";
    else if ((bus = modbus_rtu_gw_route((uint8_t)unit)) < 0)
        err = "kein gebrückter Bus für diese Unit-ID (Ausnahme 0x0A)";
    if (err) {
        snprintf(e, sizeof(e), "{\"ok\":false,\"err\":\"%s\"}", err);
        return httpd_resp_sendstr(req, e);
    }

    uint8_t rq[6] = { (uint8_t)unit, (uint8_t)fc, (uint8_t)(reg >> 8), (uint8_t)reg,
                      (uint8_t)(n >> 8), (uint8_t)n };
    uint8_t rs[3 + 2 * GW_TEST_MAX_REGS];
    int64_t t0 = esp_timer_get_time();
    int rc = modbus_rtu_txn(bus, rq, sizeof(rq), rs, sizeof(rs), c.gw_timeout_ms);
    int ms = (int)((esp_timer_get_time() - t0) / 1000);

    if (rc >= 3 && (rs[1] & 0x80)) {
        snprintf(e, sizeof(e), "{\"ok\":false,\"err\":\"Modbus-Ausnahme %u vom Gerät\",\"ms\":%d}",
                 (unsigned)rs[2], ms);
        return httpd_resp_sendstr(req, e);
    }
    if (rc < 3 || rs[1] != fc || rs[2] != 2 * n || rc < 3 + 2 * n) {
        snprintf(e, sizeof(e), "{\"ok\":false,\"err\":\"%s (rc %d)\",\"ms\":%d}",
                 rc < 0 ? "keine Antwort auf RS485 (Ausnahme 0x0B)" : "Antwort unvollständig",
                 rc, ms);
        return httpd_resp_sendstr(req, e);
    }
    char buf[96 + 7 * GW_TEST_MAX_REGS];
    int o = snprintf(buf, sizeof(buf), "{\"ok\":true,\"bus\":%d,\"ms\":%d,\"regs\":[", bus, ms);
    for (int i = 0; i < n; i++)
        o += snprintf(buf + o, sizeof(buf) - o, "%s%u", i ? "," : "",
                      (unsigned)((rs[3 + 2 * i] << 8) | rs[4 + 2 * i]));
    snprintf(buf + o, sizeof(buf) - o, "]}");
    return httpd_resp_sendstr(req, buf);
}

void deye_web_register(httpd_handle_t server)
{
    esp_register_freertos_idle_hook_for_cpu(idle0_hook, 0);
    httpd_uri_t page  = { .uri = "/deye",       .method = HTTP_GET, .handler = page_handler };
    httpd_uri_t rd    = { .uri = "/deye/read",  .method = HTTP_GET, .handler = read_handler };
    httpd_uri_t wr    = { .uri = "/deye/write", .method = HTTP_GET, .handler = write_handler };
    httpd_uri_t live  = { .uri = "/api/deye/live", .method = HTTP_GET, .handler = live_handler };
    httpd_register_uri_handler(server, &page);
    httpd_register_uri_handler(server, &rd);
    httpd_register_uri_handler(server, &wr);
    httpd_register_uri_handler(server, &live);
    httpd_uri_t nrm   = { .uri = "/api/deye/normal", .method = HTTP_GET, .handler = normal_handler };
    httpd_register_uri_handler(server, &nrm);
    httpd_uri_t nrmp  = { .uri = "/api/deye/normal", .method = HTTP_POST, .handler = normal_post_handler };
    httpd_register_uri_handler(server, &nrmp);
    httpd_uri_t effr  = { .uri = "/api/deye/eff/reset", .method = HTTP_POST, .handler = eff_reset_handler };
    httpd_register_uri_handler(server, &effr);
    httpd_uri_t cg    = { .uri = "/api/deye/eff/curve", .method = HTTP_GET,  .handler = curve_get_handler };
    httpd_uri_t cp    = { .uri = "/api/deye/eff/curve", .method = HTTP_POST, .handler = curve_post_handler };
    httpd_register_uri_handler(server, &cg);
    httpd_register_uri_handler(server, &cp);
    httpd_uri_t og    = { .uri = "/api/ui/order", .method = HTTP_GET,  .handler = order_get_handler };
    httpd_uri_t op    = { .uri = "/api/ui/order", .method = HTTP_POST, .handler = order_post_handler };
    httpd_register_uri_handler(server, &og);
    httpd_register_uri_handler(server, &op);
    httpd_uri_t eg    = { .uri = "/api/em/*", .method = HTTP_GET,  .handler = em_get_handler };
    httpd_uri_t ep    = { .uri = "/api/em/*", .method = HTTP_POST, .handler = em_post_handler };
    httpd_register_uri_handler(server, &eg);
    httpd_register_uri_handler(server, &ep);
    httpd_uri_t frm   = { .uri = "/api/frm",     .method = HTTP_GET, .handler = frm_handler };
    httpd_uri_t frms  = { .uri = "/api/frm/set", .method = HTTP_GET, .handler = frm_set_handler };
    httpd_register_uri_handler(server, &frm);
    httpd_register_uri_handler(server, &frms);
    httpd_uri_t gw    = { .uri = "/api/gw",      .method = HTTP_GET, .handler = gw_handler };
    httpd_uri_t gws   = { .uri = "/api/gw/set",  .method = HTTP_GET, .handler = gw_set_handler };
    httpd_uri_t gwt   = { .uri = "/api/gw/test", .method = HTTP_GET, .handler = gw_test_handler };
    httpd_register_uri_handler(server, &gw);
    httpd_register_uri_handler(server, &gws);
    httpd_register_uri_handler(server, &gwt);
    /* The same handlers for POST, parameters still in the query string: what
     * changes something belongs on POST (see get_deprecated). /api/gw/test
     * only reads and stays GET. */
    httpd_uri_t wr_p   = { .uri = "/deye/write",   .method = HTTP_POST, .handler = write_handler };
    httpd_uri_t frms_p = { .uri = "/api/frm/set",  .method = HTTP_POST, .handler = frm_set_handler };
    httpd_uri_t gws_p  = { .uri = "/api/gw/set",   .method = HTTP_POST, .handler = gw_set_handler };
    httpd_register_uri_handler(server, &wr_p);
    httpd_register_uri_handler(server, &frms_p);
    httpd_register_uri_handler(server, &gws_p);
    ESP_LOGI(TAG, "/deye routes registered");
}
