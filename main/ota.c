#include "ota.h"
#include "build_info.h"
#include "assets_fs.h"
#include "lvgl_port.h"
#include "web_mirror.h"
#include "wifi_mgr.h"
#include "display.h"
#include "ui_flow.h"
#include "webauth.h"
#include "fronius_storage.h"
#include "https_get.h"
#include "energy_mgr.h"
#include "nvs_store.h"
#include "ota_probation.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_app_format.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_core_dump.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_task_wdt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "ota";

#define OTA_RECV_CHUNK   4096

/* The receive buffer is the SOURCE of a flash write, and a flash write runs
 * with the cache disabled -- so the buffer MUST NOT live in PSRAM, whose access
 * path goes through that very cache. With CONFIG_SPIRAM_USE_MALLOC a plain
 * malloc() only PREFERS internal RAM (ALWAYSINTERNAL=16384) and silently falls
 * back to PSRAM when internal RAM is tight, which made this fail at random:
 * the same 1 MB filesystem upload succeeded once and panicked twice.
 * heap_caps_malloc with MALLOC_CAP_INTERNAL takes the guesswork out. */
#define OTA_BUF_CAPS     (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)

/* Recovery page embedded from recovery.html (EMBED_TXTFILES). */
extern const char recovery_html_start[] asm("_binary_recovery_html_start");

/* Heavy flash writes during OTA stall the cache; with LVGL still rendering and
 * the web mirror snapshotting, the panel flickers wildly. So freeze the UI for
 * the duration: pause the MJPEG stream and hold the LVGL lock, which stops
 * rendering and leaves the panel showing a static last frame. */
static bool s_frozen;

static void ota_freeze_ui(void)
{
    web_mirror_pause(true);
    s_frozen = app_lvgl_lock(2000);     /* held until ota_thaw_ui() / reboot */
    /* Backlight off is what actually kills the flicker: flash cache stalls
     * disturb the panel scanout regardless of rendering, so blank it. */
    display_backlight(false);
    ESP_LOGW(TAG, "UI frozen + backlight off for flash (lvgl_lock=%d)", s_frozen);
}

static void ota_thaw_ui(void)
{
    display_backlight(true);            /* restore to the saved brightness */
    /* Keep the standby logic in step: an OTA that ran while the panel slept
     * would otherwise leave it lit but still "asleep", and the next tap would
     * be eaten by the wake shield. The LVGL lock is still held here. */
    ui_flow_wake_display("OTA finished");
    if (s_frozen) {
        app_lvgl_unlock();
        s_frozen = false;
    }
    web_mirror_pause(false);
    ESP_LOGI(TAG, "UI thawed");
}

/* httpd_req_recv returns TIMEOUT after recv_wait_timeout (12 s, captive.c) and
 * the old loop simply retried -- forever. A phone that went to sleep at 40 %
 * of an upload therefore left the device with the backlight off, the LVGL
 * lock held and the single httpd task parked here: no /ota/reboot, no
 * /recovery, no touch. Only the power plug helped. Three timeouts (36 s)
 * ride out any WiFi hiccup; after that the upload is abandoned and the UI
 * thawed by the caller's error path. */
#define OTA_RECV_MAX_TIMEOUTS 3
static int ota_recv(httpd_req_t *req, char *buf, int want)
{
    for (int t = 0; t < OTA_RECV_MAX_TIMEOUTS; t++) {
        int r = httpd_req_recv(req, buf, want);
        if (r != HTTPD_SOCK_ERR_TIMEOUT) return r;
        ESP_LOGW(TAG, "recv timeout %d/%d", t + 1, OTA_RECV_MAX_TIMEOUTS);
    }
    return HTTPD_SOCK_ERR_TIMEOUT;
}

/* Is this a firmware image for THIS device? Checked on the first received
 * bytes, before esp_ota_begin erases the target slot: with OTA_SIZE_UNKNOWN
 * the whole 4 MB rollback slot was wiped before the first byte was looked at,
 * so uploading storage.bin into the firmware field destroyed the only
 * fallback image and left /ota/rollback with "other slot has no valid image".
 * The app descriptor sits right after the image header and the first segment
 * header; its project_name is what tells our firmware from any other P4 app. */
#define OTA_HDR_BYTES (sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + \
                       sizeof(esp_app_desc_t))
static const char *ota_image_check(const char *buf, int len)
{
    if (len < (int)OTA_HDR_BYTES) return "image too small";
    const esp_image_header_t *ih = (const esp_image_header_t *)buf;
    if (ih->magic != ESP_IMAGE_HEADER_MAGIC) return "not a firmware image";
    if (ih->chip_id != ESP_CHIP_ID_ESP32P4)  return "firmware for another chip";
    const esp_app_desc_t *ad = (const esp_app_desc_t *)
        (buf + sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t));
    if (ad->magic_word != ESP_APP_DESC_MAGIC_WORD) return "no app descriptor";
    const esp_app_desc_t *me = esp_app_get_description();
    if (me && strncmp(ad->project_name, me->project_name, sizeof(ad->project_name)) != 0)
        return "not a deye_display image";
    return NULL;
}

/* GET /ota -> what is currently running (handy to confirm an OTA took). */
/* Why the chip last came up. A failed OTA that reboots the device leaves no
 * trace anywhere reachable over the network -- there is no serial console on a
 * wall-mounted unit -- so /ota reports it and the next incident is diagnosable
 * instead of guesswork: TASK_WDT and INT_WDT point at a starved or blocking
 * task, PANIC at a crash, BROWNOUT at the power supply, SW at our own reboot. */
