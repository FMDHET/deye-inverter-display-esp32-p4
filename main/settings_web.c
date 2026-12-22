#include "settings_web.h"

/* The device's settings over HTTP -- what the eight tabs of the on-screen
 * settings do, for the "Einstellungen" tab of /deye.
 *
 *   GET  /api/cfg            everything, one JSON document
 *   POST /api/cfg/<section>  JSON body, section = dev | rtu | mqtt | ntp |
 *                            disp | wg | wifi | nvs_erase
 *
 * nvs_erase is not a setting: it is the operator's explicit order to erase
 * the whole settings partition, accepted only while the store is in its
 * recovery state (nvs_store.h) and only with {"confirm":"ALLES LOESCHEN"}.
 *
 * Each section goes through the same setter the on-screen tab uses, so
 * clamping, NVS layout and "apply now" behave identically and stay in one
 * place. Secrets (MQTT password, WireGuard keys, WiFi passwords) are never
 * sent out: the document says only whether one is set, and a field that is
 * missing or empty in a POST leaves the stored one alone.
 * Not here on purpose: the web password. Standing at the device is the proof
 * that one may set it (wiki, Einstellungen -> System). */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "lwip/sockets.h"

#include "display.h"
#include "em_cfg.h"
#include "lvgl_port.h"
#include "modbus_rtu.h"
#include "modbus_tcp.h"
#include "mqtt_fwd.h"
#include "ntp_client.h"
#include "nvs_store.h"
#include "ui_flow.h"
#include "webauth.h"
#include "wg_client.h"
#include "wifi_mgr.h"

static const char *TAG = "settings_web";

#define BODY_MAX 2048

static esp_err_t send_json(httpd_req_t *req, cJSON *root)
{
    char *s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t e = httpd_resp_sendstr(req, s ? s : "{\"ok\":false,\"err\":\"out of memory\"}");
    free(s);
    return e;
}

static esp_err_t send_err(httpd_req_t *req, const char *msg)
{
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "ok", false);
    cJSON_AddStringToObject(r, "err", msg);
    return send_json(req, r);
}

