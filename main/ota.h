#pragma once

/* Over-the-air firmware update via HTTP.
 *
 *   GET  /ota          -> JSON: version, build, fs_build, running/target slot,
 *                         uptime, reset reason, heap and DMA pool figures
 *   POST /ota          -> raw deye_display.bin in the body; header is checked, then
 *                         written to the inactive OTA slot; device reboots into it
 *                         (refused with 409 while the RUNNING image is unconfirmed
 *                         and its start check has failed or is not through)
 *   POST /ota/repair   -> the same upload as the explicit repair of such a
 *                         firmware: confirms the running image first and so
 *                         GIVES UP the automatic return to the previous one
 *   POST /ota/fs       -> raw storage.bin (SPIFFS); remounted live, no reboot
 *   POST /ota/reboot   -> restart
 *   POST /ota/rollback -> boot the other slot and restart
 *   GET  /recovery     -> stand-alone rescue page (embedded, needs no assets)
 *
 * Flash over WiFi straight from the build output (the Expect: header avoids a
 * 1 s stall -- esp_http_server never answers 100-continue):
 *   curl -H 'Expect:' --data-binary @build/deye_display.bin http://<ip>/ota
 *
 * NOTE: no authentication -- intended for a trusted local/dev network. Add a
 * token check before exposing the device more widely.
 */

#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Register the GET/POST /ota routes on an existing HTTP server (:80). */
void ota_register_routes(httpd_handle_t server);

/* Confirm the running image so the bootloader keeps it (no-op unless it is
 * awaiting verification). Call once the device is remotely rescuable again --
 * see the comment on the implementation for why that is the criterion.
 * ESP_OK: confirmed, or there was nothing to confirm. Anything else: the
 * image is still UNCONFIRMED and must not be treated as confirmed. */
esp_err_t ota_mark_app_valid(void);

/* Start the probation timer for a freshly OTA'd image: confirms it via
 * ota_mark_app_valid() once the device has been up for a minute and is
 * reachable (STA has an IP or the SoftAP is up), or after ten minutes at the
 * latest -- provided the local start is in order (ota_probation.h). A timer
 * that cannot be created is itself a start failure, not a confirmation.
 * No-op for USB-flashed or already confirmed images. */
void ota_arm_confirm(void);

/* app_main reports a LOCAL start step that failed (a task, a mutex, the HTTP
 * server -- not a missing inverter, router or time server). A freshly
 * installed image with such a failure is not confirmed and goes back to the
 * previous one; on an already confirmed image it is only shown in GET /ota
 * ("start_fail"). `what`: a short fixed name without quotes. */
void ota_note_start_failure(const char *what);

#ifdef __cplusplus
}
#endif