static const char *reset_reason_name(void)
{
    switch (esp_reset_reason()) {
    case ESP_RST_POWERON:  return "POWERON";
    case ESP_RST_EXT:      return "EXT";
    case ESP_RST_SW:       return "SW";
    case ESP_RST_PANIC:    return "PANIC";
    case ESP_RST_INT_WDT:  return "INT_WDT";
    case ESP_RST_TASK_WDT: return "TASK_WDT";
    case ESP_RST_WDT:      return "WDT";
    case ESP_RST_DEEPSLEEP:return "DEEPSLEEP";
    case ESP_RST_BROWNOUT: return "BROWNOUT";
    case ESP_RST_SDIO:     return "SDIO";
    case ESP_RST_USB:      return "USB";
    case ESP_RST_JTAG:     return "JTAG";
    default:               return "UNKNOWN";
    }
}

/* What the bootloader thinks of a slot. VALID/NEW are bootable, PENDING_VERIFY
 * is on probation, INVALID/ABORTED were rejected -- a rollback onto one of
 * those would just reboot into the same image again. */
static const char *ota_state_name(const esp_partition_t *p)
{
    esp_ota_img_states_t st;
    if (!p || esp_ota_get_state_partition(p, &st) != ESP_OK) return "UNKNOWN";
    switch (st) {
    case ESP_OTA_IMG_NEW:            return "NEW";
    case ESP_OTA_IMG_PENDING_VERIFY: return "PENDING_VERIFY";
    case ESP_OTA_IMG_VALID:          return "VALID";
    case ESP_OTA_IMG_INVALID:        return "INVALID";
    case ESP_OTA_IMG_ABORTED:        return "ABORTED";
    case ESP_OTA_IMG_UNDEFINED:      return "UNDEFINED";
    default:                         return "?";
    }
}

/* Saturating append -- same helper as meter_web.c/deye_web.c jcat(): a bare
 * `o += snprintf()` lets o run past the buffer and turns the next `cap - o`
 * into a huge size_t (that bug was already fixed once, in /api/devices). */
static int jcat_ota(char *buf, size_t cap, int o, const char *fmt, ...)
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

/* ---------------------------- coredump ---------------------------------
 * A crash used to leave exactly one word behind: `reset: PANIC`. With the
 * coredump partition the panic handler writes the crashed task, its program
 * counter and a backtrace to flash, so the interesting part survives the
 * reboot -- which the live log ring (applog.c) by definition cannot.
 *
 * A device that was only ever updated over OTA has no coredump partition (the
 * partition table is not part of an OTA image), so every path here must cope
 * with "no such partition" and simply report nothing. */

static const esp_partition_t *coredump_part(void)
{
    return esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                    ESP_PARTITION_SUBTYPE_DATA_COREDUMP, NULL);
}

/* Appends "coredump":{...} to a JSON buffer. Always valid JSON, also when the
 * partition is missing or empty. */
static int coredump_json(char *buf, size_t cap, int o)
{
    size_t addr = 0, size = 0;
    if (!coredump_part() || esp_core_dump_image_get(&addr, &size) != ESP_OK || size == 0)
        return jcat_ota(buf, cap, o, "\"coredump\":{\"present\":0}");

    esp_core_dump_summary_t sum;
    if (esp_core_dump_get_summary(&sum) != ESP_OK)
        return jcat_ota(buf, cap, o, "\"coredump\":{\"present\":1,\"size\":%u}",
                        (unsigned)size);

    char reason[128] = "";
    if (esp_core_dump_get_panic_reason(reason, sizeof(reason)) != ESP_OK) reason[0] = '\0';
    for (char *c = reason; *c; c++)                 /* keep the JSON intact */
        if (*c == '"' || *c == '\\' || *c == '\n') *c = ' ';

    return jcat_ota(buf, cap, o,
                    "\"coredump\":{\"present\":1,\"size\":%u,\"task\":\"%.15s\","
                    "\"pc\":\"0x%08x\",\"reason\":\"%s\"}",
                    (unsigned)size, sum.exc_task, (unsigned)sum.exc_pc, reason);
}

/* GET /coredump      -> the raw image, for `espcoredump.py info_corefile`
 * GET /coredump?erase=1 -> throw it away (so the next crash is the fresh one) */
static esp_err_t coredump_handler(httpd_req_t *req)
{
    if (!web_auth_ok(req)) return ESP_OK;     /* memory contents -- gated */

    char q[24], v[8];
    bool erase = false;
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
        httpd_query_key_value(q, "erase", v, sizeof(v)) == ESP_OK)
        erase = (v[0] == '1');

    const esp_partition_t *part = coredump_part();
    if (!part) {
        httpd_resp_set_type(req, "text/plain");
        return httpd_resp_sendstr(req, "no coredump partition -- flash bootloader and "
                                       "partition table over USB once\n");
    }
    if (erase) {
        esp_err_t e = esp_core_dump_image_erase();
        httpd_resp_set_type(req, "text/plain");
        return httpd_resp_sendstr(req, e == ESP_OK ? "coredump erased\n" : "erase failed\n");
    }

    size_t addr = 0, size = 0;
    if (esp_core_dump_image_get(&addr, &size) != ESP_OK || size == 0) {
        httpd_resp_set_type(req, "text/plain");
        return httpd_resp_sendstr(req, "no coredump stored\n");
    }

    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"coredump.bin\"");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    /* Read straight out of the partition in chunks -- the image can be a few
     * hundred kB and must not be buffered whole. */
    uint8_t chunk[512];
    size_t off = 0;
    while (off < size) {
        size_t n = size - off > sizeof(chunk) ? sizeof(chunk) : size - off;
        if (esp_partition_read(part, off, chunk, n) != ESP_OK) break;
        if (httpd_resp_send_chunk(req, (const char *)chunk, n) != ESP_OK) return ESP_FAIL;
        off += n;
    }
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

