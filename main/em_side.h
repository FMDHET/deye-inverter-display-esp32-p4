#pragma once

/* Room next to the quarter-hour record (em_hist.h) for what its 32 bytes no
 * longer hold, and for the day results of the savings table (em_savings.h).
 *
 * Why not in the record itself: every byte and every spare bit of it is in
 * use, and an older firmware must keep reading it -- the operator can always
 * go back. Why not NVS: that partition is 24 kB for everything (WiFi, MQTT,
 * all settings); 400 day results alone would need more entries than it has.
 *
 * So: a flash area of its own BEHIND the last partition (0xC00000, 1.125 MB
 * of the 4 MB the 16 MB chip has left), registered at runtime exactly like
 * "loadhist" and "emhist" on OTA-only devices. The partition table does not
 * change, older firmware never looks there, and nothing here is needed to
 * read the main record: without the area (registration fails) everything it
 * would hold simply reads "not recorded".
 *
 * Two append-only rings of checksummed records, each found by its time:
 *
 *   ES_RING_SLOT  32-byte records, one per quarter hour, 1 MB: 32768 slots
 *                 (~340 days, as many as the main record keeps). Written
 *                 when a slot ends; a 4 kB sector is erased every 32 h, each
 *                 sector once in ~340 days.
 *   ES_RING_DAY   128-byte records, one per closed day, 128 kB: 1024 days
 *                 (at least 992 after the wrap). A sector is erased every
 *                 32 days, each one once in ~2.8 years.
 *
 * A record is header (magic, format, payload version, write order, time),
 * payload and checksum. The payload belongs to the caller: `pver` says how to
 * read it, a reader skips versions it does not know. A record cut short by a
 * power loss fails its checksum and is skipped.
 *
 * RAM: a 4 kB sector buffer and the per-sector time index (2.3 kB) in PSRAM;
 * a mutex and ~100 bytes of state in internal RAM. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ES_RING_SLOT   0
#define ES_RING_DAY    1
#define ES_RINGS       2

#define ES_SLOT_PAYLOAD  16      /* bytes a caller can store per record */
#define ES_DAY_PAYLOAD   112

/* Find or register the area and scan both rings. Safe to call again. */
esp_err_t em_side_init(void);

/* Append a record for time `t` (unix). len <= the ring's payload size; the
 * rest is stored as zero. */
esp_err_t em_side_put(int ring, int64_t t, uint8_t pver, const void *payload, size_t len);

/* Every record with t0 <= t < t1, NEWEST WRITTEN FIRST -- of a time stored
 * twice (clock set back) the caller keeps the first it sees. Called with the
 * module's lock held: the callback must not call back in here. Returns the
 * number of records passed. */
typedef void (*es_cb_t)(int64_t t, uint8_t pver, const uint8_t *payload, void *ctx);
int em_side_each(int ring, int64_t t0, int64_t t1, es_cb_t cb, void *ctx);

/* Records stored in a ring, and the time of the oldest (0 = none). */
int em_side_count(int ring, int64_t *oldest);

#ifdef __cplusplus
}
#endif