static esp_err_t send_ok(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

/* ------------------- which device does the browser mean? -------------------
 * The page names a device by its position in the list. A second browser (or
 * the touch display) may have changed the list since the page loaded it:
 * with "Netz, Ost, West" on screen and "Netz" deleted elsewhere, "delete
 * position 1" would hit West instead of Ost -- and re-point the PV planes for
 * the wrong device. So GET hands out a fingerprint per entry ("key") and one
 * of the whole list ("dev_rev"); a POST that edits or deletes an existing
 * entry must return both, and is refused when either no longer matches. */
static uint32_t fnv_add(uint32_t h, const void *p, size_t n)
{
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 16777619u;
    return h;
}

/* Field by field (never the struct's padding), strings up to their NUL. */
static uint32_t dev_key(const mb_dev_cfg_t *d)
{
    uint32_t h = 2166136261u;
    h = fnv_add(h, d->ip, strnlen(d->ip, sizeof(d->ip)));
    h = fnv_add(h, "|", 1);
    h = fnv_add(h, d->name, strnlen(d->name, sizeof(d->name)));
    h = fnv_add(h, "|", 1);
    const uint16_t w[3] = { d->port, d->poll_ms, d->timeout_ms };
    const uint8_t  b[6] = { d->slave, d->mfr, d->role, d->enabled, d->invert, d->ctrl };
    h = fnv_add(h, w, sizeof(w));
    return fnv_add(h, b, sizeof(b));
}

static uint32_t dev_list_rev(const mb_dev_cfg_t *d, int n)
{
    uint32_t h = fnv_add(2166136261u, &n, sizeof(n));
    for (int i = 0; i < n; i++) {
        uint32_t k = dev_key(&d[i]);
        h = fnv_add(h, &k, sizeof(k));
    }
    return h;
}

static void hex8(uint32_t v, char out[9]) { snprintf(out, 9, "%08lx", (unsigned long)v); }

static bool s_post_stale;      /* the last post_dev() refused a stale list (single httpd task) */
static const char DEV_STALE_MSG[] =
    "Die Geräteliste wurde inzwischen geändert (anderer Browser oder Display) – bitte neu laden. Es wurde nichts geändert.";

/* ------------------------------ GET ----------------------------------- */

static void add_devices(cJSON *root)
{
    mb_dev_cfg_t *d = heap_caps_calloc(MB_MAX_DEVICES, sizeof(*d), MALLOC_CAP_SPIRAM);
    cJSON *arr = cJSON_AddArrayToObject(root, "dev");
    if (!d) return;
    int n = modbus_tcp_get_devices(d, MB_MAX_DEVICES);
    int act = mb_active_grid(d, n);
    for (int i = 0; i < n; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "idx", i);
        cJSON_AddStringToObject(o, "name", d[i].name);
        cJSON_AddStringToObject(o, "ip", d[i].ip);
        cJSON_AddNumberToObject(o, "port", d[i].port ? d[i].port : 502);
        cJSON_AddNumberToObject(o, "slave", d[i].slave);
        cJSON_AddNumberToObject(o, "mfr", d[i].mfr);
        cJSON_AddNumberToObject(o, "role", d[i].role);
        cJSON_AddNumberToObject(o, "en", d[i].enabled ? 1 : 0);
        cJSON_AddNumberToObject(o, "poll", d[i].poll_ms ? d[i].poll_ms : MB_DEFAULT_POLL_MS);
        cJSON_AddNumberToObject(o, "tmo", d[i].timeout_ms ? d[i].timeout_ms : MB_DEFAULT_TIMEOUT_MS);
        cJSON_AddNumberToObject(o, "inv", d[i].invert ? 1 : 0);
        cJSON_AddNumberToObject(o, "ctrl", i == act ? 1 : 0);
        char hx[9];
        hex8(dev_key(&d[i]), hx);
        cJSON_AddStringToObject(o, "key", hx);
        cJSON_AddItemToArray(arr, o);
    }
    char rv[9];
    hex8(dev_list_rev(d, n), rv);
    cJSON_AddStringToObject(root, "dev_rev", rv);
    free(d);

    cJSON *lim = cJSON_AddObjectToObject(root, "dev_lim");
    cJSON_AddNumberToObject(lim, "max", MB_MAX_DEVICES);
    cJSON_AddNumberToObject(lim, "poll_min", MB_MIN_POLL_MS);
    cJSON_AddNumberToObject(lim, "poll_max", MB_MAX_POLL_MS);
    cJSON_AddNumberToObject(lim, "poll_ctrl_max", MB_CRIT_MAX_POLL_MS);
    cJSON_AddNumberToObject(lim, "tmo_min", MB_MIN_TIMEOUT_MS);
    cJSON_AddNumberToObject(lim, "tmo_max", MB_MAX_TIMEOUT_MS);
    cJSON *m = cJSON_AddArrayToObject(root, "mfrs");
    for (int i = 0; i < MB_MFR_COUNT; i++) cJSON_AddItemToArray(m, cJSON_CreateString(modbus_tcp_mfr_name((uint8_t)i)));
    cJSON *r = cJSON_AddArrayToObject(root, "roles");
    for (int i = 0; i < MB_ROLE_COUNT; i++) cJSON_AddItemToArray(r, cJSON_CreateString(modbus_tcp_role_name((uint8_t)i)));
}