/* Off the 7 kB httpd stack (single task, handlers never overlap): this was
 * the deepest handler left after the em_* fixes of 2026-12-03. */
static EXT_RAM_BSS_ATTR char s_info_json[1536];

/* Local start failures of this boot (ota_note_start_failure), comma separated
 * fixed names -- nothing that needs JSON escaping. Decides the probation of a
 * freshly installed image, see confirm_timer_cb. */
static char s_start_fail[128];
static bool s_probation_failed;
/* The last attempt to confirm the running image failed (0 = none did). */
static esp_err_t s_confirm_err;
/* The running image was confirmed through POST /ota/repair in this boot:
 * the automatic return was given up on the operator's order. */
static bool s_repair_confirmed;

/* The facts the start check and the upload path decide on (ota_probation.h). */
static void prob_inputs(ota_prob_in_t *in)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    esp_ota_img_states_t   state;
    wifi_mgr_status_t      st;
    wifi_mgr_get_status(&st);
    memset(in, 0, sizeof(*in));
    in->pending    = run && esp_ota_get_state_partition(run, &state) == ESP_OK &&
                     state == ESP_OTA_IMG_PENDING_VERIFY;
    in->up_s       = esp_timer_get_time() / 1000000;
    in->reachable  = (st.state == WIFI_MGR_STA_CONNECTED && st.sta_ip[0]) || st.ap_active;
    in->start_fail = s_start_fail[0] != '\0';
    in->em_created = em_mgr_started(0);
    in->em_round   = em_mgr_started(2);
    uint32_t age   = em_mgr_round_age_s();         /* UINT32_MAX = never */
    in->em_round_age_s = age > (uint32_t)INT32_MAX ? INT32_MAX : (int)age;
}

static esp_err_t ota_info_handler(httpd_req_t *req)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    const esp_app_desc_t  *app  = esp_app_get_description();
    esp_app_desc_t other_desc = { 0 };
    bool other_ok = next && esp_ota_get_partition_description(next, &other_desc) == ESP_OK;
    wifi_mgr_status_t st;
    wifi_mgr_get_status(&st);
    ota_prob_in_t pin;
    prob_inputs(&pin);

    /* heap_min is the low-water mark since boot: an upload that dies from
     * memory pressure in the network stack shows up here even though the value
     * has long recovered by the time anyone asks. */
    /* dma_* is the pool that decides whether an OTA survives: the SDIO driver
     * grows its receive buffer from DMA-capable internal RAM while the flash
     * write is running, and asserts if that allocation fails. The overall heap
     * says nothing about it -- it is PSRAM and always looks roomy. */
    char *const json = s_info_json;             /* static, see s_info_json */
    int o = snprintf(json, sizeof(s_info_json),
             "{\"version\":\"%s\",\"build\":%d,\"fs_build\":%d,\"running\":\"%s\","
             "\"running_state\":\"%s\","
             "\"target_slot\":\"%s\",\"other_state\":\"%s\",\"other_version\":\"%s\","
             "\"idf\":\"%s\",\"mac\":\"%s\",\"uptime\":%lld,"
             "\"reset\":\"%s\",\"heap\":%u,\"heap_min\":%u,"
             "\"dma\":%u,\"dma_max\":%u,\"dma_min\":%u,\"auth\":%d,"
             "\"start_fail\":\"%s\",\"probation_failed\":%s,"
             "\"on_probation\":%s,\"confirm_err\":\"%s\",\"repair_confirmed\":%s,"
             "\"wifi_start\":\"%s\",\"nvs\":\"%s\",\"nvs_reason\":\"%s\",",
             DEYE_BUILD_VERSION_FULL, DEYE_BUILD_NUMBER, assets_fs_build_number(),
             run ? run->label : "?", ota_state_name(run),
             next ? next->label : "?", ota_state_name(next),
             other_ok ? other_desc.version : "",
             app ? app->idf_ver : "?", st.mac,
             (long long)(esp_timer_get_time() / 1000000),
             reset_reason_name(),
             (unsigned)esp_get_free_heap_size(),
             (unsigned)esp_get_minimum_free_heap_size(),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_DMA),
             web_auth_enabled() ? 1 : 0,
             s_start_fail, s_probation_failed ? "true" : "false",
             pin.pending ? "true" : "false",
             s_confirm_err != ESP_OK ? esp_err_to_name(s_confirm_err) : "",
             s_repair_confirmed ? "true" : "false",
             wifi_mgr_start_name(wifi_mgr_start_result()),
             nvs_store_degraded() ? "degraded" : "ok", nvs_store_degraded_reason());
    if (o < 0) o = 0;
    if ((size_t)o >= sizeof(s_info_json)) o = (int)sizeof(s_info_json) - 1;
    o = coredump_json(json, sizeof(s_info_json), o);
    o = jcat_ota(json, sizeof(s_info_json), o, "}");

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");   /* the recovery page polls this */
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_sendstr(req, json);
}

/* The answer to an upload that is not accepted because of the state of the
 * RUNNING image. Nothing has been written at this point. 409, and the text
 * is what the pages show, so it says what to do instead. */
static esp_err_t ota_refuse(httpd_req_t *req, const char *msg)
{
    ESP_LOGW(TAG, "OTA refused: %s", msg);
    httpd_resp_set_status(req, "409 Conflict");
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_sendstr(req, msg);
    return ESP_FAIL;                    /* the rest of the body is not read */
}

