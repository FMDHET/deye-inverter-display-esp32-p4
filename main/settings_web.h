#pragma once

/* GET /api/cfg and POST /api/cfg/<section>: the on-screen settings over HTTP
 * (see settings_web.c). */

#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

void settings_web_register(httpd_handle_t server);

#ifdef __cplusplus
}
#endif