static esp_err_t get_handler(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    /* The store's recovery state: what is shown below is then defaults, not
     * the stored settings, and nothing can be saved (nvs_store.h). */
    cJSON *nv = cJSON_AddObjectToObject(root, "nvs");
    cJSON_AddBoolToObject(nv, "degraded", nvs_store_degraded());
    cJSON_AddStringToObject(nv, "reason", nvs_store_degraded_reason());
    add_devices(root);

    mb_rtu_cfg_t rc;
    modbus_rtu_get_cfg(&rc);
    cJSON *rtu = cJSON_AddObjectToObject(root, "rtu");
    cJSON *bus = cJSON_AddArrayToObject(rtu, "bus");
    for (int i = 0; i < MB_RTU_BUSES; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "en", rc.bus[i].enabled ? 1 : 0);
        cJSON_AddNumberToObject(o, "role", rc.bus[i].role);
        cJSON_AddNumberToObject(o, "id", rc.bus[i].slave_id);
        cJSON_AddNumberToObject(o, "baud", rc.bus[i].baud);
        cJSON_AddItemToArray(bus, o);
    }
    cJSON_AddNumberToObject(rtu, "hold", rc.slave_hold_s);   /* 0 = default, 255 = for ever */
    cJSON_AddNumberToObject(rtu, "hold_default", MB_SLAVE_HOLD_DEFAULT_S);

    mqtt_cfg_t mc;
    mqtt_fwd_get_cfg(&mc);
    mqtt_fwd_status_t ms;
    mqtt_fwd_get_status(&ms);
    cJSON *mq = cJSON_AddObjectToObject(root, "mqtt");
    cJSON_AddNumberToObject(mq, "en", mc.enabled ? 1 : 0);
    cJSON_AddStringToObject(mq, "host", mc.host);
    cJSON_AddNumberToObject(mq, "port", mc.port);
    cJSON_AddStringToObject(mq, "user", mc.user);
    cJSON_AddBoolToObject(mq, "pass_set", mc.pass[0] != '\0');
    cJSON_AddStringToObject(mq, "base", mc.base);
    cJSON_AddNumberToObject(mq, "retain", mc.retain ? 1 : 0);
    cJSON_AddNumberToObject(mq, "disc", mc.discovery ? 1 : 0);
    cJSON_AddNumberToObject(mq, "lwt", mc.lastwill ? 1 : 0);
    cJSON_AddNumberToObject(mq, "deny", mc.deny_ctrl ? 1 : 0);
    cJSON_AddBoolToObject(mq, "connected", ms.connected);

    ntp_cfg_t nc;
    ntp_get_cfg(&nc);
    cJSON *ntp = cJSON_AddObjectToObject(root, "ntp");
    cJSON_AddNumberToObject(ntp, "en", nc.enabled ? 1 : 0);
    cJSON_AddNumberToObject(ntp, "tz", nc.tz_idx);
    cJSON_AddStringToObject(ntp, "server", nc.server);
    cJSON *tz = cJSON_AddArrayToObject(ntp, "tzs");
    for (int i = 0; i < NTP_TZ_COUNT; i++) cJSON_AddItemToArray(tz, cJSON_CreateString(ntp_tz_name(i)));

    cJSON *dp = cJSON_AddObjectToObject(root, "disp");
    cJSON_AddNumberToObject(dp, "bright", nvs_store_get_brightness());
    cJSON_AddNumberToObject(dp, "bright_min", display_brightness_min());
    cJSON_AddNumberToObject(dp, "contrast", nvs_store_get_contrast());
    cJSON_AddNumberToObject(dp, "sleep", nvs_store_get_sleep_secs());
    cJSON_AddNumberToObject(dp, "orient", nvs_store_get_orientation());

    wg_cfg_t wc;
    wg_get_cfg(&wc);
    wg_status_t ws;
    wg_get_status(&ws);
    cJSON *wg = cJSON_AddObjectToObject(root, "wg");
    cJSON_AddNumberToObject(wg, "en", wc.enabled ? 1 : 0);
    cJSON_AddBoolToObject(wg, "priv_set", wc.private_key[0] != '\0');
    cJSON_AddStringToObject(wg, "pub", wc.public_key);
    cJSON_AddBoolToObject(wg, "psk_set", wc.preshared_key[0] != '\0');
    cJSON_AddStringToObject(wg, "addr", wc.address);
    cJSON_AddStringToObject(wg, "mask", wc.netmask);
    cJSON_AddStringToObject(wg, "endpoint", wc.endpoint);
    cJSON_AddNumberToObject(wg, "port", wc.port);
    cJSON_AddNumberToObject(wg, "keepalive", wc.keepalive);
    cJSON_AddBoolToObject(wg, "up", ws.up);

    wifi_mgr_status_t wst;
    wifi_mgr_get_status(&wst);
    cJSON *wf = cJSON_AddObjectToObject(root, "wifi");
    cJSON_AddStringToObject(wf, "ssid", wst.sta_ssid);
    cJSON_AddStringToObject(wf, "ip", wst.sta_ip);
    cJSON_AddNumberToObject(wf, "rssi", wst.rssi);
    cJSON_AddBoolToObject(wf, "connected", wst.state == WIFI_MGR_STA_CONNECTED);
    cJSON *sv = cJSON_AddArrayToObject(wf, "saved");
    wifi_cred_t *cr = heap_caps_calloc(WIFI_MGR_MAX_CREDS, sizeof(*cr), MALLOC_CAP_SPIRAM);
    if (cr) {
        int n = wifi_mgr_get_creds(cr, WIFI_MGR_MAX_CREDS);
        for (int i = 0; i < n; i++) cJSON_AddItemToArray(sv, cJSON_CreateString(cr[i].ssid));
        free(cr);
    }
    return send_json(req, root);
}

/* ------------------------------ POST ---------------------------------- */