/* POST /ota        -> raw firmware image in the body; flash inactive slot + reboot.
 * POST /ota/repair -> the same, as the explicit repair of a firmware that is
 *                     still unconfirmed (repair = true), see ota_probation.h. */
static esp_err_t ota_upload(httpd_req_t *req, bool repair)
{
    if (!web_auth_ok(req)) return ESP_OK;     /* 401 already sent */

    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (!part) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            "no OTA partition");
        return ESP_FAIL;
    }
    ESP_LOGW(TAG, "OTA start -> slot '%s', %d bytes incoming",
             part->label, req->content_len);

    if (req->content_len <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");
        return ESP_FAIL;
    }
    if ((uint32_t)req->content_len > part->size) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad size");
        return ESP_FAIL;
    }

    char *buf = heap_caps_malloc(OTA_RECV_CHUNK, OTA_BUF_CAPS);
    if (!buf) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no mem");
        return ESP_FAIL;
    }

    /* First the header, then the erase -- see ota_image_check(). */
    int have = 0;
    while (have < (int)OTA_HDR_BYTES && have < req->content_len) {
        int r = ota_recv(req, buf + have, OTA_RECV_CHUNK - have);
        if (r <= 0) {
            ESP_LOGE(TAG, "recv failed (%d) in header", r);
            free(buf);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "recv");
            return ESP_FAIL;
        }
        have += r;
    }
    const char *why = ota_image_check(buf, have);
    if (why) {
        ESP_LOGE(TAG, "OTA rejected: %s", why);
        free(buf);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, why);
        return ESP_FAIL;
    }

    /* A running image still on probation (see ota_arm_confirm) blocks
     * esp_ota_begin with ESP_ERR_OTA_ROLLBACK_INVALID_STATE, so it has to be
     * confirmed BEFORE the first byte of the next one is stored -- which
     * also means before anyone knows whether that upload will complete. An
     * OTA request arriving here proves the device is reachable, nothing
     * more. So the ordinary update confirms only an image whose local start
     * is in order; one with a start failure on record stays unconfirmed (the
     * previous firmware returns at the next restart, whatever happens to
     * this request) unless the operator asked for the repair by name. */
    ota_prob_in_t pin;
    prob_inputs(&pin);
    switch (ota_upload_decide(&pin, repair)) {
    case OTA_UPL_GO:
        break;
    case OTA_UPL_REFUSE_WAIT:
        free(buf);
        return ota_refuse(req,
            "Die laufende Firmware ist noch in ihrer Startpr\xc3\xbc""fung und nicht best\xc3\xa4tigt. "
            "Bitte in etwa einer Minute noch einmal senden. Nichts wurde geschrieben.\n");
    case OTA_UPL_REFUSE_FAILED: {
        static EXT_RAM_BSS_ATTR char why[640];   /* static: off the httpd stack; one upload at a time */
        snprintf(why, sizeof(why),
            "Die laufende Firmware hat ihre Startpr\xc3\xbc""fung nicht bestanden (%s) und ist nicht "
            "best\xc3\xa4tigt: beim n\xc3\xa4""chsten Neustart kehrt von selbst die vorige Version zur\xc3\xbc""ck. "
            "Ein gew\xc3\xb6hnliches Update w\xc3\xbcrde diese R\xc3\xbc""ckkehr aufheben und wird deshalb "
            "nicht angenommen; nichts wurde geschrieben. Entweder zur vorigen Version wechseln "
            "(POST /ota/rollback) oder den Reparatur-Upload nehmen (Seite /recovery, POST /ota/repair) "
            "-- der gibt die automatische R\xc3\xbc""ckkehr ausdr\xc3\xbc""cklich auf.\n",
            s_start_fail[0] ? s_start_fail : "energy_mgr");
        free(buf);
        return ota_refuse(req, why);
    }
    case OTA_UPL_REPAIR_GO:
        ESP_LOGE(TAG, "REPAIR upload: confirming the running image although its start check "
                      "has not passed (start_fail='%s') -- the automatic return to the previous "
                      "firmware is given up on the operator's order", s_start_fail);
        /* fall through */
    case OTA_UPL_CONFIRM_GO: {
        esp_err_t cerr = ota_mark_app_valid();
        if (cerr != ESP_OK) {
            /* Not confirmed = esp_ota_begin would refuse anyway. Say why,
             * and leave everything as it is. */
            char why[160];
            snprintf(why, sizeof(why), "Best\xc3\xa4tigen der laufenden Firmware fehlgeschlagen (%s) "
                     "-- Upload nicht begonnen, nichts wurde geschrieben.\n", esp_err_to_name(cerr));
            free(buf);
            return ota_refuse(req, why);
        }
        if (repair) s_repair_confirmed = true;
        break;
    }
    }

    ota_freeze_ui();                    /* no display flicker during the flash */

    /* The exact size: only the sectors actually needed get erased, all of
     * them before the first byte is read. Tried on 2026-10-21 and taken back:
     * OTA_WITH_SEQUENTIAL_WRITES (one sector erase between network reads)
     * wedged the upload connection twice (no data for 36 s after 243 kB and
     * 1.4 MB) -- each erase parks CPU 0 while packets are arriving. One long
     * erase before the transfer leaves the connection alone; what starved the
     * watchdog then was HTTPS work next to it (see with_https_paused). */
    esp_ota_handle_t handle = 0;
    esp_err_t err = esp_ota_begin(part, req->content_len, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin: %s", esp_err_to_name(err));
        free(buf);
        ota_thaw_ui();
        char why[64];
        snprintf(why, sizeof(why), "ota begin: %s", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, why);
        return ESP_FAIL;
    }

    ESP_LOGW(TAG, "OTA start: dma_free=%u dma_largest=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA));

    err = esp_ota_write(handle, buf, have);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_write (header): %s", esp_err_to_name(err));
        esp_ota_abort(handle);
        free(buf);
        ota_thaw_ui();
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "ota write");
        return ESP_FAIL;
    }

    int remaining = req->content_len - have, total = have, last_dma_report = 0;
    while (remaining > 0) {
        int want = remaining < OTA_RECV_CHUNK ? remaining : OTA_RECV_CHUNK;
        int r = ota_recv(req, buf, want);
        if (r <= 0) {
            ESP_LOGE(TAG, "recv failed (%d) after %d bytes", r, total);
            esp_ota_abort(handle);
            free(buf);
            ota_thaw_ui();
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "recv");
            return ESP_FAIL;
        }
        err = esp_ota_write(handle, buf, r);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_write: %s", esp_err_to_name(err));
            esp_ota_abort(handle);
            free(buf);
            ota_thaw_ui();
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "ota write");
            return ESP_FAIL;
        }
        remaining -= r;
        total += r;

        /* Watch the DMA pool while the write runs. This is where OTAs die: the
         * SDIO driver grows its receive buffer from here, and a failed malloc
         * is an assert inside the driver, not an error we could catch. */
        if (total - last_dma_report >= 512 * 1024) {
            last_dma_report = total;
            ESP_LOGW(TAG, "OTA %d KB: dma_free=%u dma_largest=%u",
                     total / 1024,
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA));
        }
    }
    free(buf);

    err = esp_ota_end(handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end: %s", esp_err_to_name(err));
        ota_thaw_ui();
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            err == ESP_ERR_OTA_VALIDATE_FAILED
                                ? "image invalid" : "ota end");
        return ESP_FAIL;
    }

    err = esp_ota_set_boot_partition(part);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set_boot_partition: %s", esp_err_to_name(err));
        ota_thaw_ui();
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "set boot");
        return ESP_FAIL;
    }

    char msg[96];
    snprintf(msg, sizeof(msg), "OTA OK: %d bytes -> %s, rebooting\n",
             total, part->label);
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_sendstr(req, msg);

    ESP_LOGW(TAG, "OTA complete (%d bytes -> %s), rebooting", total, part->label);
    vTaskDelay(pdMS_TO_TICKS(600));
    esp_restart();
    return ESP_OK;
}

