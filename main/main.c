#include "display.h"
#include "touch.h"
#include "lvgl_port.h"
#include "nvs_store.h"
#include "assets_fs.h"
#include "build_info.h"
#include "fonts.h"
#include "ui_flow.h"
#include "ui_settings.h"
#include "wifi_mgr.h"
#include "captive.h"
#include "web_mirror.h"
#include "ota.h"
#include "modbus_tcp.h"
#include "modbus_rtu.h"
#include "modbus_gw.h"
#include "deye_ctrl.h"
#include "eff_sweep.h"
#include "em_cfg.h"
#include "energy_mgr.h"
#include "mqtt_fwd.h"
#include "ntp_client.h"
#include "wg_client.h"
#include "applog.h"

#include "esp_err.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "deye-display";

/* C6 slave firmware upgraded to 2.12.8 (matches the esp_hosted host), so
 * WiFi init no longer reboot-loops. Enabled. */
#define DEYE_ENABLE_WIFI 1

void app_main(void)
{
    /* First thing after the banner: catch the log in RAM so GET /log can show a
     * boot. Anything before this line only ever reaches the UART. */
    applog_init();

    ESP_LOGI(TAG, "Deye-Display booting on ESP32-P4");
    ESP_LOGI(TAG, "Firmware build %s  (#%d, %s)",
             DEYE_BUILD_VERSION_FULL, DEYE_BUILD_NUMBER, DEYE_BUILD_TIMESTAMP);

    /* No ESP_ERROR_CHECK and no erase: a partition this firmware cannot
     * open keeps its data (the undo records of both inverters are in there),
     * and the device comes up on defaults in the store's recovery state --
     * see nvs_store.c. It is a failed start for a new image, and the control
     * code asks nvs_store_degraded() before it sends anything on its own. */
    esp_err_t nvs_err = nvs_store_init();
    if (nvs_err != ESP_OK) {
        ESP_LOGE(TAG, "NVS: %s (%s) -- recovery state, nothing erased",
                 esp_err_to_name(nvs_err), nvs_store_degraded_reason());
        ota_note_start_failure("nvs");
    }

    /* Mount the versioned asset FS and confirm it was flashed in lockstep
     * with this firmware (same build number). Non-fatal if absent. */
    assets_fs_mount();
    int fs_build = assets_fs_build_number();
    if (fs_build == DEYE_BUILD_NUMBER) {
        ESP_LOGI(TAG, "Filesystem build matches firmware (#%d)", fs_build);
    } else if (fs_build < 0) {
        ESP_LOGW(TAG, "Filesystem build unavailable (asset image not flashed?)");
    } else {
        ESP_LOGE(TAG, "BUILD MISMATCH: firmware #%d but filesystem #%d "
                      "-- reflash so FW + FS + UI agree",
                 DEYE_BUILD_NUMBER, fs_build);
    }

    esp_lcd_panel_handle_t    panel = NULL;
    esp_lcd_panel_io_handle_t io    = NULL;
    ESP_ERROR_CHECK(display_init(&panel, &io));

    /* Touch is optional. ESP_ERROR_CHECK here turned a GT911 that did not
     * answer (loose connector, wrong I2C address) into a panic BEFORE LVGL and
     * WiFi came up -- and since the rollback then boots the identical code, an
     * endless loop with a black screen and no way to reach the device. The
     * web mirror injects its own pointer, so the device stays usable and
     * repairable without touch. */
    esp_lcd_touch_handle_t tp = NULL;
    if (touch_init(&tp) != ESP_OK) {
        ESP_LOGE(TAG, "touch controller unavailable -- continuing without touch");
        tp = NULL;
    }

    ESP_ERROR_CHECK(app_lvgl_start(panel, io, tp));

    if (app_lvgl_lock(-1)) {
        fonts_init();                 /* tiny-ttf fonts (umlauts) before UI */
        ui_flow_create();
        ui_flow_set_fs_build(fs_build);
        app_lvgl_unlock();
    }
    /* NOTE: ui_settings_create() is deliberately built LATER (after the backend
     * *_start() calls below), so its config tabs render from the loaded NVS
     * config instead of empty caches. */

    /* WiFi via the on-module C6 (ESP-Hosted). Brings up STA from saved
     * credentials, with AP fallback. Once WiFi is up we start the captive
     * portal so a phone joining the SoftAP is auto-redirected to the WLAN
     * setup page. */
    esp_err_t err;
#if DEYE_ENABLE_WIFI
    err = wifi_mgr_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wifi_mgr_init failed: %s", esp_err_to_name(err));
        /* A failure of THIS start, not a router that is off: on record, so a
         * new image is not confirmed after ten minutes as if only the network
         * were missing. Nothing below this branch exists either -- no HTTP
         * server, and no energy manager, which also means no automatic undo
         * at the Fronius; that gets its own name on the record. */
        ota_note_start_failure("wifi_init");
        ota_note_start_failure("energy_mgr_not_started");
        /* No network -- but the RS485 side must run regardless: the Eastron
         * emulation is the inverter's meter. */
        err = modbus_rtu_start();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "modbus_rtu_start failed: %s", esp_err_to_name(err));
            ota_note_start_failure("modbus_rtu");
        }
        deye_ctrl_start();
        if (!deye_ctrl_started()) ota_note_start_failure("deye_ctrl");
    } else {
        /* Radio up, but the task that reconnects and opens the fallback AP
         * is missing: reachable now, gone for good after the first drop. */
        if (wifi_mgr_start_result() == WIFI_MGR_START_NO_WORKER)
            ota_note_start_failure("wifi_worker");
        /* Live web mirror of the display (MJPEG stream + touch) and the
         * captive portal that auto-opens it when joining the SoftAP. */
        err = web_mirror_init(panel);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "web_mirror_init failed: %s", esp_err_to_name(err));
        }
        err = captive_start();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "captive_start failed: %s", esp_err_to_name(err));
            ota_note_start_failure("http_server");   /* carries /ota itself */
        }
        /* Poll the Deye inverter over Modbus-TCP and feed the energy-flow UI. */
        err = modbus_tcp_start();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "modbus_tcp_start failed: %s", esp_err_to_name(err));
            ota_note_start_failure("modbus_tcp");
        }
        /* Modbus-RTU: emulate an Eastron meter for the Deye + read the Deye.
         * Deliberately AFTER wifi_mgr_init: started before it, the slave bus
         * never saw a single request from the inverter (2026-09-08). */
        err = modbus_rtu_start();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "modbus_rtu_start failed: %s", esp_err_to_name(err));
            ota_note_start_failure("modbus_rtu");
        }
        deye_ctrl_start();   /* async writer task (needs modbus_rtu running) */
        if (!deye_ctrl_started()) ota_note_start_failure("deye_ctrl");
        eff_sweep_init();    /* efficiency sweep, idle until started from /deye */
        em_cfg_init();       /* energy manager settings (Energie tab)          */
        {   /* the PV planes find their measuring devices in the list (em_cfg.h) */
            mb_dev_cfg_t *d = calloc(MB_MAX_DEVICES, sizeof(*d));
            uint32_t id[MB_MAX_DEVICES];
            if (d) {
                int n = modbus_tcp_get_devices(d, MB_MAX_DEVICES);
                mb_dev_ids(d, n, id);
                em_cfg_devs_changed(id, n, -1, NULL);
                free(d);
            }
        }
        em_mgr_start();      /* energy manager task: feeds, plan, actions      */
        if (!em_mgr_started(0)) ota_note_start_failure("energy_mgr");
        /* Modbus-TCP <-> RTU bridge: serve the RS485 buses (i.e. the Deye's
         * registers) to LAN clients on port 502. Needs modbus_rtu running. */
        err = modbus_gw_start();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "modbus_gw_start failed: %s", esp_err_to_name(err));
        }
        /* MQTT forwarding (+ HA discovery). */
        err = mqtt_fwd_start();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "mqtt_fwd_start failed: %s", esp_err_to_name(err));
        }
        /* SNTP time sync for the on-screen clock. */
        err = ntp_start();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "ntp_start failed: %s", esp_err_to_name(err));
        }
        /* WireGuard VPN client (brings up the tunnel after NTP syncs). */
        err = wg_start();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "wg_start failed: %s", esp_err_to_name(err));
        }
    }
    /* A freshly OTA'd image runs on probation. It is confirmed once the device
     * has been up a while and is reachable over the network -- not here, where
     * nothing has run yet -- and after ten minutes regardless when only the
     * router is missing. A WiFi init that FAILED is on the record above and
     * keeps the image unconfirmed. See ota.c / ota_probation.h. */
    ota_arm_confirm();
#else
    ESP_LOGW(TAG, "WiFi disabled");
    /* No network by design, so there is no remote-rescue milestone to wait for.
     * Confirm immediately, otherwise every USB-flashed debug build would be
     * reverted by the bootloader on its second boot. */
    ota_mark_app_valid();
#endif

    /* Build the settings UI now -- AFTER every backend *_start() has run its
     * load_cfg(), so each config tab (Mod TCP/RTU, MQTT, Zeit, VPN, WLAN)
     * renders from the persisted NVS config instead of an empty backend cache.
     * Building it before the loads made saved settings look like they "didn't
     * persist", and saving the empty tab would then overwrite NVS. */
    if (app_lvgl_lock(-1)) {
        ui_settings_create();
        app_lvgl_unlock();
    }

    ESP_LOGI(TAG, "Phase 2 up");

    while (true) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