static int jint(const cJSON *o, const char *k, int def)
{
    const cJSON *v = cJSON_GetObjectItem(o, k);
    if (cJSON_IsNumber(v)) return v->valueint;
    if (cJSON_IsBool(v))   return cJSON_IsTrue(v) ? 1 : 0;
    return def;
}

/* Copy a string field if present; false if it does not fit. */
static bool jstr(const cJSON *o, const char *k, char *dst, size_t cap)
{
    const cJSON *v = cJSON_GetObjectItem(o, k);
    if (!cJSON_IsString(v)) return true;                 /* absent: keep */
    if (strlen(v->valuestring) >= cap) return false;
    strcpy(dst, v->valuestring);
    return true;
}

/* A secret: absent or empty keeps the stored one; "-" clears it. */
static bool jsecret(const cJSON *o, const char *k, char *dst, size_t cap)
{
    const cJSON *v = cJSON_GetObjectItem(o, k);
    if (!cJSON_IsString(v) || v->valuestring[0] == '\0') return true;
    if (!strcmp(v->valuestring, "-")) { dst[0] = '\0'; return true; }
    if (strlen(v->valuestring) >= cap) return false;
    strcpy(dst, v->valuestring);
    return true;
}

static const char *post_dev(const cJSON *b)
{
    mb_dev_cfg_t *d = heap_caps_calloc(MB_MAX_DEVICES, sizeof(*d), MALLOC_CAP_SPIRAM);
    if (!d) return "kein Speicher";
    const char *err = NULL;
    int n = modbus_tcp_get_devices(d, MB_MAX_DEVICES);
    int idx = jint(b, "idx", -1);

    /* An existing entry is only touched when the caller proves it means the
     * one stored at that position now: "key" and "rev" as GET /api/cfg gave
     * them (see dev_key above). A new entry (idx < 0) needs neither. */
    s_post_stale = false;
    if (idx >= 0) {
        const cJSON *jk = cJSON_GetObjectItem(b, "key"), *jr = cJSON_GetObjectItem(b, "rev");
        char want_k[9] = "", want_r[9];
        if (idx < n) hex8(dev_key(&d[idx]), want_k);
        hex8(dev_list_rev(d, n), want_r);
        if (!cJSON_IsString(jk) || !cJSON_IsString(jr)) {
            free(d);
            return "idx braucht key und rev aus GET /api/cfg (Seite neu laden)";
        }
        if (idx >= n || strcasecmp(jk->valuestring, want_k) || strcasecmp(jr->valuestring, want_r)) {
            ESP_LOGW(TAG, "device %s refused: list changed since the page loaded it (idx %d of %d)",
                     jint(b, "del", 0) ? "delete" : "edit", idx, n);
            s_post_stale = true;
            free(d);
            return DEV_STALE_MSG;
        }
    }

    /* A deleted device moves the ones behind it up by one. The PV planes of
     * the energy manager name their meter by that position, so they are
     * re-pointed in the same step (em_cfg.h) -- first the planes, then the
     * list, and back again if the list cannot be saved. */
    int    removed = -1, planes = 0;
    int8_t old_meter[EM_MAX_PLANES];

    if (jint(b, "del", 0)) {
        if (idx < 0 || idx >= n) err = "Gerät gibt es nicht";
        else {
            for (int i = idx; i < n - 1; i++) d[i] = d[i + 1];
            n--;
            removed = idx;
        }
    } else {
        if (idx >= n) err = "Gerät gibt es nicht";
        else if (idx < 0 && n >= MB_MAX_DEVICES) err = "Geräteliste ist voll";
        if (!err) {
            /* Editing starts from the stored entry, so a field this request
             * does not carry (or one added later) survives. */
            mb_dev_cfg_t c;
            if (idx >= 0) c = d[idx];
            else {
                memset(&c, 0, sizeof(c));
                c.port = 502; c.slave = 1; c.enabled = 1;
            }
            struct in_addr a;
            if (!jstr(b, "name", c.name, sizeof(c.name))) err = "Name zu lang (23 Zeichen)";
            else if (!jstr(b, "ip", c.ip, sizeof(c.ip)) || inet_pton(AF_INET, c.ip, &a) != 1)
                err = "IP-Adresse ungültig";
            int port = jint(b, "port", c.port ? c.port : 502);
            int slave = jint(b, "slave", c.slave);
            int mfr = jint(b, "mfr", c.mfr), role = jint(b, "role", c.role);
            int poll = jint(b, "poll", c.poll_ms), tmo = jint(b, "tmo", c.timeout_ms);
            if (!err && (port < 1 || port > 65535)) err = "Port 1…65535";
            if (!err && (slave < 1 || slave > 247)) err = "Slave-ID 1…247";
            if (!err && (mfr < 0 || mfr >= MB_MFR_COUNT)) err = "Hersteller unbekannt";
            if (!err && (role < 0 || role >= MB_ROLE_COUNT)) err = "Geräte-Typ unbekannt";
            /* Both together: not every driver delivers every type. */
            if (!err && !mb_mfr_role_ok((uint8_t)mfr, (uint8_t)role))
                err = mfr == MB_MFR_DEYE   ? "Ein Deye kann nur Wechselrichter oder Batterie sein, kein Zähler"
                    : mfr == MB_MFR_ELTAKO ? "Ein Eltako ist ein Zähler, kein Wechselrichter und keine Batterie"
                                           : "Fronius: nicht als Zähler vor dem Deye-WR";
            if (!err && poll && (poll < MB_MIN_POLL_MS || poll > MB_MAX_POLL_MS)) err = "Poll 200…60000 ms";
            if (!err && tmo && (tmo < MB_MIN_TIMEOUT_MS || tmo > MB_MAX_TIMEOUT_MS)) err = "Timeout 100…10000 ms";
            if (!err) {
                c.port = (uint16_t)port; c.slave = (uint8_t)slave;
                c.mfr = (uint8_t)mfr; c.role = (uint8_t)role;
                c.poll_ms = (uint16_t)poll; c.timeout_ms = (uint16_t)tmo;
                if (is_ctrl_role(c.role) && c.poll_ms > MB_CRIT_MAX_POLL_MS) c.poll_ms = MB_CRIT_MAX_POLL_MS;
                c.enabled = jint(b, "en", c.enabled) ? 1 : 0;
                c.invert  = jint(b, "inv", c.invert) ? 1 : 0;
                /* One grid meter steers: taking it here takes it from the rest. */
                int was_act = idx >= 0 && idx == mb_active_grid(d, n);
                int ctrl = jint(b, "ctrl", was_act);
                c.ctrl = (c.role == MB_ROLE_GRID && ctrl) ? 1 : 0;
                if (c.ctrl) for (int i = 0; i < n; i++) d[i].ctrl = 0;
                if (idx >= 0) d[idx] = c; else d[n++] = c;
            }
        }
    }
    if (!err && removed >= 0) {
        planes = em_cfg_dev_removed(removed, old_meter);
        if (planes < 0) err = "PV-Felder konnten nicht umgestellt werden, nichts gelöscht";
    }
    if (!err && modbus_tcp_set_devices(d, n) != ESP_OK) {
        err = "Speichern fehlgeschlagen";
        if (planes > 0) em_cfg_restore_meters(old_meter);
    }
    if (!err) ESP_LOGW(TAG, "device list changed via web (%d devices, %d PV plane refs moved)",
                       n, planes);
    free(d);
    return err;
}

