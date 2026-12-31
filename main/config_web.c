#include "config_web.h"
#include "config_doc.h"
#include "webauth.h"
#include "nvs_store.h"
#include "wifi_mgr.h"
#include "modbus_tcp.h"
#include "modbus_rtu.h"
#include "mqtt_fwd.h"
#include "ntp_client.h"
#include "wg_client.h"
#include "em_cfg.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *TAG = "config_web";

/* Every settings blob NVS holds, with the size the owning module expects. The
 * blobs go out as base64 of the RAW bytes instead of field-by-field JSON: it
 * round-trips exactly, cannot half-apply, and needs no second schema that would
 * then have to be kept in step with the structs. This is a backup file, not a
 * config format meant for hand-editing -- the scalars are readable, the blobs
 * are not, and that is the trade. The document itself (escaping, validation,
 * the two import passes) is config_doc.c, which runs in the host tests. */

/* The device list is the one blob whose record layout has grown: a backup from
 * an older firmware carries shorter records, which written through as-is would
 * be read back misaligned. Bring it to the current layout (new fields zero). */
static size_t fix_mb_devices(uint8_t *raw, size_t len, size_t cap)
{
    mb_dev_cfg_t devs[MB_MAX_DEVICES];
    int n = modbus_tcp_cfg_decode(raw, len, devs, MB_MAX_DEVICES);
    if (n <= 0) return 0;
    size_t out = (size_t)n * sizeof(mb_dev_cfg_t);
    if (out > cap) return 0;
    memcpy(raw, devs, out);
    return out;
}

/* The energy manager record of before the feed-in fields (V1), before the
 * six-day horizon (V2), before the price thresholds (V3) or before the battery
 * prices (V4). Those fields have "not set" as their zero (V2: the v2 byte, see
 * em_cfg.h), so padding is exact and em_cfg fills in the defaults when it loads
 * the record. Any other length is left alone and fails the size check. */
static size_t fix_em_cfg(uint8_t *raw, size_t len, size_t cap)
{
    if ((len == EM_CFG_SIZE_V1 || len == EM_CFG_SIZE_V2 || len == EM_CFG_SIZE_V3 ||
         len == EM_CFG_SIZE_V4 || len == EM_CFG_SIZE_V5 || len == EM_CFG_SIZE_V6 || len == EM_CFG_SIZE_V7) && len < sizeof(em_cfg_t) && sizeof(em_cfg_t) <= cap) {
        memset(raw + len, 0, sizeof(em_cfg_t) - len);
        return sizeof(em_cfg_t);
    }
    return len;
}

/* The RTU configuration names the inverter every Deye write goes to. While a
 * forced mode is in force or its return to Normal is still owed, a backup
 * with another control bus or slave id must not be restored over it: after
 * the restart "Normal" would go to a different device (the same rule as in
 * modbus_rtu_set_cfg, which an import bypasses by writing the blob itself).
 * The area is then reported as failed; everything else is applied. A record
 * that leaves the control target alone is written as usual.
 *
 * Written to NVS only: the running configuration stays until the restart the
 * answer asks for. The own Deye Normal profile of the same file is judged
 * AFTER this, against the control target this record then names in NVS --
 * not against the running one (config_doc.c: nprof_restore). */
static esp_err_t import_set_mb_rtu(const void *buf, size_t len)
{
    mb_rtu_cfg_t c;
    memset(&c, 0, sizeof(c));
    memcpy(&c, buf, len < sizeof(c) ? len : sizeof(c));
    esp_err_t e = modbus_rtu_cfg_check(&c);
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "import: mb_rtu not written -- it would move the Deye control "
                      "target while a forced mode is in force or Normal is owed");
        return e;
    }
    return nvs_store_set_mb_rtu(buf, len);
}

/* The same question BEFORE the first write of an import (cfg_blob_t.precheck):
 * a conflict that is known now refuses the whole file. Without it the import
 * found out at the RTU record's turn -- by then the device list and the WiFi
 * list of the backup were already stored, next to an RTU configuration that
 * was not. import_set_mb_rtu() above stays as it is for the case that a
 * forced mode begins between the check and the write. */
