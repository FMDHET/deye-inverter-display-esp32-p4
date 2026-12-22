#include "ctl_log.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_attr.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

static portMUX_TYPE s_ctl_mux = portMUX_INITIALIZER_UNLOCKED;
static EXT_RAM_BSS_ATTR ctl_log_entry_t s_ctl_ring[CTL_LOG_N];
static uint32_t s_ctl_count;             /* entries ever written */

void ctl_log(const char *src, const char *fmt, ...)
{
    ctl_log_entry_t e;
    memset(&e, 0, sizeof(e));
    e.t    = (int64_t)time(NULL);
    e.up_s = (uint32_t)(esp_timer_get_time() / 1000000);
    snprintf(e.src, sizeof(e.src), "%s", src ? src : "");
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(e.text, sizeof(e.text), fmt, ap);
    va_end(ap);

    portENTER_CRITICAL(&s_ctl_mux);
    e.no = ++s_ctl_count;
    s_ctl_ring[(s_ctl_count - 1) % CTL_LOG_N] = e;
    portEXIT_CRITICAL(&s_ctl_mux);
}

int ctl_log_get(ctl_log_entry_t *out, int max)
{
    if (!out || max <= 0) return 0;
    int n = 0;
    portENTER_CRITICAL(&s_ctl_mux);
    uint32_t have = s_ctl_count < CTL_LOG_N ? s_ctl_count : CTL_LOG_N;
    for (uint32_t k = 0; k < have && n < max; k++)
        out[n++] = s_ctl_ring[(s_ctl_count - 1 - k) % CTL_LOG_N];
    portEXIT_CRITICAL(&s_ctl_mux);
    return n;
}