static const char *post_rtu(const cJSON *b)
{
    mb_rtu_cfg_t c;
    modbus_rtu_get_cfg(&c);
    const cJSON *bus = cJSON_GetObjectItem(b, "bus");
    for (int i = 0; i < MB_RTU_BUSES && cJSON_IsArray(bus); i++) {
        const cJSON *o = cJSON_GetArrayItem(bus, i);
        if (!cJSON_IsObject(o)) continue;
        int role = jint(o, "role", c.bus[i].role), id = jint(o, "id", c.bus[i].slave_id);
        int baud = jint(o, "baud", (int)c.bus[i].baud);
        if (role < 0 || role >= MB_RTU_ROLE_COUNT) return "Rolle unbekannt";
        if (id < 1 || id > 247) return "Slave-ID 1…247";
        if (baud != 4800 && baud != 9600 && baud != 19200 && baud != 38400) return "Baud 4800/9600/19200/38400";
        c.bus[i].enabled  = jint(o, "en", c.bus[i].enabled) ? 1 : 0;
        c.bus[i].role     = (uint8_t)role;
        c.bus[i].slave_id = (uint8_t)id;
        c.bus[i].baud     = (uint32_t)baud;
    }
    int hold = jint(b, "hold", c.slave_hold_s);
    if (hold < 0 || hold > 255) return "Überbrückung 0…255";
    c.slave_hold_s = (uint8_t)hold;
    esp_err_t se = modbus_rtu_set_cfg(&c);
    if (se == ESP_ERR_INVALID_STATE)
        return "Steuerbus, Adresse und Baudrate sind gesperrt: Deye-Zwangsbetrieb aktiv oder Rücknahme offen";
    if (se != ESP_OK) return "Speichern fehlgeschlagen";
    ESP_LOGW(TAG, "Modbus-RTU settings changed via web");
    return NULL;
}