static const char *precheck_mb_rtu(const uint8_t *raw, size_t len)
{
    mb_rtu_cfg_t c;
    memset(&c, 0, sizeof(c));
    memcpy(&c, raw, len < sizeof(c) ? len : sizeof(c));
    if (modbus_rtu_cfg_check(&c) == ESP_OK) return NULL;
    return "wuerde Steuerbus oder Adresse des Deye aendern, waehrend ein Zwangsbetrieb "
           "laeuft oder seine Ruecknahme offen ist -- erst beenden, dann importieren";
}

static const cfg_blob_t BLOBS[] = {
    { "mb_devices", 0, MB_MAX_DEVICES * sizeof(mb_dev_cfg_t), NULL, NULL,
      nvs_store_get_mb_devices, nvs_store_set_mb_devices, fix_mb_devices, NULL },
    { "wifi_list",  0, WIFI_MGR_MAX_CREDS * sizeof(wifi_cred_t), NULL, NULL,
      nvs_store_get_wifi_list, nvs_store_set_wifi_list, NULL, NULL },
    { "mb_rtu",   sizeof(mb_rtu_cfg_t),   sizeof(mb_rtu_cfg_t),
      nvs_store_get_mb_rtu,   import_set_mb_rtu,      NULL, NULL, NULL, precheck_mb_rtu },
    { "mb_manip", sizeof(mb_manip_cfg_t), sizeof(mb_manip_cfg_t),
      nvs_store_get_mb_manip, nvs_store_set_mb_manip, NULL, NULL, NULL, NULL },
    { "mqtt",     sizeof(mqtt_cfg_t),     sizeof(mqtt_cfg_t),
      nvs_store_get_mqtt,     nvs_store_set_mqtt,     NULL, NULL, NULL, NULL },
    { "ntp",      sizeof(ntp_cfg_t),      sizeof(ntp_cfg_t),
      nvs_store_get_ntp,      nvs_store_set_ntp,      NULL, NULL, NULL, NULL },
    { "wg",       sizeof(wg_cfg_t),       sizeof(wg_cfg_t),
      nvs_store_get_wg,       nvs_store_set_wg,       NULL, NULL, NULL, NULL },
    { "em",       sizeof(em_cfg_t),       sizeof(em_cfg_t),
      nvs_store_get_em_cfg,   nvs_store_set_em_cfg,   NULL, NULL, fix_em_cfg, NULL },
};
#define N_BLOBS (sizeof(BLOBS) / sizeof(BLOBS[0]))

/* The one scratch buffer every blob passes through, both directions. It must
 * hold the LARGEST cap in the table -- that is the WiFi list (10 x 98 = 980 B),
 * not the device list it used to be sized after (8 x 66 + 64 = 592 B). With the
 * old size every export zeroed ~390 B past the end of the buffer
 * (memset(raw, 0, b->cap) for wifi_list) and corrupted the PSRAM heap: the
 * TLSF assert in the httpd task on 2026-10-18 right after four exports, and
 * very likely the unexplained one of 2026-09-11 as well. */
static size_t blob_cap_max(void)
{
    size_t m = 0;
    for (size_t i = 0; i < N_BLOBS; i++) if (BLOBS[i].cap > m) m = BLOBS[i].cap;
    return m;
}

/* --------------------------------- GET --------------------------------- */

static esp_err_t export_handler(httpd_req_t *req)
{
    if (!web_auth_ok(req)) return ESP_OK;    /* contains every secret -- gated */

    char *doc = heap_caps_malloc(CFG_DOC_CAP, MALLOC_CAP_SPIRAM);
    uint8_t *raw = heap_caps_malloc(blob_cap_max(), MALLOC_CAP_SPIRAM);
    char *b64 = heap_caps_malloc(CFG_DOC_B64_CAP, MALLOC_CAP_SPIRAM);
    if (!doc || !raw || !b64) {
        free(doc); free(raw); free(b64);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
        return ESP_FAIL;
    }

    const char *why = "";
    int o = config_doc_export(doc, CFG_DOC_CAP, BLOBS, N_BLOBS, raw, b64, &why);
    if (o < 0) {
        /* Rather no file than one with a default where a setting should be. */
        ESP_LOGE(TAG, "settings export refused: %s", why);
        free(doc); free(raw); free(b64);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, why);
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Content-Disposition",
                       "attachment; filename=\"deye-display-config.json\"");
    esp_err_t e = httpd_resp_send(req, doc, o);
    ESP_LOGW(TAG, "settings exported (%d bytes)", o);
    free(doc); free(raw); free(b64);
    return e;
}

