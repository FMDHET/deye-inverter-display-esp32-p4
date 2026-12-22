#pragma once

/* The list of saved WiFi networks and how it is kept in NVS -- without the
 * radio around it, so it runs in the host tests (test/test_wifi_creds.c).
 * wifi_mgr.c owns the one instance and does everything that needs esp_wifi.
 *
 * Two generations of storage exist. Devices that once knew a single network
 * have it under "wifi/sta_ssid" + "sta_psk" (legacy); since then there is the
 * list blob "wifi/stalist". The legacy entry is taken over when the list is
 * empty. That take-over used to leave the legacy keys in place, and deleting
 * the last network removed only the list: at the next start the list was
 * empty again, the legacy entry was still there, and the network the operator
 * had just deleted was back -- with its password. So:
 *  - a take-over that could be stored ENDS the migration (legacy keys erased;
 *    every firmware that knows the list reads the list first, so going back
 *    to an older one loses nothing),
 *  - an empty list always erases the legacy entry as well,
 *  - and every storage error is returned instead of swallowed, with the list
 *    in RAM put back to what is actually stored.
 */

#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include "esp_err.h"
#include "nvs_store.h"

/* A saved STA credential. Up to WIFI_MGR_MAX_CREDS are remembered; the device
 * connects to whichever one is reachable. The blob in NVS is an array of
 * these: the layout must not change. */
#define WIFI_MGR_MAX_CREDS 10
typedef struct {
    char ssid[33];
    char psk[65];
} wifi_cred_t;

typedef struct {
    wifi_cred_t c[WIFI_MGR_MAX_CREDS];
    int         n;
} wifi_creds_t;

static inline int wifi_creds_find(const wifi_creds_t *l, const char *ssid)
{
    if (!ssid) return -1;
    for (int i = 0; i < l->n; i++)
        if (strncmp(l->c[i].ssid, ssid, sizeof(l->c[i].ssid)) == 0) return i;
    return -1;
}

/* Store the list as it is in RAM. An empty list also covers the legacy entry
 * -- that one first: if it cannot be erased nothing has changed yet, and the
 * caller can put its RAM copy back and say so. */
static inline esp_err_t wifi_creds_save(const wifi_creds_t *l)
{
    if (l->n > 0)
        return nvs_store_set_wifi_list(l->c, (size_t)l->n * sizeof(wifi_cred_t));
    esp_err_t e = nvs_store_clear_sta();
    if (e != ESP_OK) return e;
    return nvs_store_clear_wifi_list();
}

/* Read the list at start. Returns true when the legacy entry was taken over
 * in this call (for the log). A take-over that cannot be stored still counts
 * for this session -- the device must get online -- and is tried again at
 * the next start, because the legacy keys then stay where they are. */
static inline bool wifi_creds_load(wifi_creds_t *l)
{
    size_t len = sizeof(l->c);
    memset(l, 0, sizeof(*l));
    if (nvs_store_get_wifi_list(l->c, &len) == ESP_OK && len >= sizeof(wifi_cred_t)) {
        l->n = (int)(len / sizeof(wifi_cred_t));
        if (l->n > WIFI_MGR_MAX_CREDS) l->n = WIFI_MGR_MAX_CREDS;
        for (int i = 0; i < l->n; i++) {            /* a damaged blob: no overrun */
            l->c[i].ssid[sizeof(l->c[i].ssid) - 1] = '\0';
            l->c[i].psk[sizeof(l->c[i].psk) - 1]   = '\0';
        }
        /* Taken over by a firmware that left the legacy keys behind: finish
         * that migration now, so a stale password does not stay in flash. */
        if (nvs_store_has_sta()) nvs_store_clear_sta();
        return false;
    }
    memset(l, 0, sizeof(*l));

    char ssid[33] = { 0 }, psk[65] = { 0 };
    if (nvs_store_get_sta(ssid, sizeof(ssid), psk, sizeof(psk)) != ESP_OK || !ssid[0])
        return false;
    strncpy(l->c[0].ssid, ssid, sizeof(l->c[0].ssid) - 1);
    strncpy(l->c[0].psk,  psk,  sizeof(l->c[0].psk)  - 1);
    l->n = 1;
    /* Stored in the list -> the migration is over, the legacy keys go. Should
     * erasing them fail, the list is no longer empty at the next start, so
     * they are not read again; deleting the last network retries the erase. */
    if (wifi_creds_save(l) == ESP_OK) nvs_store_clear_sta();
    return true;
}

/* Add a network or change the password of a saved one, and store the list.
 * ESP_ERR_NO_MEM: list full and the name is new. Any other error: the store
 * refused -- the list in RAM is back to what it was. */
static inline esp_err_t wifi_creds_put(wifi_creds_t *l, const char *ssid, const char *psk)
{
    if (!ssid || !ssid[0]) return ESP_ERR_INVALID_ARG;
    int  idx   = wifi_creds_find(l, ssid);
    bool added = idx < 0;
    if (added) {
        if (l->n >= WIFI_MGR_MAX_CREDS) return ESP_ERR_NO_MEM;
        idx = l->n;
    }
    wifi_cred_t old = l->c[idx];
    memset(&l->c[idx], 0, sizeof(l->c[idx]));
    strncpy(l->c[idx].ssid, ssid, sizeof(l->c[idx].ssid) - 1);
    strncpy(l->c[idx].psk, psk ? psk : "", sizeof(l->c[idx].psk) - 1);
    if (added) l->n++;

    esp_err_t e = wifi_creds_save(l);
    if (e != ESP_OK) {
        if (added) { l->n--; memset(&l->c[idx], 0, sizeof(l->c[idx])); }
        else       l->c[idx] = old;
    }
    return e;
}

/* Forget a network and store the list; the last one takes the legacy entry
 * with it. ESP_ERR_NOT_FOUND: no such name. Any other error: the store
 * refused -- the network is still in the list, in RAM as in flash. */
static inline esp_err_t wifi_creds_remove(wifi_creds_t *l, const char *ssid)
{
    int idx = wifi_creds_find(l, ssid);
    if (idx < 0) return ESP_ERR_NOT_FOUND;
    wifi_cred_t gone = l->c[idx];
    for (int i = idx; i < l->n - 1; i++) l->c[i] = l->c[i + 1];
    l->n--;
    memset(&l->c[l->n], 0, sizeof(l->c[l->n]));

    esp_err_t e = wifi_creds_save(l);
    if (e != ESP_OK) {
        for (int i = l->n; i > idx; i--) l->c[i] = l->c[i - 1];
        l->c[idx] = gone;
        l->n++;
    }
    return e;
}

/* Forget everything, legacy entry included. On an error the list in RAM is
 * left alone: what could not be erased is still shown. */
static inline esp_err_t wifi_creds_clear(wifi_creds_t *l)
{
    esp_err_t e = nvs_store_clear_sta();
    if (e == ESP_OK) e = nvs_store_clear_wifi_list();
    if (e == ESP_OK) memset(l, 0, sizeof(*l));
    return e;
}