static const char *post_mqtt(const cJSON *b)
{
    mqtt_cfg_t c;
    mqtt_fwd_get_cfg(&c);
    if (!jstr(b, "host", c.host, sizeof(c.host))) return "Broker zu lang";
    if (!jstr(b, "user", c.user, sizeof(c.user))) return "Benutzer zu lang";
    if (!jsecret(b, "pass", c.pass, sizeof(c.pass))) return "Passwort zu lang";
    if (!jstr(b, "base", c.base, sizeof(c.base))) return "Basis-Topic zu lang";
    for (const char *p = c.base; *p; p++)
        if (*p == '#' || *p == '+' || *p == ' ' || *p == '"' || *p == '\\' || (unsigned char)*p < 0x20)
            return "Basis-Topic: keine Leerzeichen, #, + oder Anführungszeichen";
    int port = jint(b, "port", c.port);
    if (port < 1 || port > 65535) return "Port 1…65535";
    c.port      = (uint16_t)port;
    c.enabled   = jint(b, "en", c.enabled) ? 1 : 0;
    c.retain    = jint(b, "retain", c.retain) ? 1 : 0;
    c.discovery = jint(b, "disc", c.discovery) ? 1 : 0;
    c.lastwill  = jint(b, "lwt", c.lastwill) ? 1 : 0;
    c.deny_ctrl = jint(b, "deny", c.deny_ctrl) ? 1 : 0;
    if (mqtt_fwd_set_cfg(&c) != ESP_OK) return "Speichern fehlgeschlagen";
    ESP_LOGW(TAG, "MQTT settings changed via web");
    return NULL;
}

static const char *post_ntp(const cJSON *b)
{
    ntp_cfg_t c;
    ntp_get_cfg(&c);
    if (!jstr(b, "server", c.server, sizeof(c.server))) return "Server zu lang";
    int tz = jint(b, "tz", c.tz_idx);
    if (tz < 0 || tz >= NTP_TZ_COUNT) return "Zeitzone unbekannt";
    c.tz_idx  = (uint8_t)tz;
    c.enabled = jint(b, "en", c.enabled) ? 1 : 0;
    if (ntp_set_cfg(&c) != ESP_OK) return "Speichern fehlgeschlagen";
    ESP_LOGW(TAG, "time settings changed via web");
    return NULL;
}

static const char *post_disp(const cJSON *b)
{
    const cJSON *v;
    if (cJSON_IsNumber(v = cJSON_GetObjectItem(b, "bright"))) {
        int x = v->valueint;
        if (x < 0 || x > 100) return "Helligkeit 0…100";
        display_set_brightness((uint8_t)x);
        nvs_store_set_brightness((uint8_t)x);
    }
    if (cJSON_IsNumber(v = cJSON_GetObjectItem(b, "contrast"))) {
        int x = v->valueint;
        if (x < 0 || x > 100) return "Kontrast 0…100";
        if (!app_lvgl_lock(1000)) return "Anzeige beschäftigt, bitte noch einmal";
        ui_flow_set_contrast((uint8_t)x);
        app_lvgl_unlock();
        nvs_store_set_contrast((uint8_t)x);
    }
    if (cJSON_IsNumber(v = cJSON_GetObjectItem(b, "sleep"))) {
        int x = v->valueint;
        if (x != 0 && x != 30 && x != 60 && x != 120 && x != 300 && x != 600) return "Standby: 0/30/60/120/300/600 s";
        nvs_store_set_sleep_secs((uint16_t)x);
        if (!app_lvgl_lock(1000)) return "Anzeige beschäftigt, bitte noch einmal";
        ui_flow_set_sleep_timeout((uint32_t)x);
        app_lvgl_unlock();
    }
    if (cJSON_IsNumber(v = cJSON_GetObjectItem(b, "orient"))) {
        int x = v->valueint;
        if (x != 0 && x != 180) return "Ausrichtung 0 oder 180";
        if (x != nvs_store_get_orientation()) {
            if (!app_lvgl_lock(1000)) return "Anzeige beschäftigt, bitte noch einmal";
            app_lvgl_apply_orientation((uint8_t)x);
            app_lvgl_unlock();
            nvs_store_set_orientation((uint8_t)x);
        }
    }
    return NULL;
}

