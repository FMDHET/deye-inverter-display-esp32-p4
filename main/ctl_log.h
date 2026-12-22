#pragma once

/* The last control decisions, in RAM.
 *
 * "Why did it charge at 03:15?" used to be answerable only with a serial
 * console attached at 03:15. Every module that changes what a battery does
 * (deye_ctrl, the energy manager, the Fronius storage control) leaves one line
 * here when its STATE changes -- never per poll cycle. A small ring, lost at a
 * restart on purpose: it explains the running system, the flash history
 * (em_hist) keeps the long view. Read by GET /api/ctl/log. */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CTL_LOG_N     48
#define CTL_LOG_SRC   16
#define CTL_LOG_TEXT  112

typedef struct {
    int64_t  t;                    /* unix time, 0 while the clock is not set */
    uint32_t up_s;                 /* uptime, always valid                    */
    uint32_t no;                   /* running number since boot (1 = first)   */
    char     src[CTL_LOG_SRC];     /* who: "Display", "Ladeplan", "Deye", ... */
    char     text[CTL_LOG_TEXT];   /* what and why, German                    */
} ctl_log_entry_t;

/* Add one line. Safe from any task; never blocks on I/O. */
void ctl_log(const char *src, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* Copy up to `max` entries, newest first. Returns the number copied. */
int  ctl_log_get(ctl_log_entry_t *out, int max);

#ifdef __cplusplus
}
#endif