/* Error exit of the FS handler: whatever is left on the partition gets mounted
 * again (a failed mount is harmless -- fs_build then reads -1), the UI thaws,
 * the client gets its 500. */
static esp_err_t fs_fail(httpd_req_t *req, uint8_t *buf, const char *msg)
{
    ESP_LOGE(TAG, "FS OTA failed: %s", msg);
    free(buf);
    assets_fs_mount();
    ota_thaw_ui();
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, msg);
    return ESP_FAIL;
}

/* POST /ota/fs -> raw SPIFFS image into the "storage" partition. The FS is
 * unmounted for the write and mounted again afterwards, so the new assets are
 * live immediately -- no reboot needed. Keeps the FS build number in sync with
 * the firmware over WiFi. */
static esp_err_t ota_fs_upload(httpd_req_t *req)
{
    if (!web_auth_ok(req)) return ESP_OK;     /* 401 already sent */

    const esp_partition_t *fs = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, "storage");
    if (!fs) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no storage part");
        return ESP_FAIL;
    }
    if (req->content_len <= 0 || (uint32_t)req->content_len > fs->size) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad size");
        return ESP_FAIL;
    }
    ESP_LOGW(TAG, "FS OTA -> '%s' (%d bytes), erasing %u", fs->label,
             req->content_len, (unsigned)fs->size);

    uint8_t *buf = heap_caps_malloc(OTA_RECV_CHUNK, OTA_BUF_CAPS);
    if (!buf) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no mem");
        return ESP_FAIL;
    }

    ota_freeze_ui();                    /* no display flicker during the flash */

    /* SPIFFS keeps page and object state in RAM. Writing the partition
     * underneath a mounted FS left that state describing the OLD image:
     * GET /ota reported the stale fs_build until the next boot ("applies on
     * next boot"), and any internal SPIFFS write would have landed on top of
     * the fresh image. Unmount, rewrite, mount again -- fs_build is then
     * correct immediately. A failed unmount stops here, BEFORE the first
     * sector is erased: the old image is still intact and still mounted. */
    if (assets_fs_unmount() != ESP_OK) {
        ESP_LOGE(TAG, "FS OTA refused: unmount failed, nothing erased");
        free(buf);
        ota_thaw_ui();
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            "unmount failed, filesystem unchanged");
        return ESP_FAIL;
    }

    /* Erase sector by sector right before each write instead of the whole
     * 1 MB up front: shorter blackout before the first byte arrives, and the
     * image from spiffsgen is always a whole partition, so nothing is left
     * half-erased when the upload completes. */
    int remaining = req->content_len, written = 0, fill = 0;
    while (remaining > 0) {
        int want = OTA_RECV_CHUNK - fill;
        if (want > remaining) want = remaining;
        int r = ota_recv(req, (char *)buf + fill, want);
        if (r <= 0) return fs_fail(req, buf, "recv");
        fill += r; remaining -= r;
        if (fill == OTA_RECV_CHUNK || remaining == 0) {
            while (fill & 3) buf[fill++] = 0xFF;       /* 4-byte align tail */
            esp_err_t err = esp_partition_erase_range(fs, written, OTA_RECV_CHUNK);
            if (err != ESP_OK) return fs_fail(req, buf, "erase");
            err = esp_partition_write(fs, written, buf, fill);
            if (err != ESP_OK) return fs_fail(req, buf, "write");
            written += fill; fill = 0;
        }
    }
    /* A shorter-than-partition image: clear the tail so no stale SPIFFS
     * pages from the previous image survive behind it. */
    if ((uint32_t)written < fs->size) {
        uint32_t from = (written + OTA_RECV_CHUNK - 1) & ~(OTA_RECV_CHUNK - 1);
        if (from < fs->size &&
            esp_partition_erase_range(fs, from, fs->size - from) != ESP_OK)
            return fs_fail(req, buf, "erase of the rest behind the image");
    }
    free(buf);
    esp_err_t merr = assets_fs_mount();
    ota_thaw_ui();                       /* FS OTA does not reboot -> resume UI */

    /* Written is not the same as usable: only an image that mounts and whose
     * build.txt can be read counts. "FS OK, build #-1 mounted" used to be a
     * possible answer. */
    int fs_build = merr == ESP_OK ? assets_fs_build_number() : -1;
    /* The badge in the corner was set once at boot from the OLD image, so
     * after an FS update it kept claiming a mismatch that no longer existed
     * -- the screen asserting something untrue, which is exactly what the
     * notice line was built to stop. It is cheap to just tell it. */
    if (app_lvgl_lock(200)) {
        ui_flow_set_fs_build(fs_build);
        app_lvgl_unlock();
    }
    if (merr != ESP_OK || fs_build < 0) {
        const char *why = merr != ESP_OK ? "image written, but it does not mount"
                                         : "image written and mounted, but build.txt is not readable";
        ESP_LOGE(TAG, "FS OTA failed: %s", why);
        httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, why);
        return ESP_FAIL;
    }
    ESP_LOGW(TAG, "FS OTA done (%d bytes) -- fs_build now #%d", written, fs_build);
    char msg[64];
    snprintf(msg, sizeof(msg), "FS OK, build #%d mounted\n", fs_build);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_sendstr(req, msg);
}