static const char *post_wg(const cJSON *b)
{
    wg_cfg_t c;
    wg_get_cfg(&c);
    if (!jsecret(b, "priv", c.private_key, sizeof(c.private_key))) return "Privater Schlüssel zu lang";
    if (!jstr(b, "pub", c.public_key, sizeof(c.public_key))) return "Öffentlicher Schlüssel zu lang";
    if (!jsecret(b, "psk", c.preshared_key, sizeof(c.preshared_key))) return "Preshared Key zu lang";
    if (!jstr(b, "addr", c.address, sizeof(c.address))) return "Adresse zu lang";
    if (!jstr(b, "mask", c.netmask, sizeof(c.netmask))) return "Netzmaske zu lang";
    if (!jstr(b, "endpoint", c.endpoint, sizeof(c.endpoint))) return "Gegenstelle zu lang";
    struct in_addr a;
    if (c.address[0] && inet_pton(AF_INET, c.address, &a) != 1) return "Tunnel-Adresse ungültig";
    if (c.netmask[0] && inet_pton(AF_INET, c.netmask, &a) != 1) return "Netzmaske ungültig";
    int port = jint(b, "port", c.port), ka = jint(b, "keepalive", c.keepalive);
    if (port < 1 || port > 65535) return "Port 1…65535";
    if (ka < 0 || ka > 65535) return "Keepalive 0…65535 s";
    c.port = (uint16_t)port; c.keepalive = (uint16_t)ka;
    c.enabled = jint(b, "en", c.enabled) ? 1 : 0;
    if (c.enabled && (!c.private_key[0] || !c.public_key[0] || !c.address[0] || !c.endpoint[0]))
        return "Zum Einschalten fehlen Schlüssel, Adresse oder Gegenstelle";
    if (wg_set_cfg(&c) != ESP_OK) return "Speichern fehlgeschlagen";
    ESP_LOGW(TAG, "WireGuard settings changed via web");
    return NULL;
}

/* {"add":{"ssid","psk"}} saves a network and connects to it,
 * {"connect":"ssid"} switches to a saved one, {"del":"ssid"} forgets one.
 * The network the device is on right now cannot be forgotten from here:
 * that request would be the last one to arrive. */
static const char *post_wifi(const cJSON *b)
{
    const cJSON *v;
    if (cJSON_IsObject(v = cJSON_GetObjectItem(b, "add"))) {
        char ssid[33] = "", psk[65] = "";
        if (!jstr(v, "ssid", ssid, sizeof(ssid)) || !ssid[0]) return "SSID fehlt oder zu lang";
        if (!jstr(v, "psk", psk, sizeof(psk))) return "Passwort zu lang";
        if (psk[0] && strlen(psk) < 8) return "Passwort: mindestens 8 Zeichen";
        ESP_LOGW(TAG, "WiFi '%s' added via web -- connecting", ssid);
        /* The connect attempt runs in every case; the answer says whether
         * the network will still be known after a restart. */
        esp_err_t e = wifi_mgr_set_sta(ssid, psk);
        if (e == ESP_OK) return NULL;
        if (e == ESP_ERR_NO_MEM)
            return "Liste voll: Verbindung wird versucht, das Netz ist aber NICHT gespeichert";
        return "Speichern fehlgeschlagen: Verbindung wird versucht, das Netz ist aber NICHT gespeichert";
    }
    if (cJSON_IsString(v = cJSON_GetObjectItem(b, "connect"))) {
        ESP_LOGW(TAG, "WiFi switch to '%s' via web", v->valuestring);
        return wifi_mgr_connect_saved(v->valuestring) == ESP_OK ? NULL : "Netz ist nicht gespeichert";
    }
    if (cJSON_IsString(v = cJSON_GetObjectItem(b, "del"))) {
        char cur[33];
        wifi_mgr_get_active_ssid(cur, sizeof(cur));
        if (!strcmp(cur, v->valuestring)) return "Das ist das Netz, über das du gerade verbunden bist";
        ESP_LOGW(TAG, "WiFi '%s' forgotten via web", v->valuestring);
        esp_err_t e = wifi_mgr_remove_cred(v->valuestring);
        if (e == ESP_OK) return NULL;
        if (e == ESP_ERR_NOT_FOUND) return "Netz ist nicht gespeichert";
        /* Not erased in flash = still saved, and it says so: it would be
         * back after the next restart otherwise. */
        return "L\xc3\xb6schen fehlgeschlagen (Speicherfehler): das Netz ist weiterhin gespeichert";
    }
    return "add, connect oder del erwartet";
}

