#pragma once

/* Modbus-TCP transaction trace.
 *
 * Every request the poll workers send (modbus_tcp.c, mb_read) and every
 * connection they open or drop becomes one record: when it went out, how long
 * the answer took, and what came back -- data, a timeout, a Modbus exception
 * (a gateway such as the Eltako ZGW answers 0x0B when the meter behind it is
 * silent), a frame meant for an earlier request, a closed connection. The
 * records go into a ring in PSRAM; per device there are counters and a latency
 * histogram, once for the running window and once since boot.
 *
 * Recording is always on and costs a few hundred nanoseconds under a spinlock.
 * What leaves the device is chosen separately (level + device mask): MQTT
 * (mqtt_fwd.c drains the ring on its own task, so a slow broker never holds up
 * a poll) and GET /api/mbtrace.
 *
 * Pure apart from the lock: host-tested in test/test_mb_trace.c. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MBT_DEVS      8         /* = MB_MAX_DEVICES                          */
#define MBT_RING      512       /* records kept (~32 B each, PSRAM)          */
#define MBT_SLOW_MS   500       /* an answer this late counts as notable     */
#define MBT_NO_DEV    0xFF

typedef enum { MBT_READ = 0, MBT_CONNECT, MBT_CLOSE } mbt_kind_t;

typedef enum {
    MBT_OK = 0,
    MBT_TIMEOUT,        /* no (complete) answer within the read timeout     */
    MBT_PEER_CLOSED,    /* the other side closed the connection             */
    MBT_SEND_FAIL,      /* request could not be sent                        */
    MBT_EXCEPTION,      /* Modbus exception, code in `exc`                  */
    MBT_BAD_FRAME,      /* not Modbus-TCP (protocol id / length)            */
    MBT_BAD_LEN,        /* answer of the wrong size                         */
    MBT_FOREIGN,        /* only answers to other requests arrived           */
    MBT_IO_ERR,         /* recv failed with another errno                   */
    MBT_CONN_FAIL,      /* connect refused / unreachable / timed out        */
    MBT_NO_SOCKET,      /* socket() failed: lwIP socket pool exhausted      */
    MBT_RES_COUNT
} mbt_res_t;

typedef enum {
    MBT_CL_NONE = 0,
    MBT_CL_READ_FAIL,   /* after a failed transaction                       */
    MBT_CL_RECONF,      /* device list changed / slot went idle             */
    MBT_CL_BORROWED,    /* a borrower (fronius_storage) reported it broken  */
} mbt_close_t;

typedef struct {
    uint32_t seq;       /* assigned by mbt_record, counts from 1            */
    int64_t  wall_ms;   /* epoch ms at send, 0 = clock not set yet          */
    uint32_t up_ms;     /* uptime ms at send                                */
    uint32_t gap_ms;    /* READ: since the previous request to this device  */
    uint16_t dur_ms;    /* send .. result (connect: the handshake)          */
    uint16_t tid;       /* MBAP transaction id                              */
    uint16_t addr, count;
    int16_t  err;       /* errno where it applies, else 0                   */
    uint8_t  dev;       /* device slot (connect/close: the socket's owner)  */
    uint8_t  kind;      /* mbt_kind_t                                       */
    uint8_t  res;       /* mbt_res_t                                        */
    uint8_t  unit, fc;
    uint8_t  exc;       /* Modbus exception code                            */
    uint8_t  skipped;   /* foreign frames read and dropped before ours      */
    uint8_t  reason;    /* mbt_close_t                                      */
} mbt_rec_t;

#define MBT_HIST 7      /* <50, <100, <200, <500, <1000, <2000, >=2000 ms   */

typedef struct {
    uint32_t start_up_ms;          /* window start                          */
    uint32_t req, ok, timeout, exc, other;
    uint32_t slow;                 /* ok, but >= MBT_SLOW_MS                */
    uint32_t conn_ok, conn_fail, no_socket, closes;
    uint32_t lat_min, lat_max;     /* ms, over answered requests            */
    uint64_t lat_sum;
    uint32_t hist[MBT_HIST];       /* answered requests by latency          */
    uint32_t fail_run, fail_run_max;   /* consecutive failed requests       */
    uint32_t last_ok_up;           /* uptime of the last good answer        */
    uint32_t gap_ok_max;           /* longest stretch without a good answer */
    uint32_t gap_req_max;          /* longest pause between two requests    */
    uint8_t  last_exc;
} mbt_stats_t;

typedef enum { MBT_LVL_OFF = 0, MBT_LVL_ERRORS, MBT_LVL_ALL } mbt_level_t;

/* Store one record: assigns seq, fills gap_ms for reads, updates both stats
 * sets of rec->dev. Records with dev == MBT_NO_DEV are dropped. */
void     mbt_record(mbt_rec_t *rec);

/* Copy records with seq > after, oldest first, at most max. *lost (optional)
 * = how many of those were already overwritten. Returns the count copied. */
int      mbt_since(uint32_t after, mbt_rec_t *out, int max, uint32_t *lost);
uint32_t mbt_last_seq(void);

/* Per-device stats. window: the running window (reset_window starts a new
 * one now), else since boot. False for an unknown device. */
bool     mbt_stats(int dev, bool window, bool reset_window, uint32_t now_up_ms, mbt_stats_t *out);

/* What leaves the device. level: mbt_level_t; mask: bit i = device i. */
void     mbt_set_cfg(uint8_t level, uint8_t mask);
void     mbt_get_cfg(uint8_t *level, uint8_t *mask);
/* Whether a record passes level + mask (ERRORS: anything not OK, answers
 * >= MBT_SLOW_MS, every connect and close). */
bool     mbt_wanted(const mbt_rec_t *r, uint8_t level, uint8_t mask);

const char *mbt_res_name(uint8_t res);
const char *mbt_kind_name(uint8_t kind);
const char *mbt_close_name(uint8_t reason);
/* Plain-language meaning of a Modbus exception code, or NULL. */
const char *mbt_exc_name(uint8_t exc);
/* "off" / "errors" / "all" <-> level; -1 for anything else. */
const char *mbt_level_name(uint8_t level);
int         mbt_level_parse(const char *s);

/* Device list for the mask: "*" or "all" = every device, else slot numbers
 * separated by commas ("0" / "0,4"). -1 for anything else. */
int         mbt_mask_parse(const char *s);

/* One record as a JSON object (no trailing newline). name/ip may be NULL and
 * must not need escaping (caller's job). Returns length, or -1 if it did not
 * fit. */
int  mbt_rec_json(const mbt_rec_t *r, const char *name, const char *ip,
                  char *buf, size_t cap);
/* Stats as a JSON object; extra (may be NULL) is appended verbatim inside the
 * object, e.g. "\"rssi\":-61". */
int  mbt_stats_json(int dev, const mbt_stats_t *s, uint32_t now_up_ms, const char *name,
                    const char *extra, char *buf, size_t cap);

/* Host tests only: forget everything. */
void mbt_reset_all(void);

#ifdef __cplusplus
}
#endif
