#pragma once

/* Who holds the 16 lwIP sockets right now.
 *
 * The pool (CONFIG_LWIP_MAX_SOCKETS) is shared by both HTTP servers, the
 * Modbus-TCP poll workers, the Modbus bridge and its clients, MQTT and the
 * HTTPS fetches. When it runs dry everything that needs a new socket fails at
 * once -- web page, MQTT reconnect, a Modbus reconnect after one lost answer --
 * and nothing says who is holding them. This walks the socket numbers and
 * asks lwIP for each: type, local port, peer. Read-only, a few microseconds
 * per socket. */

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* {"used":14,"max":16,"s":[{"fd":50,"t":"tcp","l":80,"p":"192.168.177.5:51234","who":"web"},...]}
 * Returns the length, or -1 if it did not fit. */
int  sock_census_json(char *buf, size_t cap);

/* Ask for one log line with the same content; `why` (a string literal) says
 * what just failed. Only records the request -- cheap and safe on any stack:
 * the poll workers have 4 kB, and formatting the line there overflowed it
 * (core dump 2026-12-16, mb_w4). sock_census_poll() writes it. */
void sock_census_log(const char *why);

/* Write a requested line, at most every 30 s. Call from a task with room on
 * its stack (the MQTT task does, every 200 ms). */
void sock_census_poll(void);

#ifdef __cplusplus
}
#endif