/* {"confirm":"ALLES LOESCHEN"} -- the way out of the store's recovery state.
 * What goes: every setting, the WiFi networks and all passwords, and the
 * records this device needs to undo its own interventions (Deye forced mode
 * and its target, the Fronius values to put back). The inverters are not
 * touched by this. No restart from here; the page offers it. */
#define NVS_ERASE_CONFIRM "ALLES LOESCHEN"
static const char *post_nvs_erase(const cJSON *b)
{
    if (!nvs_store_degraded())
        return "Der Einstellungsspeicher ist in Ordnung -- hier wird nur im "
               "Wiederherstellungszustand gel\xc3\xb6scht";
    char c[24] = "";
    if (!jstr(b, "confirm", c, sizeof(c)) || strcmp(c, NVS_ERASE_CONFIRM) != 0)
        return "Best\xc3\xa4tigung fehlt: confirm muss \"" NVS_ERASE_CONFIRM "\" sein. Gel\xc3\xb6scht werden "
               "alle Einstellungen, WLAN und Passw\xc3\xb6rter sowie die R\xc3\xbc""cknahmedaten "
               "f\xc3\xbcr Deye und Fronius";
    ESP_LOGW(TAG, "NVS erase ordered via web");
    if (nvs_store_erase_all() != ESP_OK) return "L\xc3\xb6schen fehlgeschlagen -- Speicher unver\xc3\xa4ndert unbrauchbar";
    return NULL;
}

static esp_err_t post_handler(httpd_req_t *req)
{
    if (!web_auth_ok(req)) return ESP_OK;
    const char *sec = strrchr(req->uri, '/');
    sec = sec ? sec + 1 : "";
    if (req->content_len <= 0 || req->content_len > BODY_MAX) return send_err(req, "Anfrage leer oder zu groß");
    char *body = heap_caps_malloc(req->content_len + 1, MALLOC_CAP_SPIRAM);
    if (!body) return send_err(req, "kein Speicher");
    int got = 0;
    while (got < (int)req->content_len) {
        int n = httpd_req_recv(req, body + got, req->content_len - got);
        if (n <= 0) { free(body); return send_err(req, "Anfrage unvollständig"); }
        got += n;
    }
    body[got] = '\0';
    cJSON *b = cJSON_Parse(body);
    free(body);
    if (!cJSON_IsObject(b)) { cJSON_Delete(b); return send_err(req, "kein JSON"); }

    const char *err;
    s_post_stale = false;
    if      (!strncmp(sec, "dev", 3))  err = post_dev(b);
    else if (!strncmp(sec, "rtu", 3))  err = post_rtu(b);
    else if (!strncmp(sec, "mqtt", 4)) err = post_mqtt(b);
    else if (!strncmp(sec, "ntp", 3))  err = post_ntp(b);
    else if (!strncmp(sec, "disp", 4)) err = post_disp(b);
    else if (!strncmp(sec, "wg", 2))   err = post_wg(b);
    else if (!strncmp(sec, "wifi", 4)) err = post_wifi(b);
    else if (!strcmp(sec, "nvs_erase")) err = post_nvs_erase(b);
    else                               err = "Bereich unbekannt";
    cJSON_Delete(b);
    if (err && s_post_stale) {         /* tells the page to reload its list */
        cJSON *r = cJSON_CreateObject();
        cJSON_AddBoolToObject(r, "ok", false);
        cJSON_AddBoolToObject(r, "stale", true);
        cJSON_AddStringToObject(r, "err", err);
        return send_json(req, r);
    }
    return err ? send_err(req, err) : send_ok(req);
}

void settings_web_register(httpd_handle_t server)
{
    httpd_uri_t get  = { .uri = "/api/cfg",   .method = HTTP_GET,  .handler = get_handler };
    httpd_uri_t post = { .uri = "/api/cfg/*", .method = HTTP_POST, .handler = post_handler };
    httpd_register_uri_handler(server, &get);
    httpd_register_uri_handler(server, &post);
    ESP_LOGI(TAG, "/api/cfg routes registered");
}