/* Both uploads run with two guards, found from the core dumps of four
 * task-watchdog resets mid-upload on 2026-10-21 (builds 341, 345, 348):
 *
 *  - The energy manager's HTTPS fetches are on hold (https_pause): a TLS
 *    handshake is seconds of ECC arithmetic on CPU 0, stretched further by
 *    every flash operation that parks CPU 0, and with priority inheritance
 *    it kept the idle task off CPU 0 (build 345). A fetch already running
 *    gets up to 25 s to finish; if it does not, the upload goes ahead anyway
 *    -- refusing it would leave no way to install a fix.
 *  - The task watchdog gets 60 s instead of 5 s for the duration. Erasing the
 *    2.2 MB slot parks CPU 0 for every 64 kB block; right after a boot the
 *    tasks pinned there (Modbus workers, ...) fill each gap, and the idle task
 *    on CPU 0 did not run for 5 s although nothing was stuck (build 348,
 *    energy manager idle, httpd inside the erase). 60 s still catches a real
 *    hang during an upload.
 *
 * The firmware upload restarts the device when it succeeds; every other
 * outcome comes back here and both guards are lifted. */
#define OTA_TWDT_MS 60000
static void twdt_timeout(uint32_t ms)
{
    esp_task_wdt_config_t c = {
        .timeout_ms     = ms,
        .idle_core_mask = (1u << CONFIG_FREERTOS_NUMBER_OF_CORES) - 1u,
        .trigger_panic  = true,
    };
    esp_err_t e = esp_task_wdt_reconfigure(&c);
    if (e != ESP_OK) ESP_LOGW(TAG, "task watchdog -> %u ms: %s", (unsigned)ms, esp_err_to_name(e));
}

static esp_err_t with_https_paused(httpd_req_t *req, esp_err_t (*upload)(httpd_req_t *))
{
    bool paused = https_pause(25000);
    if (!paused) ESP_LOGW(TAG, "HTTPS fetch still running -- uploading anyway");
    twdt_timeout(OTA_TWDT_MS);
    esp_err_t r = upload(req);
    twdt_timeout(CONFIG_ESP_TASK_WDT_TIMEOUT_S * 1000u);
    if (paused) https_resume();
    return r;
}
static esp_err_t ota_post_upload(httpd_req_t *req)   { return ota_upload(req, false); }
static esp_err_t ota_repair_upload(httpd_req_t *req) { return ota_upload(req, true); }
static esp_err_t ota_post_handler(httpd_req_t *req) { return with_https_paused(req, ota_post_upload); }
static esp_err_t ota_repair_handler(httpd_req_t *req) { return with_https_paused(req, ota_repair_upload); }
static esp_err_t ota_fs_handler(httpd_req_t *req)   { return with_https_paused(req, ota_fs_upload); }

/* POST /ota/reboot -> just restart. */
static esp_err_t ota_reboot_handler(httpd_req_t *req)
{
    if (!web_auth_ok(req)) return ESP_OK;     /* 401 already sent */

    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_sendstr(req, "rebooting\n");
    ESP_LOGW(TAG, "reboot requested via /ota/reboot");
    vTaskDelay(pdMS_TO_TICKS(400));
    esp_restart();
    return ESP_OK;
}

/* POST /ota/rollback -> boot the OTHER slot (the previous firmware) + restart.
 * The rescue path when an OTA boots but misbehaves. */