/* --------------------------------- POST -------------------------------- */

/* The answer of an import: one state per area (24 today, ~600 bytes) and,
 * when a Deye Normal profile is involved, what became of it (up to ~530
 * bytes, config_doc.c). An answer that does not fit goes out as the bare
 * counts below, so this keeps room for more areas (test_config_doc.c measures
 * the longest one against the old 1536). */
#define MSG_CAP 2048

static esp_err_t import_handler(httpd_req_t *req)
{
    if (!web_auth_ok(req)) return ESP_OK;

    if (req->content_len <= 0 || req->content_len >= CFG_DOC_CAP) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "body missing or too large");
        return ESP_FAIL;
    }
    /* The result and the answer live on the heap: the httpd task's stack is
     * small and cJSON already recurses on it. */
    char *body = heap_caps_malloc(req->content_len + 1, MALLOC_CAP_SPIRAM);
    uint8_t *raw = heap_caps_malloc(blob_cap_max(), MALLOC_CAP_SPIRAM);
    cfg_import_t *res = heap_caps_malloc(sizeof(*res), MALLOC_CAP_SPIRAM);
    char *msg = heap_caps_malloc(MSG_CAP, MALLOC_CAP_SPIRAM);
    if (!body || !raw || !res || !msg) {
        free(body); free(raw); free(res); free(msg);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
        return ESP_FAIL;
    }
    int got = 0;
    while (got < (int)req->content_len) {
        int n = httpd_req_recv(req, body + got, req->content_len - got);
        if (n <= 0) { free(body); free(raw); free(res); free(msg);
                      httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "short body");
                      return ESP_FAIL; }
        got += n;
    }
    body[got] = '\0';

    /* Checks the whole file before the first write; see config_doc.h. */
    esp_err_t e = config_doc_import(body, BLOBS, N_BLOBS, raw, web_auth_set, res);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (e != ESP_OK) {
        /* res->err names the area and the reason, never a value. */
        ESP_LOGW(TAG, "settings import refused, nothing written (%s)", res->err);
        snprintf(msg, MSG_CAP, "{\"ok\":false,\"applied\":0,\"error\":\"%s\","
                               "\"note\":\"Nichts geaendert\"}", res->err);
        httpd_resp_set_status(req, "400 Bad Request");
    } else {
        ESP_LOGW(TAG, "settings imported: %d applied, %d absent, %d failed -- "
                      "reboot to take effect", res->applied, res->absent, res->failed);
        if (config_doc_result_json(res, msg, MSG_CAP) < 0)
            snprintf(msg, MSG_CAP, "{\"ok\":%s,\"applied\":%d,\"absent\":%d,\"failed\":%d}",
                     res->failed ? "false" : "true", res->applied, res->absent, res->failed);
        /* Something valid could not be stored: not a success for a script
         * that only looks at the status line. */
        if (res->failed) httpd_resp_set_status(req, "500 Internal Server Error");
    }
    esp_err_t r = httpd_resp_sendstr(req, msg);
    free(body); free(raw); free(res); free(msg);
    return r;
}

void config_web_register(httpd_handle_t server)
{
    httpd_uri_t get  = { .uri = "/config", .method = HTTP_GET,  .handler = export_handler };
    httpd_uri_t post = { .uri = "/config", .method = HTTP_POST, .handler = import_handler };
    httpd_register_uri_handler(server, &get);
    httpd_register_uri_handler(server, &post);
}