static esp_err_t ota_rollback_handler(httpd_req_t *req)
{
    if (!web_auth_ok(req)) return ESP_OK;     /* 401 already sent */

    /* Firmware from before the BYD's forced modes puts back the block bits
     * but not InWRte: a forced charge/discharge would stay in the Fronius. */
    if (!fronius_storage_rollback_safe()) {
        ESP_LOGW(TAG, "rollback refused: BYD forced mode not yet put back, or a device swap is open");
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "BYD-Zwangsbetrieb erst beenden bzw. offene R\xc3\xbc""cknahme nach Ger\xc3\xa4tewechsel "
                            "entscheiden (Fronius-Karte), dann erneut versuchen");
        return ESP_FAIL;
    }

    const esp_partition_t *other = esp_ota_get_next_update_partition(NULL);
    if (!other) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no other slot");
        return ESP_FAIL;
    }
    /* A slot the bootloader has already rejected (it panicked on probation, or
     * was aborted) would boot as NEW, fail its probation again and flip right
     * back -- the user sees a reboot that changed nothing. Say so instead. */
    esp_ota_img_states_t ost;
    if (esp_ota_get_state_partition(other, &ost) == ESP_OK &&
        (ost == ESP_OTA_IMG_INVALID || ost == ESP_OTA_IMG_ABORTED)) {
        char why[96];
        snprintf(why, sizeof(why), "other slot (%s) is %s -- the bootloader rejected it",
                 other->label, ota_state_name(other));
        ESP_LOGW(TAG, "rollback refused: %s", why);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, why);
        return ESP_FAIL;
    }
    /* validates the image header before switching */
    esp_err_t err = esp_ota_set_boot_partition(other);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "rollback set_boot '%s': %s", other->label, esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "other slot has no valid image");
        return ESP_FAIL;
    }
    char msg[64];
    snprintf(msg, sizeof(msg), "switching to %s, rebooting\n", other->label);
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_sendstr(req, msg);
    ESP_LOGW(TAG, "rollback -> %s, rebooting", other->label);
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
    return ESP_OK;
}

static esp_err_t recovery_page_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, recovery_html_start, HTTPD_RESP_USE_STRLEN);
}

/* Confirm the running image so the bootloader stops watching it.
 *
 * With CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE a freshly OTA'd image boots in
 * state PENDING_VERIFY and is kept only once the app reports itself healthy.
 * Miss that call -- crash, hang, or simply never getting this far -- and the
 * bootloader reverts to the previous slot on the next boot.
 *
 * That is the safety net for the failure mode this project actually hit: a
 * firmware that asserts before app_main answers on no interface at all, so
 * neither /recovery nor OTA can undo it and only a USB cable helps.
 *
 * "Healthy" is deliberately defined as "the /ota endpoint is up again": if the
 * device can still be reflashed over the network, a bad build is recoverable
 * without physical access, which is the whole point. Demanding more (STA
 * associated, MQTT connected, Deye responding) would make a router outage or an
 * unplugged RS485 line look like a broken firmware and revert a good one. */
esp_err_t ota_mark_app_valid(void)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    esp_ota_img_states_t   state;

    if (!run || esp_ota_get_state_partition(run, &state) != ESP_OK) return ESP_OK;
    if (state != ESP_OTA_IMG_PENDING_VERIFY) return ESP_OK;   /* nothing to confirm */

    esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    /* The return value alone is not trusted: what counts is what the
     * bootloader will read. Still PENDING_VERIFY = not confirmed. */
    if (err == ESP_OK &&
        (esp_ota_get_state_partition(run, &state) != ESP_OK || state == ESP_OTA_IMG_PENDING_VERIFY))
        err = ESP_FAIL;
    if (err == ESP_OK) {
        if (s_confirm_err != ESP_OK) ESP_LOGW(TAG, "confirmation went through after earlier failure");
        s_confirm_err = ESP_OK;
        ESP_LOGW(TAG, "image on '%s' confirmed -- rollback cancelled", run->label);
    } else {
        /* Callers must NOT treat this as confirmed: the previous firmware
         * returns at the next restart until an attempt succeeds. */
        if (s_confirm_err != err)
            ESP_LOGE(TAG, "mark_app_valid failed: %s -- image still UNCONFIRMED, "
                          "it is reverted at the next restart", esp_err_to_name(err));
        s_confirm_err = err;
    }
    return err;
}

/* Probation timer. ota_mark_app_valid() used to be called straight after
 * captive_start() -- before the Modbus, MQTT and WireGuard tasks existed and
 * before WiFi had an IP. A build that panics two seconds into runtime was
 * therefore already confirmed and boot-looped forever, which is exactly what
 * the rollback was built to catch. Now the image is confirmed once the device
 * has been up for a while AND is reachable (STA has an IP, or the SoftAP
 * fallback is up -- the AP comes after 20 s without STA, so a router outage
 * still confirms a good build). Whatever happens, confirm after ten minutes:
 * a UI-only device is still rescuable over USB, and never confirming would
 * revert a good image at the next power cut.
 *
 * Time and WiFi alone were too generous, though: a build whose control tasks
 * never started (no memory for the energy manager's mutex or task, the RS485
 * buses, the HTTP server that carries /ota) answered on the network and was
 * confirmed as working. So the LOCAL start results count as well:
 *  - what app_main reports through ota_note_start_failure(), and
 *  - the energy manager task having been round its loop at least once.
 * Local facts only. A silent inverter, an unplugged RS485 line, no time
 * server, no prices, no MQTT broker are none of this firmware's doing and
 * never fail the probation. */
/* OTA_CONFIRM_MIN_S / OTA_CONFIRM_MAX_S and the decision: ota_probation.h */
#define OTA_CONFIRM_TICK_MS 5000
static esp_timer_handle_t s_confirm_timer;
static bool               s_revert_started;

void ota_note_start_failure(const char *what)
{
    if (!what || !what[0]) return;
    size_t n = strlen(s_start_fail);
    if (n + 1 < sizeof(s_start_fail))
        snprintf(s_start_fail + n, sizeof(s_start_fail) - n, "%s%s", n ? "," : "", what);
    ESP_LOGE(TAG, "local start failure: %s", what);
}

static void confirm_timer_cb(void *arg)
{
    (void)arg;
    if (s_revert_started) return;
    ota_prob_in_t in;
    prob_inputs(&in);
    ota_prob_t d = ota_prob_decide(&in);
    if (d == OTA_PROB_NONE) {
        esp_timer_stop(s_confirm_timer);           /* nothing (left) to confirm */
        return;
    }
    if (d == OTA_PROB_WAIT) return;

    if (d == OTA_PROB_CONFIRM) {
        /* Not reachable at the deadline is a router that is off or out of
         * reach -- the radio itself came up, or "wifi_init" / "wifi_worker"
         * would be on record and this branch not taken. */
        if (s_confirm_err == ESP_OK)
            ESP_LOGW(TAG, "probation over after %llds (%s, wifi start %s, local start ok) -- "
                          "confirming image", (long long)in.up_s,
                     in.reachable ? "reachable" : "not reachable: router off?",
                     wifi_mgr_start_name(wifi_mgr_start_result()));
        /* Stop only once it IS confirmed. A failed attempt used to stop the
         * timer just the same: nobody tried again, and the image stayed on
         * probation while the log said "confirming". */
        if (!ota_confirm_retry(ota_mark_app_valid() == ESP_OK))
            esp_timer_stop(s_confirm_timer);
        return;
    }

    if (!s_probation_failed) {
        s_probation_failed = true;
        ota_em_t em = ota_prob_em(&in);
        if (em == OTA_EM_STUCK)   ota_note_start_failure("energy_mgr_stuck");
        if (em == OTA_EM_MISSING && !strstr(s_start_fail, "energy_mgr"))
            ota_note_start_failure("energy_mgr_not_started");
        ESP_LOGE(TAG, "probation FAILED after %llds: %s -- image NOT confirmed; the "
                      "previous firmware returns at the next restart", (long long)in.up_s, s_start_fail);
    }
    /* Deliberately PASSIVE: the image stays unconfirmed and the bootloader
     * goes back to the previous firmware at the next restart. No restart of
     * our own -- this device regulates a plant, and a start routine that
     * reports a failure for a reason of the installation (not of the image)
     * must not be able to make the device reboot itself after every update.
     * GET /ota shows start_fail / probation_failed; POST /ota/rollback goes
     * back at once. */
    s_revert_started = true;
    esp_timer_stop(s_confirm_timer);
}

void ota_arm_confirm(void)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    esp_ota_img_states_t   state;
    if (!run || esp_ota_get_state_partition(run, &state) != ESP_OK ||
        state != ESP_OTA_IMG_PENDING_VERIFY) {
        return;                                    /* USB-flashed or already confirmed */
    }
    ESP_LOGW(TAG, "image on '%s' is on probation -- confirming after %d s when reachable, "
                  "%d s at the latest", run->label, OTA_CONFIRM_MIN_S, OTA_CONFIRM_MAX_S);
    const esp_timer_create_args_t args = {
        .callback = confirm_timer_cb,
        .name     = "ota_confirm",
    };
    bool created = esp_timer_create(&args, &s_confirm_timer) == ESP_OK;
    bool started = created &&
                   esp_timer_start_periodic(s_confirm_timer, (uint64_t)OTA_CONFIRM_TICK_MS * 1000) == ESP_OK;
    const char *fail = ota_arm_failure(created, started);
    if (fail) {
        /* No timer, no start check. That is not a reason to call the image
         * good (it used to be confirmed right here): it is a failed start.
         * The image stays unconfirmed, the previous firmware returns at the
         * next restart, GET /ota says why. */
        ota_note_start_failure(fail);
        s_probation_failed = true;
        s_revert_started   = true;
        ESP_LOGE(TAG, "start check could not be armed -- image NOT confirmed");
    }
}

void ota_register_routes(httpd_handle_t server)
{
    httpd_uri_t info     = { .uri = "/ota",          .method = HTTP_GET,  .handler = ota_info_handler };
    httpd_uri_t post     = { .uri = "/ota",          .method = HTTP_POST, .handler = ota_post_handler };
    httpd_uri_t repair   = { .uri = "/ota/repair",   .method = HTTP_POST, .handler = ota_repair_handler };
    httpd_uri_t fs       = { .uri = "/ota/fs",       .method = HTTP_POST, .handler = ota_fs_handler };
    httpd_uri_t reboot   = { .uri = "/ota/reboot",   .method = HTTP_POST, .handler = ota_reboot_handler };
    httpd_uri_t rollback = { .uri = "/ota/rollback", .method = HTTP_POST, .handler = ota_rollback_handler };
    httpd_uri_t recovery = { .uri = "/recovery",     .method = HTTP_GET,  .handler = recovery_page_handler };
    httpd_uri_t coredump = { .uri = "/coredump",     .method = HTTP_GET,  .handler = coredump_handler };
    httpd_register_uri_handler(server, &info);
    httpd_register_uri_handler(server, &coredump);
    httpd_register_uri_handler(server, &post);
    httpd_register_uri_handler(server, &repair);
    httpd_register_uri_handler(server, &fs);
    httpd_register_uri_handler(server, &reboot);
    httpd_register_uri_handler(server, &rollback);
    httpd_register_uri_handler(server, &recovery);
}
