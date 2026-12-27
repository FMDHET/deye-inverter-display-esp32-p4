#include "modbus_tcp.h"
#include "sunspec_mppt.h"
#include "nvs_store.h"
#include "bat_cost.h"
#include "ui_flow.h"
#include "lvgl_port.h"
#include "deye_ctrl.h"
#include "modbus_rtu.h"
#include "sls_guard.h"
#include "ctl_log.h"
#include "energy_ctr.h"
#include "byd_energy.h"
#include "mb_trace.h"
#include "sock_census.h"
#include "pv_forecast.h"     /* the sun: is a silent inverter asleep or missing? */

#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <sys/time.h>
#include <time.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"

static const char *TAG = "modbus";

#define MB_FC03  0x03
#define MB_FC04  0x04

/* ---- Deye SG04LP3 (FC03) register map (Modbus Deye - MQTT HA project) ---- */
#define DEYE_HOT_START   586
#define DEYE_HOT_COUNT   53
#define DEYE_C2_START    644
#define DEYE_C2_COUNT    40
#define DEYE_BATT_VOLT   587    /* U16, 0.01 V (as modbus_rtu.c reads it) */
#define DEYE_BATT_SOC    588
#define DEYE_BATT_POWER  590    /* S16, +discharge/-charge */
#define DEYE_GRID_CT_TOT 619    /* S16 */
#define DEYE_LOAD_TOT    653    /* S16 */
#define DEYE_PV1         672
#define DEYE_PV2         673

/* ---- Eltako DSZ15/DSZ16 (FC04): total active power, signed int32 watts ----
 * Register 52 (0x0034); same address SDM630 uses for float32, but Eltako meters
 * encode it as an integer -- decode with words_to_i32, not words_to_f32. */
#define SDM630_PTOT_ADDR 0x0034
/* Per-phase block, SDM630 layout, all int32 on Eltako:
 *   0/2/4  = U L1..L3 (scale 100)   6/8/10 = I L1..L3 (scale 100)
 *   12/14/16 = P L1..L3 (scale 1, watts, + = import) */
#define ELTAKO_PH_ADDR   0x0000
#define ELTAKO_PH_COUNT  18
/* Energy counters: 72/73 = total import, 74/75 = total export, int32 x0.01 kWh. */
#define ELTAKO_EN_ADDR   0x0048
#define ELTAKO_EN_COUNT  4
/* Phases and total in ONE read, registers 0..53. The ZGW turns every request
 * into its own RS485 transaction and answers many of them only after 1-2 s
 * (trace of 2026-12-16: 473 requests, none lost, 318 slower than 500 ms), so
 * two reads per round was half the load for nothing -- and the total and the
 * phases came from two different moments. A meter that refuses the long block
 * (Modbus exception) is read the old way from then on, see s_el_split. */
#define ELTAKO_ALL_COUNT (SDM630_PTOT_ADDR + 2)

static modbus_tcp_status_t s_st;
static portMUX_TYPE        s_mux    = portMUX_INITIALIZER_UNLOCKED;
static volatile bool       s_reconf = true;

static mb_dev_cfg_t  s_devs[MB_MAX_DEVICES];
static int           s_dev_count;
static mb_dev_live_t s_live[MB_MAX_DEVICES];
static int           s_live_count;

/* Freshness of the grid (netz) value -- the ONLY value that drives the inverter
 * (via the RTU Eastron emulation's zero-export trick). A frozen grid_w fed into
 * that control loop once drove a 15 kW export runaway, so consumers that steer
 * the Deye must use modbus_tcp_grid_w_fresh() and refuse to act when it is
 * stale. Updated only on a fresh successful read of the grid source. */
static bool     s_have_grid_role; /* any enabled device has role GRID        */
/* The value the CONTROL path gets (modbus_tcp_grid_w_fresh -> RTU emulation,
 * SLS guard). Deliberately NOT s_st.grid_w: that one is the display value and
 * the aggregator also fills it from substitutes (the Deye's own CT input, see
 * agg_task). Feeding a substitute back into the control loop means the Deye
 * chases the number our own emulation just sent it. Written ONLY by a worker
 * that really read a device with role GRID. */
/* It lives in s_gc (mb_gridctl_t, modbus_tcp.h) together with the moment it
 * was received and the configuration generation it belongs to. s_gc.gen is
 * THE generation counter of this module: reconfigure_apply() bumps it, every
 * worker round carries the value it started with, and whatever comes back
 * under an older one is dropped (grid_publish, phases_store, worker_task). */
static mb_gridctl_t s_gc;
/* When s_gc last lost its value without getting a new one (reconfiguration,
 * another meter chosen; 0 = boot): modbus_tcp_grid_age_ms() counts from here
 * while there is no reading at all. */
static uint32_t     s_gc_inval_ms;

/* Grid meters side by side (mb_cmp_t, modbus_tcp.h). The ring lives in PSRAM
 * and is allocated the first time two grid meters are configured; s_cmp_of
 * maps a device slot onto its place in the ring (-1 = not compared). All
 * under s_mux. */
static mb_cmp_t *s_cmp;
static int8_t    s_cmp_of[MB_MAX_DEVICES];
static uint8_t   s_cmp_slot[MB_CMP_METERS];
static int       s_cmp_n;

/* Cached SunSpec layout per device. Walking the model list costs one Modbus
 * read per model and was redone for EVERY value on EVERY poll (50-100 reads per
 * Fronius per cycle -> ~30 s cycles with several inverters). The layout is fixed
 * per device, so discover it once (sunspec_discover) and cache the offsets;
 * steady-state polls then issue only the handful of value reads. */
typedef struct {
    bool     done;        /* discovery succeeded (base found)             */
    uint16_t base;        /* SunSpec base address                         */
    uint16_t inv_off;     /* AC power model data offset (0 = none)        */
    uint8_t  inv_float;   /* 0 = int model 101-103, 1 = float 111-113     */
    uint16_t soc_off;     /* storage model 124 data offset (0 = none)     */
    uint16_t mppt_off;    /* MPPT model 160 data offset (0 = none)        */
    uint16_t mppt_len;
    uint16_t mppt_pv;     /* modules that are PV (sunspec_mppt.h), bit i  */
    uint16_t meter_off;   /* meter model data offset (0 = none)           */
    uint8_t  meter_float; /* 0 = int model 201-204, 1 = float 211-214     */
    bool     bat_proven;  /* model 124 has delivered a SoC: this unit IS a
                           * hybrid with a battery (mb_fronius_split). Kept
                           * across a re-discovery of the same device.     */
} ss_cache_t;
static ss_cache_t s_ss[MB_MAX_DEVICES];
static bool       s_el_split[MB_MAX_DEVICES];   /* Eltako: block read refused */

/* Per-device phase snapshot, filled by poll_device() (Eltako, Fronius meter,
 * Fronius inverter). s_ph_ms is the ms timestamp of the last successful
 * per-phase read. s_grid_idx is the slot of the ACTIVE grid meter (the one
 * that steers, see modbus_tcp_grid_slot), cached so the control path can use
 * it without walking the list under the lock. */
static mb_phases_t s_ph[MB_MAX_DEVICES];
static uint32_t    s_ph_ms[MB_MAX_DEVICES];
static int         s_grid_idx = -1;      /* active GRID meter slot, -1 = none */

/* Per-device energy counters (Eltako), raw in 0.01 kWh (energy_ctr.h).
 * `try_ms` = last attempt, paces the reads to MB_ENERGY_POLL_MS. */
typedef struct {
    energy_ctr_t imp, exp;
    uint32_t     try_ms;
} en_slot_t;
static en_slot_t s_en[MB_MAX_DEVICES];

/* Deye supplied by the RTU master (modbus_rtu.c), if present. Carries a
 * timestamp so a value stops "ghosting" once the master stops refreshing it
 * (e.g. the Deye-read bus is switched off / set to slave) -- without an expiry
 * the last SoC+power stuck on the display forever. Generous (display-only, not
 * a control value) so normal RTU read jitter never flickers the node to "--";
 * still clears within a sensible window once the Deye-read bus truly stops. */
#define MB_RTU_DEYE_MAX_AGE_MS 20000
/* Under s_mux. Three states, not a flag (mb_rtu_deye_state_t): "no such
 * source" and "the poll failed" used to be the same `valid = false`, and the
 * second one then went into the house balance as 0 W. */
static mb_rtu_deye_t s_rtu_deye;

void modbus_tcp_set_rtu_deye(float w, float soc, bool valid)
{
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    portENTER_CRITICAL(&s_mux);
    s_rtu_deye.w   = w;
    s_rtu_deye.soc = soc;
    s_rtu_deye.st  = valid ? MB_RTU_DEYE_OK : MB_RTU_DEYE_NONE;
    if (valid) s_rtu_deye.ms = now;
    portEXIT_CRITICAL(&s_mux);
}

/* The Deye is read over RS485 and did not answer: unknown, not 0 W. */
void modbus_tcp_rtu_deye_failed(void)
{
    portENTER_CRITICAL(&s_mux);
    s_rtu_deye.st = MB_RTU_DEYE_FAILED;
    portEXIT_CRITICAL(&s_mux);
}

mb_rtu_deye_state_t modbus_tcp_rtu_deye_state(void)
{
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    portENTER_CRITICAL(&s_mux);
    mb_rtu_deye_state_t st = mb_rtu_deye_judge(&s_rtu_deye, now, MB_RTU_DEYE_MAX_AGE_MS);
    portEXIT_CRITICAL(&s_mux);
    return st;
}

/* Previous record sizes. Each layout is a byte-exact prefix of the next one:
 * devs4 = up to timeout_ms, devs5 = + name[24], devs6 (current) = + invert. */
#define MB_CFG_V4_SIZE 42
#define MB_CFG_V5_SIZE 66

int modbus_tcp_cfg_decode(const void *blob, size_t len, mb_dev_cfg_t *out, int max)
{
    size_t rec;
    if      (len % sizeof(mb_dev_cfg_t) == 0) rec = sizeof(mb_dev_cfg_t);
    else if (len % MB_CFG_V5_SIZE == 0)       rec = MB_CFG_V5_SIZE;
    else if (len % MB_CFG_V4_SIZE == 0)       rec = MB_CFG_V4_SIZE;
    else return -1;
    int n = (int)(len / rec);
    if (n > max) n = max;
    for (int i = 0; i < n; i++) {
        memset(&out[i], 0, sizeof(out[i]));
        memcpy(&out[i], (const uint8_t *)blob + (size_t)i * rec, rec);
    }
    return n;
}

/* Load the device list from NVS into a caller-owned buffer (NO shared state):
 * the result is committed into s_devs under the lock by reconfigure_apply(), so
 * the parallel workers always snapshot a consistent list. Returns the count. */
static int load_cfg_into(mb_dev_cfg_t *devs)
{
    memset(devs, 0, sizeof(mb_dev_cfg_t) * MB_MAX_DEVICES);
    uint8_t raw[MB_MAX_DEVICES * sizeof(mb_dev_cfg_t)];
    size_t len = sizeof(raw);
    int cnt = 0;

    if (nvs_store_get_mb_devices(raw, &len) == ESP_OK) {
        cnt = modbus_tcp_cfg_decode(raw, len, devs, MB_MAX_DEVICES);
        if (cnt < 0) {
            ESP_LOGE(TAG, "device list: %u bytes fit no known layout -- ignored",
                     (unsigned)len);
            cnt = 0;
        }
    } else {
        /* One-time migration from an older layout so the user keeps their
         * devices; newer fields stay zero (no name, sign not inverted). The old
         * key is not erased: a rollback finds the list it left behind. */
        static const char *const keys[] = { "devs5", "devs4" };
        for (size_t k = 0; k < sizeof(keys) / sizeof(keys[0]); k++) {
            len = sizeof(raw);
            if (nvs_store_get_mb_devices_legacy(keys[k], raw, &len) != ESP_OK) continue;
            int n = modbus_tcp_cfg_decode(raw, len, devs, MB_MAX_DEVICES);
            if (n <= 0) continue;
            cnt = n;
            nvs_store_set_mb_devices(devs, (size_t)n * sizeof(mb_dev_cfg_t));
            ESP_LOGW(TAG, "migrated %d device(s) from NVS layout %s", n, keys[k]);
            break;
        }
    }

    /* Clamp poll interval + timeout. */
    for (int i = 0; i < cnt; i++) {
        if (devs[i].poll_ms == 0) devs[i].poll_ms = MB_DEFAULT_POLL_MS;
        if (devs[i].poll_ms < MB_MIN_POLL_MS) devs[i].poll_ms = MB_MIN_POLL_MS;
        if (devs[i].poll_ms > MB_MAX_POLL_MS) devs[i].poll_ms = MB_MAX_POLL_MS;
        /* A control-critical role gets a tighter ceiling than the display-only
         * ones: its reading has an expiry date (MB_GRID_MAX_AGE_MS) and an
         * interval above that guarantees it is expired most of the time. The
         * clamp is here rather than only in the settings page so an imported
         * backup or a record from an older firmware is fixed up too. Say so in
         * the log -- a silently corrected setting is one the operator will set
         * again tomorrow. */
        if (is_ctrl_role(devs[i].role) && devs[i].poll_ms > MB_CRIT_MAX_POLL_MS) {
            ESP_LOGW(TAG, "%s (%s): poll %u ms is slower than the %u ms freshness "
                          "window -- clamped to %u ms",
                     devs[i].ip, modbus_tcp_role_name(devs[i].role),
                     (unsigned)devs[i].poll_ms, (unsigned)MB_GRID_MAX_AGE_MS,
                     (unsigned)MB_CRIT_MAX_POLL_MS);
            devs[i].poll_ms = MB_CRIT_MAX_POLL_MS;
        }
        if (devs[i].timeout_ms == 0) devs[i].timeout_ms = MB_DEFAULT_TIMEOUT_MS;
        if (devs[i].timeout_ms < MB_MIN_TIMEOUT_MS) devs[i].timeout_ms = MB_MIN_TIMEOUT_MS;
        if (devs[i].timeout_ms > MB_MAX_TIMEOUT_MS) devs[i].timeout_ms = MB_MAX_TIMEOUT_MS;
    }
    ESP_LOGI(TAG, "loaded %d Modbus device(s)", cnt);
    return cnt;
}

/* Compile-time guard: devs6 appends invert + a reserved byte to the 66-byte
 * devs5 layout -> 68. modbus_tcp_cfg_decode() tells the layouts apart by
 * length alone, which only works while no multiple of one record size up to
 * MB_MAX_DEVICES records equals a multiple of another. */
_Static_assert(sizeof(mb_dev_cfg_t) == MB_CFG_V5_SIZE + 2, "mb_dev_cfg_t layout");
_Static_assert(offsetof(mb_dev_cfg_t, name) == MB_CFG_V4_SIZE, "devs4 prefix");

/* --------------------------- socket + framing -------------------------- */

/* connect_ms bounds the TCP handshake (a slow datalogger needs more grace than
 * a single read), io_ms bounds each subsequent read/write. */
/* Connect with a bounded handshake. On failure `why` says what went wrong,
 * for the trace: MBT_NO_SOCKET (socket() refused -- the lwIP pool is full) or
 * MBT_CONN_FAIL, with the errno (ETIMEDOUT: no handshake in time). */
typedef struct { uint8_t res; int16_t err; } conn_why_t;

static int connect_timeout_why(const char *ip, uint16_t port, int connect_ms, int io_ms,
                               conn_why_t *why)
{
    why->res = MBT_CONN_FAIL; why->err = 0;
    int s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s < 0) { why->res = MBT_NO_SOCKET; why->err = (int16_t)errno; return -1; }
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
    if (inet_pton(AF_INET, ip, &a.sin_addr) != 1) { why->err = EINVAL; close(s); return -1; }
    int fl = fcntl(s, F_GETFL, 0);
    fcntl(s, F_SETFL, fl | O_NONBLOCK);
    int r = connect(s, (struct sockaddr *)&a, sizeof(a));
    if (r < 0 && errno != EINPROGRESS) { why->err = (int16_t)errno; close(s); return -1; }
    if (r < 0) {
        fd_set w; FD_ZERO(&w); FD_SET(s, &w);
        struct timeval tv = { .tv_sec = connect_ms / 1000, .tv_usec = (connect_ms % 1000) * 1000 };
        if (select(s + 1, NULL, &w, NULL, &tv) <= 0) { why->err = ETIMEDOUT; close(s); return -1; }
        int err = 0; socklen_t el = sizeof(err);
        getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &el);
        if (err) { why->err = (int16_t)err; close(s); return -1; }
    }
    fcntl(s, F_SETFL, fl);
    struct timeval to = { .tv_sec = io_ms / 1000, .tv_usec = (io_ms % 1000) * 1000 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &to, sizeof(to));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &to, sizeof(to));
    /* close() sends RST (no graceful FIN) -> the socket frees IMMEDIATELY with
     * NO TIME_WAIT. Critical here: a flaky inverter (connect storms / dropped
     * reads) would otherwise pile up TIME_WAIT sockets and exhaust the shared
     * LWIP pool, starving the HTTP servers. Safe for a polling Modbus client. */
    struct linger lg = { .l_onoff = 1, .l_linger = 0 };
    setsockopt(s, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
    return s;
}

/* 0 = all n bytes, else the trace result (MBT_PEER_CLOSED, MBT_TIMEOUT for
 * SO_RCVTIMEO running out, MBT_IO_ERR) with the errno in *err. */
static int recv_all(int s, uint8_t *buf, int n, int16_t *err, int *got_out)
{
    int got = 0;
    if (got_out) *got_out = 0;
    while (got < n) {
        int r = recv(s, buf + got, n - got, 0);
        if (r == 0) return MBT_PEER_CLOSED;
        if (r < 0) {
            *err = (int16_t)errno;
            return (errno == EAGAIN || errno == EWOULDBLOCK) ? MBT_TIMEOUT : MBT_IO_ERR;
        }
        got += r;
        if (got_out) *got_out = got;
    }
    return 0;
}

/* The poll sockets (defined with the workers below) and, per socket owner,
 * the device whose poll is running on it -- so a trace record of mb_read()
 * names the device even where several share one IP (Fronius unit 1 + 240). */
static int     s_sk[MB_MAX_DEVICES];
static uint8_t s_cur_dev[MB_MAX_DEVICES];
/* Whether the last failed read on an owner's socket left the STREAM intact:
 * a Modbus exception, an answer of the wrong size, or a timeout in which not
 * one byte of the answer arrived. Then the connection is as good as before
 * and the next request can go out on it -- a late answer carries the old
 * transaction id and is stepped over (mb_read_raw). Anything else (half a
 * frame, a closed or broken socket) means reconnect. */
static bool    s_stream_ok[MB_MAX_DEVICES];

static int owner_of(int sock)
{
    for (int i = 0; i < MB_MAX_DEVICES; i++)
        if (s_sk[i] == sock && sock >= 0) return i;
    return -1;
}

static uint8_t trace_dev_of(int sock)
{
    for (int i = 0; i < MB_MAX_DEVICES; i++)
        if (s_sk[i] == sock && sock >= 0) return s_cur_dev[i];
    return MBT_NO_DEV;
}

static int64_t wall_ms_now(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    if (tv.tv_sec < 1700000000) return 0;            /* clock not set yet */
    return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

static void trace_fill_time(mbt_rec_t *t, int64_t t0_us, int64_t wall0)
{
    int64_t d = (esp_timer_get_time() - t0_us) / 1000;
    t->up_ms   = (uint32_t)(t0_us / 1000);
    t->wall_ms = wall0;
    t->dur_ms  = (uint16_t)(d > 65535 ? 65535 : d);
}

/* Transaction id for the next request. Shared by all poll workers, which is
 * fine: it only has to tell CONSECUTIVE requests on ONE socket apart, and two
 * workers drawing the same number are on different sockets. */
static uint16_t next_tid(void)
{
    static uint16_t tid;
    return __atomic_add_fetch(&tid, 1, __ATOMIC_RELAXED);
}

/* Longest response we will frame: 1 byte count + 125 registers. */
#define MB_TCP_MAX_REGS   125
/* How many foreign frames to step over before giving up and reconnecting. */
#define MB_TCP_RESYNC     4

/* One FC03/FC04 read.
 *
 * The request used to carry a constant transaction id 0x0001 that nobody
 * checked on the way back, and the response was framed as a fixed 9 bytes
 * (MBAP + fc + byte count) -- which meant any answer that was not the shape we
 * expected left its body in the stream. The socket is kept open across polls,
 * so from then on every read returned the previous register block: the same
 * trap `rtu_drain()` guards on the two-wire side, where a late answer would
 * otherwise be handed to the next caller.
 *
 * Now the id counts up and is verified together with the unit id, and framing
 * follows the MBAP length field instead of an assumed size -- so a frame that
 * is not ours can be read to its end and dropped, and the next one examined. */
static int mb_read_raw(int s, uint8_t unit, uint8_t fc,
                       uint16_t addr, uint16_t count, uint16_t *out, mbt_rec_t *t,
                       bool *clean)
{
    *clean = false;
    if (count == 0 || count > MB_TCP_MAX_REGS) { t->res = MBT_BAD_LEN; return -3; }

    uint16_t tid = next_tid();
    t->tid = tid;
    uint8_t req[12] = {
        (uint8_t)(tid >> 8), (uint8_t)tid, 0x00, 0x00, 0x00, 0x06, unit, fc,
        (uint8_t)(addr >> 8), (uint8_t)addr,
        (uint8_t)(count >> 8), (uint8_t)count,
    };
    if (send(s, req, sizeof(req), 0) != (int)sizeof(req)) {
        t->res = MBT_SEND_FAIL; t->err = (int16_t)errno;
        return -1;
    }

    for (int attempt = 0; attempt < MB_TCP_RESYNC; attempt++) {
        uint8_t h[8];                       /* MBAP (7) + function code */
        int got = 0;
        int rr = recv_all(s, h, sizeof(h), &t->err, &got);
        if (rr) {
            t->res = (uint8_t)rr;
            *clean = (rr == MBT_TIMEOUT && got == 0);   /* silence, not half a frame */
            return -1;
        }

        /* Protocol id must be 0; the length field covers unit + PDU. Anything
         * else is not Modbus-TCP -- the stream is lost, let the caller
         * reconnect rather than hunt for a frame boundary. */
        if (h[2] || h[3]) { t->res = MBT_BAD_FRAME; return -4; }
        int plen = (h[4] << 8) | h[5];
        if (plen < 2 || plen > 2 + MB_TCP_MAX_REGS * 2) { t->res = MBT_BAD_FRAME; return -4; }

        int body = plen - 2;                /* bytes following the function code */
        uint8_t d[1 + MB_TCP_MAX_REGS * 2];
        if (body > 0 && (rr = recv_all(s, d, body, &t->err, NULL)) != 0) { t->res = (uint8_t)rr; return -1; }

        /* Not the answer to THIS request: fully consumed above, so drop it and
         * look at the next frame instead of mistaking it for ours. */
        if (((h[0] << 8) | h[1]) != tid || h[6] != unit) { t->skipped++; continue; }

        if (h[7] != fc) {                   /* exception, or a different function */
            t->res = MBT_EXCEPTION;
            t->exc = (h[7] == (fc | 0x80) && body >= 1) ? d[0] : 0;
            *clean = true;                  /* a whole frame, just not data */
            return -2;
        }
        if (body != 1 + count * 2 || d[0] != count * 2) { t->res = MBT_BAD_LEN; *clean = true; return -3; }
        for (int i = 0; i < count; i++)
            out[i] = (uint16_t)((d[1 + i * 2] << 8) | d[2 + i * 2]);
        t->res = MBT_OK;
        return 0;
    }
    t->res = MBT_FOREIGN;
    return -5;                              /* too many foreign frames */
}

/* mb_read_raw() plus a trace record (mb_trace.h) of what happened. */
static int mb_read(int s, uint8_t unit, uint8_t fc,
                   uint16_t addr, uint16_t count, uint16_t *out)
{
    mbt_rec_t t = { .kind = MBT_READ, .unit = unit, .fc = fc, .addr = addr, .count = count };
    int64_t wall0 = wall_ms_now();
    int64_t t0 = esp_timer_get_time();
    bool clean = false;
    int r = mb_read_raw(s, unit, fc, addr, count, out, &t, &clean);
    int own = owner_of(s);
    if (own >= 0) s_stream_ok[own] = (r == 0) || clean;
    trace_fill_time(&t, t0, wall0);
    t.dev = trace_dev_of(s);
    mbt_record(&t);                          /* drops MBT_NO_DEV itself */
    return r;
}

/* Open / drop the socket of owner slot `slot`, with a trace record each. */
static int sk_connect(int slot, const char *ip, uint16_t port, int connect_ms, int io_ms)
{
    conn_why_t why;
    int64_t wall0 = wall_ms_now();
    int64_t t0 = esp_timer_get_time();
    int sk = connect_timeout_why(ip, port, connect_ms, io_ms, &why);
    mbt_rec_t t = { .kind = MBT_CONNECT, .dev = (uint8_t)slot,
                    .res = sk >= 0 ? MBT_OK : why.res, .err = sk >= 0 ? 0 : why.err };
    trace_fill_time(&t, t0, wall0);
    mbt_record(&t);
    if (t.res == MBT_NO_SOCKET) sock_census_log("Modbus connect: no free socket");
    /* The worker retries every 3 s while a device is away: say it the first
     * time and then once a minute, the trace has every attempt. */
    static uint16_t fails[MB_MAX_DEVICES];
    if (sk >= 0) {
        if (fails[slot] > 1)
            ESP_LOGI(TAG, "connect %s:%u ok after %u failed attempts", ip, port, fails[slot]);
        fails[slot] = 0;
    } else if (fails[slot]++ % 20 == 0) {
        ESP_LOGW(TAG, "connect %s:%u failed (%s, errno %d)%s", ip, port,
                 mbt_res_name(t.res), why.err, fails[slot] > 1 ? ", still" : "");
    }
    return sk;
}

static void sk_close(int slot, uint8_t reason)
{
    if (s_sk[slot] < 0) return;
    close(s_sk[slot]);
    s_sk[slot] = -1;
    mbt_rec_t t = { .kind = MBT_CLOSE, .dev = (uint8_t)slot, .res = MBT_OK, .reason = reason,
                    .up_ms = (uint32_t)(esp_timer_get_time() / 1000), .wall_ms = wall_ms_now() };
    mbt_record(&t);
}

static float words_to_f32(uint16_t hi, uint16_t lo)
{
    uint32_t v = ((uint32_t)hi << 16) | lo;
    float f;
    memcpy(&f, &v, sizeof(f));
    return f;
}

/* Signed 32-bit integer from two registers, high word first. Eltako DSZ meters
 * encode power/energy as int32 (scale factor 1 => watts), NOT IEEE-754 float. */
static int32_t words_to_i32(uint16_t hi, uint16_t lo)
{
    return (int32_t)(((uint32_t)hi << 16) | lo);
}

/* Apply a SunSpec scale factor safely. Real SFs are tiny (~-10..10); a garbage
 * value (e.g. from a desynced read) must NOT become 10^big = inf and poison the
 * aggregate. Clamp the exponent and force a finite result. */
static float apply_sf(float raw, int16_t sf)
{
    if (sf < -10) sf = -10;
    if (sf >  10) sf =  10;
    float v = raw * powf(10.0f, (float)sf);
    return isfinite(v) ? v : 0.0f;
}

/* Plausibility gate for any power reading (W).
 * A corrupt or partial Modbus read can produce a finite IEEE-754 float that is
 * physically impossible (e.g. 3e11 W from a garbled SunSpec float register).
 * Anything beyond ±500 kW is rejected as a read error. */
#define MB_MAX_PLAUSIBLE_W  100000.0f   /* 100 kW >> 35A/3ph (~24 kW) Hausanschluss */
static bool plausible_w(float v) { return isfinite(v) && fabsf(v) <= MB_MAX_PLAUSIBLE_W; }

/* --------------------------- SunSpec helpers --------------------------- */

/* Find the SunSpec base register ("SunS" marker). 0xFFFF if not found. */
static uint16_t sunspec_base(int s, uint8_t u)
{
    static const uint16_t bases[] = { 40000, 0, 50000 };
    uint16_t m[2];
    for (int b = 0; b < 3; b++)
        if (mb_read(s, u, MB_FC03, bases[b], 2, m) == 0 &&
            m[0] == 0x5375 && m[1] == 0x6E53)
            return bases[b];
    return 0xFFFF;
}

/* Discover the SunSpec layout ONCE and cache the model offsets. This is the
 * expensive part (walks the model list); steady-state polls reuse the cache. */
static void sunspec_discover(int s, uint8_t u, ss_cache_t *c)
{
    /* What the unit has shown itself to be survives a re-discovery (the
     * cache is dropped whenever a round read nothing at all): a hybrid must
     * not turn back into "maybe a plain inverter" because of one bad round.
     * A new device in the slot starts from a zeroed cache (reconfigure_apply). */
    const bool bat_proven = c->bat_proven;
    memset(c, 0, sizeof(*c));
    c->bat_proven = bat_proven;
    c->base = sunspec_base(s, u);
    if (c->base == 0xFFFF) return;            /* no SunSpec -> retry next poll */

    /* ONE walk over the model list, picking up everything of interest. It
     * used to be walked once per wanted model id -- 15 walks, ~30 reads of
     * ~0.7 s each on a Fronius: after every reconfiguration the Smart Meter
     * was not read for 18 s, and the Deye was bridged with 0 W that long
     * (2026-12-16). A transport error aborts: no half-known layout. */
    uint16_t len = 0, mppt_off = 0, mppt_l = 0;
    uint16_t off = c->base + 2;
    for (int n = 0; n < 32; n++) {
        uint16_t h[2];
        if (mb_read(s, u, MB_FC03, off, 2, h)) return;       /* retry next poll */
        uint16_t id = h[0], l = h[1], data = off + 2;
        if (id == 0xFFFF || l == 0) break;
        if (id >= 101 && id <= 103 && !c->inv_off)      { c->inv_off = data; c->inv_float = 0; }  /* int W@12, SF@13 */
        else if (id >= 111 && id <= 113 && !c->inv_off) { c->inv_off = data; c->inv_float = 1; }  /* float W@20       */
        else if (id == 124 && l >= 21)                  { c->soc_off = data; }                   /* storage / hybrid */
        else if (id == 160 && l >= 8)                   { mppt_off = data; mppt_l = l; }
        else if (id >= 201 && id <= 204 && l >= 21 && !c->meter_off) { c->meter_off = data; c->meter_float = 0; }
        /* The Fronius Datamanager offers the meter as int+SF OR as float, as
         * set in its Modbus settings ("Sunspec Model Type") -- the same switch
         * that turns the inverter models into 111-113. */
        else if (id >= 211 && id <= 214 && l >= 34 && !c->meter_off) { c->meter_off = data; c->meter_float = 1; }
        off += 2 + l;
    }
    len = mppt_l;
    if (mppt_off && len >= 8) {
        c->mppt_off = mppt_off; c->mppt_len = len;
        /* Which modules are PV: a hybrid reports its battery DC port here
         * too (sunspec_mppt.h). Read the module names once. */
        uint16_t fixed[8];
        c->mppt_pv = 0xFFFF;
        if (!mb_read(s, u, MB_FC03, mppt_off, 8, fixed)) {
            uint16_t n = fixed[6];
            uint16_t blk = n ? (uint16_t)((len - 8) / n) : 0;
            if (n && n <= SUNSPEC_MPPT_MAX && blk >= 12) {
                char ids[SUNSPEC_MPPT_MAX][17];     /* one worker task per device: no static */
                bool ok = true;
                for (uint16_t i = 0; i < n && ok; i++) {
                    uint16_t r[8];
                    ok = !mb_read(s, u, MB_FC03, (uint16_t)(mppt_off + 8 + i * blk + 1), 8, r);
                    for (int k = 0; k < 8 && ok; k++) { ids[i][2 * k] = (char)(r[k] >> 8); ids[i][2 * k + 1] = (char)r[k]; }
                    ids[i][16] = 0;
                }
                if (ok) {
                    c->mppt_pv = sunspec_mppt_pv_mask((const char (*)[17])ids, n, c->soc_off != 0);
                    for (uint16_t i = 0; i < n; i++)
                        ESP_LOGI(TAG, "unit %u MPPT %u '%s': %s", u, i + 1, ids[i],
                                 (c->mppt_pv >> i) & 1 ? "PV" : "Batterie");
                }
            }
        }
    }
    if (!c->soc_off) c->bat_proven = false;   /* the walk was complete: no model 124 */
    c->done = true;
}

/* Per-phase snapshot for a SunSpec inverter.
 *
 * The inverter models carry NO per-phase active power -- only the total (W)
 * plus per-phase current (AphA..AphC) and voltage (PhVphA..C). So the phase
 * split here is U x I, i.e. APPARENT power. A PV inverter runs near unity power
 * factor, so that is within a couple of percent of the active power, which is
 * all the phase-imbalance view on the /deye page needs. The page says so.
 *
 * Layout is fixed by the SunSpec spec, relative to the model's data offset:
 *   int   101/102/103: AphA..C @1..3, A_SF @4, PhVphA..C @8..10, V_SF @11
 *   float 111/112/113: AphA..C @2,4,6 and PhVphA..C @14,16,18 (2 regs each)
 * One read covers each span, so this costs one extra request per poll. */
static int ss_ac_phases(int s, uint8_t u, const ss_cache_t *c, mb_phases_t *sn)
{
    if (!c->inv_off) return -2;
    float i[3], v[3];

    if (!c->inv_float) {
        uint16_t r[11];                       /* offsets 1..11 -> r[0..10] */
        if (mb_read(s, u, MB_FC03, c->inv_off + 1, 11, r)) return -1;
        for (int k = 0; k < 3; k++) {
            i[k] = apply_sf((float)r[k],     (int16_t)r[3]);
            v[k] = apply_sf((float)r[7 + k], (int16_t)r[10]);
        }
    } else {
        uint16_t r[18];                       /* offsets 2..19 -> r[0..17] */
        if (mb_read(s, u, MB_FC03, c->inv_off + 2, 18, r)) return -1;
        for (int k = 0; k < 3; k++) {
            i[k] = words_to_f32(r[k * 2],      r[k * 2 + 1]);
            v[k] = words_to_f32(r[12 + k * 2], r[12 + k * 2 + 1]);
        }
    }

    for (int k = 0; k < 3; k++) {
        if (!isfinite(i[k]) || !isfinite(v[k])) return -3;
        sn->v[k] = v[k];
        sn->i[k] = i[k];
        sn->p[k] = v[k] * i[k];
        if (!plausible_w(sn->p[k])) return -3;
    }
    return 0;
}

/* Inverter AC power (W) from the cached model offset. */
static int ss_ac_w(int s, uint8_t u, const ss_cache_t *c, float *out)
{
    if (!c->inv_off) return -2;
    uint16_t w[2];
    if (!c->inv_float) {
        if (mb_read(s, u, MB_FC03, c->inv_off + 12, 2, w)) return -1;  /* W@12, SF@13 */
        *out = apply_sf((float)(int16_t)w[0], (int16_t)w[1]);
    } else {
        if (mb_read(s, u, MB_FC03, c->inv_off + 20, 2, w)) return -1;  /* float W@20 */
        float v = words_to_f32(w[0], w[1]);
        if (!isfinite(v)) return -1;
        *out = v;
    }
    return 0;
}

/* SunSpec meter (Fronius Smart Meter): total real power plus the phase block,
 * in ONE read from the start of the model. + = import, as the meter counts.
 *   int   201-204: AphA..C @1..3, A_SF @4, PhVphA..C @6..8, V_SF @13,
 *                  W @16, WphA..C @17..19, W_SF @20                 (21 regs)
 *   float 211-214: AphA..C @2,4,6, PhVphA..C @10,12,14,
 *                  W @26, WphA..C @28,30,32                         (34 regs)
 * The total is what steers and must be there; the phases are a bonus: an
 * unimplemented phase register (0x8000 / NaN, e.g. a single-phase model 201)
 * leaves sn->valid false and the emulation splits the total evenly. */
static int ss_meter_read(int s, uint8_t u, const ss_cache_t *c, float *out, mb_phases_t *sn)
{
    if (!c->meter_off) return -2;
    float w, p[3], i[3], v[3];
    bool ph_ok = true;

    if (!c->meter_float) {
        uint16_t r[21];
        if (mb_read(s, u, MB_FC03, c->meter_off, 21, r)) return -1;
        if (r[16] == 0x8000 || r[20] == 0x8000) return -1;   /* no total: unusable */
        int16_t a_sf = (int16_t)r[4], v_sf = (int16_t)r[13], w_sf = (int16_t)r[20];
        w = apply_sf((float)(int16_t)r[16], w_sf);
        for (int k = 0; k < 3; k++) {
            /* All int16 in the meter models; 0x8000 = not implemented. */
            if (r[1 + k] == 0x8000 || r[6 + k] == 0x8000 || r[17 + k] == 0x8000 ||
                r[4] == 0x8000 || r[13] == 0x8000) { ph_ok = false; break; }
            i[k] = apply_sf((float)(int16_t)r[1 + k], a_sf);
            v[k] = apply_sf((float)(int16_t)r[6 + k], v_sf);
            p[k] = apply_sf((float)(int16_t)r[17 + k], w_sf);
        }
    } else {
        uint16_t r[34];
        if (mb_read(s, u, MB_FC03, c->meter_off, 34, r)) return -1;
        w = words_to_f32(r[26], r[27]);
        if (!isfinite(w)) return -1;
        for (int k = 0; k < 3; k++) {
            i[k] = words_to_f32(r[2 + k * 2],  r[3 + k * 2]);
            v[k] = words_to_f32(r[10 + k * 2], r[11 + k * 2]);
            p[k] = words_to_f32(r[28 + k * 2], r[29 + k * 2]);
            if (!isfinite(i[k]) || !isfinite(v[k]) || !isfinite(p[k])) { ph_ok = false; break; }
        }
    }
    *out = w;

    sn->valid = false;
    if (ph_ok) {
        for (int k = 0; k < 3; k++)
            if (!plausible_w(p[k]) || !isfinite(i[k]) || !isfinite(v[k]) || v[k] < 0) ph_ok = false;
    }
    if (ph_ok) {
        sn->valid = true;
        sn->p_total = w;
        for (int k = 0; k < 3; k++) { sn->v[k] = v[k]; sn->i[k] = fabsf(i[k]); sn->p[k] = p[k]; }
    }
    return 0;
}

/* Battery SoC (%) from cached storage model 124 (ChaState@6, ChaState_SF@20). */
static int ss_soc(int s, uint8_t u, const ss_cache_t *c, float *out)
{
    if (!c->soc_off) return -1;
    uint16_t cs, sf;
    if (mb_read(s, u, MB_FC03, c->soc_off + 6, 1, &cs))  return -1;
    if (mb_read(s, u, MB_FC03, c->soc_off + 20, 1, &sf)) return -1;
    float v = apply_sf((float)cs, (int16_t)sf);
    if (v < 0 || v > 100) return -1;            /* SoC must be a sane percent */
    *out = v;
    return 0;
}

/* Solar DC power (W): sum of the PV modules of MPPT model 160 (DCW × SF);
 * a hybrid's battery port is left out (c->mppt_pv). */
static int ss_pv_dc(int s, uint8_t u, const ss_cache_t *c, float *out)
{
    if (!c->mppt_off) return -1;
    uint16_t off = c->mppt_off, len = c->mppt_len;
    uint16_t fixed[8];
    if (mb_read(s, u, MB_FC03, off, 8, fixed)) return -1;
    int16_t dcw_sf = (int16_t)fixed[2];
    uint16_t N = fixed[6];
    if (N == 0 || N > 16) return -1;
    uint16_t blk = (uint16_t)((len - 8) / N);
    if (blk < 12) return -1;
    float sum = 0;
    for (uint16_t i = 0; i < N; i++) {
        if (!((c->mppt_pv >> i) & 1)) continue;          /* a battery port, not PV */
        uint16_t moff = off + 8 + i * blk;
        uint16_t dcw;
        if (mb_read(s, u, MB_FC03, moff + 11, 1, &dcw)) return -1;  /* DCW @ block+11 */
        /* DCW is unsigned in SunSpec (0xFFFF = not implemented). As int16 a
         * string above 3276.7 W at scale -1 turned negative. */
        if (dcw != 0xFFFF) sum += (float)dcw;
    }
    *out = apply_sf(sum, dcw_sf);
    return 0;
}

/* --------------------------- per-cycle aggregate ----------------------- */

typedef struct {
    float pv;    bool pv_v;
    float haus;  bool haus_v;
    float netz;  bool netz_v;
    float deyeW, deyeSoc; bool deye_v;       /* Deye via Modbus (SoC + reg590) */
    float deye_ac; bool deye_ac_v;           /* Deye AC power via Eltako meter  */
    float bydW,  bydSoc;  bool byd_v;
    bool  bydW_v;                            /* bydW measured this round, not
                                              * just the SoC (byd_energy)    */
    bool  byd_miss;                          /* a battery is there, its power
                                              * could not be determined      */
    bool  pv_miss;                           /* the unit produces PV, but how
                                              * much is unknown this round   */
    bool  soc_miss;                          /* it carries a storage model,
                                              * but delivered no SoC         */
    float deye_mppt, deye_ct, deye_load; bool deye_present;
} agg_t;

/* Energy counters of an Eltako meter, at most every MB_ENERGY_POLL_MS. A third
 * read on the grid meter's socket, so like the phase block it never fails the
 * poll: on error the counters simply keep their last value and age. A reading
 * that runs backwards or jumps is dropped (energy_ctr.h). */
static void eltako_energy(int s, const mb_dev_cfg_t *d, int idx, uint32_t gen)
{
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    portENTER_CRITICAL(&s_mux);
    uint32_t last = s_en[idx].try_ms;
    bool due = gen == s_gc.gen && (!last || (uint32_t)(now - last) >= MB_ENERGY_POLL_MS);
    if (due) s_en[idx].try_ms = now ? now : 1;
    portEXIT_CRITICAL(&s_mux);
    if (!due) return;

    uint16_t r[ELTAKO_EN_COUNT];
    if (mb_read(s, d->slave, MB_FC04, ELTAKO_EN_ADDR, ELTAKO_EN_COUNT, r)) return;
    int32_t imp = words_to_i32(r[0], r[1]);
    int32_t exp = words_to_i32(r[2], r[3]);
    if (imp < 0 || exp < 0) {
        ESP_LOGW(TAG, "dev%d: implausible Eltako counters %ld/%ld -- discarded",
                 idx, (long)imp, (long)exp);
        return;
    }
    /* Wired the other way round: what the meter counts as import is export. */
    uint32_t ui = (uint32_t)(d->invert ? exp : imp);
    uint32_t ue = (uint32_t)(d->invert ? imp : exp);

    now = (uint32_t)(esp_timer_get_time() / 1000);      /* when it was received */
    portENTER_CRITICAL(&s_mux);
    if (gen != s_gc.gen) {             /* the slot now belongs to another meter */
        portEXIT_CRITICAL(&s_mux);
        return;
    }
    uint32_t pi = s_en[idx].imp.val, pe = s_en[idx].exp.val;
    bool oki = energy_ctr_feed(&s_en[idx].imp, ui, now, 100.0);
    bool oke = energy_ctr_feed(&s_en[idx].exp, ue, now, 100.0);
    portEXIT_CRITICAL(&s_mux);
    if (!oki || !oke)
        ESP_LOGW(TAG, "dev%d: Eltako counters jumped %lu/%lu -> %lu/%lu -- discarded",
                 idx, (unsigned long)pi, (unsigned long)pe,
                 (unsigned long)ui, (unsigned long)ue);
}

/* The active grid meter's total, the moment it is in hand -- BEFORE the phase
 * block of a split read and before the energy counters, which may each take
 * seconds and must neither delay the control value nor make it look younger
 * than it is (rx_ms = when the answer arrived). Dropped when the reading
 * belongs to an older configuration or to a meter that does not steer. */
static void grid_publish(int idx, uint32_t gen, float w, uint32_t rx_ms)
{
    portENTER_CRITICAL(&s_mux);
    if (idx == s_grid_idx && mb_gridctl_publish(&s_gc, gen, w, rx_ms))
        s_st.grid_w = w;
    portEXIT_CRITICAL(&s_mux);
}

/* A reading of a grid meter for the side-by-side comparison (mb_cmp_t). Every
 * grid meter files here, the active one and the others alike; nothing reads
 * it back into the control path. */
static void cmp_feed(int idx, uint32_t gen, float w, const float *p)
{
    int64_t now = esp_timer_get_time() / 1000;
    portENTER_CRITICAL(&s_mux);
    if (gen == s_gc.gen && s_cmp && idx >= 0 && idx < MB_MAX_DEVICES && s_cmp_of[idx] >= 0)
        mb_cmp_feed(s_cmp, s_cmp_of[idx], now, w, p);
    portEXIT_CRITICAL(&s_mux);
}

/* A phase snapshot received at rx_ms, same generation rule. */
static void phases_store(int idx, uint32_t gen, const mb_phases_t *sn, uint32_t rx_ms)
{
    portENTER_CRITICAL(&s_mux);
    if (gen == s_gc.gen) { s_ph[idx] = *sn; s_ph_ms[idx] = rx_ms; }
    portEXIT_CRITICAL(&s_mux);
}

/* `c` and `el_split` are the worker's own copies of the device's cached
 * layout (s_ss, s_el_split): poll_device_run() hands them in and stores them
 * back only under the generation they were taken from. */
static int poll_device_io(int s, const mb_dev_cfg_t *d, int idx, uint32_t gen,
                          ss_cache_t *c, bool *el_split, agg_t *a,
                          float *o_pv, float *o_w, float *o_soc)
{
    switch (d->mfr) {
    case MB_MFR_FRONIUS: {
        if (!c->done) {                       /* discover layout once, then cache */
            sunspec_discover(s, d->slave, c);
            if (!c->done) return -1;           /* no SunSpec base yet -> retry     */
        }
        if (d->role == MB_ROLE_INVERTER || d->role == MB_ROLE_BATTERY) {
            /* Hybrid or not is a property of the DEVICE (storage model 124
             * that has delivered a SoC once), not of whether this round's
             * SoC read succeeded -- see mb_fronius_split (modbus_tcp.h) for
             * the rule and for what is booked when only a part answers. */
            float soc = 0, dc = 0, ac = 0;
            bool have_soc = (ss_soc(s, d->slave, c, &soc) == 0);
            bool have_dc  = (ss_pv_dc(s, d->slave, c, &dc) == 0);
            bool have_ac  = (ss_ac_w(s, d->slave, c, &ac) == 0);
            if (have_soc) c->bat_proven = true;
            if (have_ac && !plausible_w(ac)) {
                ESP_LOGW(TAG, "dev%d: implausible inverter %.0f W -- discarded", idx, ac);
                return -1;
            }

            if (have_soc) { a->bydSoc = soc; a->byd_v = true; *o_soc = soc; }

            mb_fro_split_t sp;
            mb_fronius_split(c->soc_off != 0, c->bat_proven, c->mppt_off != 0,
                             d->role == MB_ROLE_INVERTER,
                             have_ac, ac, have_dc, dc, &sp);
            if (sp.bat_v) {
                if (!plausible_w(sp.bat_w)) {
                    ESP_LOGW(TAG, "dev%d: implausible hybrid batt %.0f W -- discarded", idx, sp.bat_w);
                    return -1;
                }
                a->bydW = sp.bat_w; a->bydW_v = true; *o_w = sp.bat_w;
            }
            if (sp.pv_v) {
                if (!plausible_w(sp.pv)) {
                    ESP_LOGW(TAG, "dev%d: implausible inverter %.0f W -- discarded", idx, sp.pv);
                    return -1;
                }
                a->pv += sp.pv; a->pv_v = true; *o_pv = sp.pv;
            }
            a->byd_miss = sp.bat_missing;
            a->pv_miss  = sp.pv_missing;
            a->soc_miss = c->soc_off != 0 && !have_soc;
            /* Nothing usable read -> the cached layout may be stale (device
             * swapped/rebooted): drop it so the next poll re-discovers, and
             * report failure so the device shows as disconnected, not @0. */
            if (!have_soc && !have_ac && !have_dc) { c->done = false; return -1; }

            /* Per-phase split for the device table (phase-imbalance view). A
             * second read, and like the Eltako one it must never be able to
             * fail the poll: the total above is what feeds the energy model
             * and is already in hand. On error the snapshot simply ages out. */
            if (have_ac) {
                mb_phases_t sn = { .valid = true, .p_total = ac };
                if (ss_ac_phases(s, d->slave, c, &sn) == 0)
                    phases_store(idx, gen, &sn, (uint32_t)(esp_timer_get_time() / 1000));
            }
            return 0;
        }
        /* meter roles */
        float w = 0;
        mb_phases_t sn = {0};
        if (ss_meter_read(s, d->slave, c, &w, &sn)) { c->done = false; return -1; }
        uint32_t rx_ms = (uint32_t)(esp_timer_get_time() / 1000);
        if (!plausible_w(w)) {
            ESP_LOGW(TAG, "dev%d: implausible Fronius meter %.0f W -- discarded", idx, w);
            return -1;
        }
        if (d->invert) {                    /* meter wired the other way round */
            w = -w;
            for (int k = 0; k < 3; k++) sn.p[k] = -sn.p[k];
            sn.p_total = w;
        }
        /* Same read as the total, so the phases are exactly as fresh; a phase
         * block that did not decode leaves the old snapshot to age out. */
        if (sn.valid) phases_store(idx, gen, &sn, rx_ms);
        if (d->role == MB_ROLE_GRID) {
            a->netz = w; a->netz_v = true; *o_w = w;
            grid_publish(idx, gen, w, rx_ms);
            cmp_feed(idx, gen, w, sn.valid ? sn.p : NULL);
        } else                       { a->pv += w; a->pv_v = true; *o_pv = w; }
        return 0;
    }
    case MB_MFR_ELTAKO: {
        /* r[0..1] = total active power, signed int32 in watts (reg 52, high
         * word first), + = import / - = export. Decoding it as a float32
         * (SDM630 convention) yields nan on export. ph[] = the phase block. */
        uint16_t all[ELTAKO_ALL_COUNT];
        const uint16_t *r = NULL, *ph = NULL;
        if (!*el_split) {
            int rc = mb_read(s, d->slave, MB_FC04, ELTAKO_PH_ADDR, ELTAKO_ALL_COUNT, all);
            if (rc == 0) {
                ph = all; r = all + SDM630_PTOT_ADDR;
            } else if (rc == -2 || rc == -3) {       /* exception / odd length */
                *el_split = true;
                ESP_LOGW(TAG, "dev%d: Eltako refuses registers 0..%d in one read -- "
                              "reading total and phases separately", idx, ELTAKO_ALL_COUNT - 1);
            } else {
                return -1;
            }
        }
        uint16_t r2[2], ph2[ELTAKO_PH_COUNT];
        if (!r) {
            if (mb_read(s, d->slave, MB_FC04, SDM630_PTOT_ADDR, 2, r2)) return -1;
            r = r2;
        }
        /* The age of the total counts from HERE, whatever is read after it. */
        uint32_t rx_ms = (uint32_t)(esp_timer_get_time() / 1000);
        float w = (float)words_to_i32(r[0], r[1]);
        if (!plausible_w(w)) {
            ESP_LOGW(TAG, "dev%d: implausible Eltako %.0f W -- discarded", idx, w);
            return -1;
        }
        /* Meter wired the other way round (in/out swapped): flip the sign here,
         * before anything reads it, so display, balance and the SDM630 served
         * to the Deye all see + = import. The phase powers below likewise; the
         * currents are unsigned on the DSZ and stay as they are. */
        const float sgn = d->invert ? -1.0f : 1.0f;
        w *= sgn;
        if (d->role == MB_ROLE_GRID) grid_publish(idx, gen, w, rx_ms);

        /* Per-phase block (U/I/P L1..L3) for the /meter page and for forwarding
         * the REAL phase split to the Deye. Where it is a second read it must
         * never be able to fail the poll: the total above is what steers the
         * inverter and is already in hand. On a read error or an implausible
         * phase we simply leave the snapshot untouched -- it ages out, and
         * until then the emulation shifts it to the new total and says so
         * (mb_phase_split: MB_SPLIT_EST). */
        uint32_t ph_rx_ms = rx_ms;           /* block read: the same answer */
        if (!ph && mb_read(s, d->slave, MB_FC04, ELTAKO_PH_ADDR, ELTAKO_PH_COUNT, ph2) == 0) {
            ph = ph2;
            ph_rx_ms = (uint32_t)(esp_timer_get_time() / 1000);
        }
        bool cmp_fed = false;
        if (ph) {
            mb_phases_t sn = { .valid = true, .p_total = w };
            bool ok = true;
            for (int k = 0; k < 3; k++) {
                sn.v[k] = (float)words_to_i32(ph[k * 2],     ph[k * 2 + 1])     / 100.0f;
                sn.i[k] = (float)words_to_i32(ph[6 + k * 2], ph[6 + k * 2 + 1]) / 100.0f;
                sn.p[k] = sgn * (float)words_to_i32(ph[12 + k * 2], ph[12 + k * 2 + 1]);
                if (!plausible_w(sn.p[k]) || !isfinite(sn.v[k]) || !isfinite(sn.i[k]))
                    ok = false;
            }
            if (ok) {
                phases_store(idx, gen, &sn, ph_rx_ms);
                if (d->role == MB_ROLE_GRID) { cmp_feed(idx, gen, w, sn.p); cmp_fed = true; }
            } else {
                ESP_LOGW(TAG, "dev%d: implausible Eltako phase block -- discarded", idx);
            }
        }
        if (d->role == MB_ROLE_GRID && !cmp_fed) cmp_feed(idx, gen, w, NULL);
        eltako_energy(s, d, idx, gen);
        if (d->role == MB_ROLE_GRID) {
            a->netz = w; a->netz_v = true; *o_w = w;
        } else if (d->role == MB_ROLE_DEYE_METER) {
            /* Meter before the AC-coupled Deye inverter. The user's CT reads
             * NEGATIVE when the Deye discharges, so the Deye balance term
             * (+discharge / -charge) is the negated meter reading. */
            a->deye_ac = -w; a->deye_ac_v = true; *o_w = -w;
        } else {  /* PRODMETER -> PV */
            a->pv += w; a->pv_v = true; *o_pv = w;
        }
        return 0;
    }
    case MB_MFR_DEYE:
    default: {
        uint16_t hot[DEYE_HOT_COUNT], c2[DEYE_C2_COUNT];
        if (mb_read(s, d->slave, MB_FC03, DEYE_HOT_START, DEYE_HOT_COUNT, hot)) return -1;
        if (mb_read(s, d->slave, MB_FC03, DEYE_C2_START, DEYE_C2_COUNT, c2))  return -1;
        /* The state of charge is a measurement only as a percentage: 0xFFFF
         * or 101 is "no value" (NAN), while the power and everything else of
         * this answer stay usable (mb_deye_soc_pct). */
        uint16_t soc_raw = hot[DEYE_BATT_SOC - DEYE_HOT_START];
        float soc  = mb_deye_soc_pct(soc_raw);
        float batt = (float)(int16_t)hot[DEYE_BATT_POWER - DEYE_HOT_START];
        float ct   = (float)(int16_t)hot[DEYE_GRID_CT_TOT - DEYE_HOT_START];
        float load = (float)(int16_t)c2[DEYE_LOAD_TOT - DEYE_C2_START];
        float mppt = (float)c2[DEYE_PV1 - DEYE_C2_START] +
                     (float)c2[DEYE_PV2 - DEYE_C2_START];
        a->deyeSoc = soc; a->deyeW = batt; a->deye_v = true;
        a->soc_miss = !mb_val_ok(soc);      /* -> soc_ok false, the row shows a dash */
        a->deye_mppt = mppt; a->deye_ct = ct; a->deye_load = load;
        a->deye_present = true;
        /* Whether this hybrid HAS a battery, kept like the Fronius' "proven"
         * (the cache is per device slot and starts zeroed for a new device). */
        if (mb_deye_shows_battery(hot[DEYE_BATT_VOLT - DEYE_HOT_START], soc_raw))
            c->bat_proven = true;
        *o_pv = mppt; *o_w = batt; *o_soc = mb_val_ok(soc) ? soc : 0.0f;
        return 0;
    }
    }
}

/* One device poll under configuration generation `gen`. The cached SunSpec
 * layout and the Eltako split flag are worked on as copies: a discovery that
 * was under way while the list was replaced used to write the OLD device's
 * register offsets into the slot of the new one. */
static int poll_device(int s, const mb_dev_cfg_t *d, int idx, uint32_t gen, agg_t *a,
                       float *o_pv, float *o_w, float *o_soc)
{
    ss_cache_t c;
    bool el_split;
    portENTER_CRITICAL(&s_mux);
    c = s_ss[idx];
    el_split = s_el_split[idx];
    portEXIT_CRITICAL(&s_mux);

    int r = poll_device_io(s, d, idx, gen, &c, &el_split, a, o_pv, o_w, o_soc);

    portENTER_CRITICAL(&s_mux);
    if (gen == s_gc.gen) { s_ss[idx] = c; s_el_split[idx] = el_split; }
    portEXIT_CRITICAL(&s_mux);
    return r;
}

/* --------------------------- poll task --------------------------------- */

/* Parallel poll: one worker task per IP polls its devices CONCURRENTLY with the
 * others (own socket), so a slow inverter datalogger never starves the time-
 * critical grid meter. A separate aggregator combines the per-device
 * contributions into the energy model + UI. User priority order:
 *   1 grid meter -> 2 forward to Deye (RTU) -> 3 read Deye (RTU) -> 4 PV -> 5 BYD
 * The worker serving a grid / Deye-meter device runs at higher task priority;
 * the RTU side (2,3) lives in modbus_rtu.c on its own tasks. */
#define AGG_TICK_MS   800
/* Keep ALL TCP-poll tasks BELOW the LVGL/touch task (esp_lvgl_port default
 * priority 4) so polling never makes the touch UI sluggish. The real-time
 * control path (RTU emulation + Deye read) lives in modbus_rtu.c at priority 5
 * and is unaffected; the grid TCP read only needs to be "fresh enough" (~2 s),
 * which it easily is at this priority (it is I/O-bound and runs whenever LVGL
 * yields). The grid/Deye-meter worker still outranks the PV workers. */
#define MB_PRIO_BG    2    /* PV inverters etc.            */
#define MB_PRIO_CRIT  3    /* grid / Deye-meter owner      */

static agg_t   s_contrib[MB_MAX_DEVICES];   /* last good routed contribution */
static bool    s_valid[MB_MAX_DEVICES];     /* polled OK at least once        */
static uint32_t s_last_ms[MB_MAX_DEVICES];  /* ms of last poll attempt        */
static uint32_t s_ok_ms[MB_MAX_DEVICES];    /* ms of last SUCCESSFUL poll     */

/* A contribution counts only while its device still answers. Without this a
 * device that goes away (a Symo switching off at dusk) kept its last value in
 * the energy model forever -- the dashboard showed PV at night. Relative to the
 * device's own interval so a slow 60-s poller is not declared dead between two
 * polls; floor 15 s. */
#define MB_DEV_STALE_FACTOR   3
#define MB_DEV_STALE_MIN_MS   15000

/* Device slots that have delivered a battery or Deye power in this
 * configuration. While such a device is not answering, the house balance
 * lacks a term and is withheld (agg_task). */
static bool    s_bat_seen[MB_MAX_DEVICES];

static uint32_t now_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

/* No quantity carries a value (caller holds s_mux). */
static void st_clear_values(void)
{
    s_st.grid_w = s_st.pv_w = s_st.house_w = s_st.pv_part_w = NAN;
    s_st.deye_w = s_st.deye_soc = s_st.byd_w = s_st.byd_soc = NAN;
}

/* Commit a freshly loaded config into the shared state under the lock so the
 * concurrent workers always snapshot a consistent device list. */
static void reconfigure_apply(void)
{
    mb_dev_cfg_t tmp[MB_MAX_DEVICES];
    int cnt = load_cfg_into(tmp);                  /* NVS I/O -- no lock held */

    /* The active grid meter: the one flagged `ctrl`, else the first one. */
    int  grid_idx = mb_active_grid(tmp, cnt);
    bool has_grid = grid_idx >= 0;

    /* Grid meters to compare side by side: every enabled one, in list order.
     * The ring is only needed once there are two of them, and then stays. */
    int8_t  cmp_of[MB_MAX_DEVICES];
    uint8_t cmp_slot[MB_CMP_METERS] = { 0 };
    int     cmp_n = 0;
    for (int i = 0; i < MB_MAX_DEVICES; i++) {
        cmp_of[i] = -1;
        if (i < cnt && tmp[i].enabled && tmp[i].role == MB_ROLE_GRID && cmp_n < MB_CMP_METERS) {
            cmp_of[i] = (int8_t)cmp_n;
            cmp_slot[cmp_n++] = (uint8_t)i;
        }
    }
    mb_cmp_t *cmp_new = NULL;
    if (cmp_n >= 2 && !s_cmp) {               /* s_cmp is only ever set here */
        cmp_new = heap_caps_calloc(1, sizeof(mb_cmp_t), MALLOC_CAP_SPIRAM);
        if (!cmp_new)
            ESP_LOGW(TAG, "no memory for the grid meter comparison (%u B)",
                     (unsigned)sizeof(mb_cmp_t));
    }

    if (grid_idx >= 0)
        ESP_LOGI(TAG, "grid meter steering the Deye: slot %d (%s, %s id%u)", grid_idx,
                 tmp[grid_idx].name[0] ? tmp[grid_idx].name : modbus_tcp_mfr_name(tmp[grid_idx].mfr),
                 tmp[grid_idx].ip, tmp[grid_idx].slave);

    portENTER_CRITICAL(&s_mux);
    memcpy(s_devs, tmp, sizeof(s_devs));
    s_dev_count = cnt;
    memset(s_contrib, 0, sizeof(s_contrib));
    memset(s_valid,   0, sizeof(s_valid));
    memset(s_last_ms, 0, sizeof(s_last_ms));
    memset(s_ok_ms,   0, sizeof(s_ok_ms));
    memset(s_ss,      0, sizeof(s_ss));            /* re-discover SunSpec layout */
    memset(s_el_split, 0, sizeof(s_el_split));     /* try the block read again   */
    memset(s_ph,      0, sizeof(s_ph));            /* phase snapshots are stale  */
    memset(s_ph_ms,   0, sizeof(s_ph_ms));
    memset(s_en,      0, sizeof(s_en));            /* slots may hold other meters */
    s_grid_idx    = grid_idx;
    s_have_grid_role = has_grid;   /* diagnostic only, see the warning below */
    for (int i = 0; i < cnt; i++) {
        memset(&s_live[i], 0, sizeof(s_live[i]));
        strncpy(s_live[i].ip, s_devs[i].ip, sizeof(s_live[i].ip) - 1);
        strncpy(s_live[i].name, s_devs[i].name, sizeof(s_live[i].name) - 1);
        s_live[i].slave = s_devs[i].slave;
        s_live[i].port  = s_devs[i].port;
        s_live[i].mfr   = s_devs[i].mfr;
        s_live[i].role  = s_devs[i].role;
        s_live[i].invert = s_devs[i].invert != 0;
        s_live[i].enabled = s_devs[i].enabled != 0;
        /* A battery by role is one from the start; an inverter has to show
         * its battery first (the cache above starts zeroed). */
        s_live[i].bat_has = mb_dev_has_battery(s_devs[i].role, false);
    }
    s_live_count = cnt;
    /* Drop stale energy + mark grid INVALID so the RTU emulation stops driving
     * the Deye until a fresh read lands. */
    mb_gridctl_reconf(&s_gc);      /* and: results still on their way are void */
    s_gc_inval_ms = now_ms();
    if (cmp_new) s_cmp = cmp_new;
    memcpy(s_cmp_of, cmp_of, sizeof(s_cmp_of));
    memcpy(s_cmp_slot, cmp_slot, sizeof(s_cmp_slot));
    s_cmp_n = cmp_n;
    if (s_cmp) mb_cmp_reset(s_cmp, esp_timer_get_time() / 1000);   /* other meters now */
    memset(s_bat_seen, 0, sizeof(s_bat_seen));
    st_clear_values();
    portEXIT_CRITICAL(&s_mux);

    /* Worth saying out loud: without a grid meter there is no control value at
     * all any more (the Deye's own CT is no longer accepted, see worker_task),
     * so the meter emulation will bridge with 0 W and then go quiet. */
    if (!has_grid)
        ESP_LOGW(TAG, "no device has role '%s' -- no grid value for the meter emulation",
                 modbus_tcp_role_name(MB_ROLE_GRID));
}

static bool same_ipport(const mb_dev_cfg_t *a, const char *ip, int port)
{
    return a->enabled && a->ip[0] &&
           strcmp(a->ip, ip) == 0 && (a->port ? a->port : 502) == port;
}

/* Devices that are polled over ONE connection: same address AND same class --
 * control-critical (grid / Deye meter) or not. A meter that steers the Deye
 * gets a connection of its own even when it shares the address with an
 * inverter: the Fronius Smart Meter (unit 240) behind the Symo Hybrid sat
 * behind the inverter's four or five reads of ~0.5 s each and was read every
 * 3-4 s instead of every second -- far too old for the Deye's loop
 * (2026-12-16). The Symo answers on two connections; a one-connection gateway
 * (Eltako ZGW) carries a single device anyway. */
static bool same_group(const mb_dev_cfg_t *a, const mb_dev_cfg_t *owner)
{
    return same_ipport(a, owner->ip, owner->port ? owner->port : 502) &&
           is_ctrl_role(a->role) == is_ctrl_role(owner->role);
}

/* One worker per device slot: active only when it owns its IP (lowest enabled
 * index with that IP). It polls every enabled device sharing the IP on its own
 * interval, over a single socket (gateways like the ZGW allow one connection). */
/* The worker sockets, one per owning slot, and the lock that lets another
 * module run transactions on them (modbus_tcp_borrow). A Fronius datalogger
 * is one device: the battery control (fronius_storage.c) used to open a
 * second connection per batch next to the poll's, and in a pinch the
 * connect failed for lack of a free socket on our side. */
static int               s_sk[MB_MAX_DEVICES] = { -1, -1, -1, -1, -1, -1, -1, -1 };
static char              s_sk_ip[MB_MAX_DEVICES][32];
static int               s_sk_port[MB_MAX_DEVICES];
static SemaphoreHandle_t s_io_mx[MB_MAX_DEVICES];
static int               s_lent = -1;      /* slot whose socket is lent out */
_Static_assert(MB_MAX_DEVICES == 8, "s_sk initialiser");

int modbus_tcp_borrow(const char *ip, uint16_t port, uint32_t wait_ms)
{
    if (!ip || !ip[0] || !s_io_mx[0]) return -1;
    mb_dev_cfg_t devs[MB_MAX_DEVICES];
    int cnt;
    portENTER_CRITICAL(&s_mux);
    memcpy(devs, s_devs, sizeof(devs));
    cnt = s_dev_count;
    portEXIT_CRITICAL(&s_mux);
    /* The owner is the worker that polls this address: the lowest enabled
     * slot with it (see worker_task). */
    /* ... of the NON-control group where there is one: the borrower talks to
     * the inverter, and the meter's connection must stay the meter's. */
    int slot = -1, ctrl_slot = -1;
    for (int j = 0; j < cnt; j++) {
        if (!devs[j].enabled || !same_ipport(&devs[j], ip, port)) continue;
        if (!is_ctrl_role(devs[j].role)) { if (slot < 0) slot = j; }
        else if (ctrl_slot < 0) ctrl_slot = j;
    }
    if (slot < 0) slot = ctrl_slot;
    if (slot < 0) return -1;
    if (xSemaphoreTake(s_io_mx[slot], pdMS_TO_TICKS(wait_ms)) != pdTRUE) return -1;
    if (s_sk[slot] >= 0 && (strcmp(s_sk_ip[slot], ip) != 0 || s_sk_port[slot] != port))
        sk_close(slot, MBT_CL_RECONF);
    if (s_sk[slot] < 0) {
        int tmo   = devs[slot].timeout_ms ? devs[slot].timeout_ms : MB_DEFAULT_TIMEOUT_MS;
        int io_ms = tmo < 2000 ? 2000 : tmo;
        s_sk[slot] = sk_connect(slot, ip, port, tmo, io_ms);
        strncpy(s_sk_ip[slot], ip, sizeof(s_sk_ip[slot]) - 1); s_sk_ip[slot][sizeof(s_sk_ip[slot]) - 1] = '\0';
        s_sk_port[slot] = port;
    }
    if (s_sk[slot] < 0) { xSemaphoreGive(s_io_mx[slot]); return -1; }
    s_lent = slot;
    return s_sk[slot];
}

void modbus_tcp_give_back(int sk, bool broken)
{
    int slot = s_lent;
    if (slot < 0 || s_sk[slot] != sk) return;
    s_lent = -1;
    /* After a timeout a late answer may still be on its way: the next poll
     * would read it. Start over with a fresh connection. */
    if (broken) sk_close(slot, MBT_CL_BORROWED);
    xSemaphoreGive(s_io_mx[slot]);
}

static void worker_task(void *arg)
{
    int  slot     = (int)(intptr_t)arg;
    int  cur_prio = MB_PRIO_BG;

    for (;;) {
        mb_dev_cfg_t devs[MB_MAX_DEVICES];
        int cnt;
        uint32_t gen;                 /* the configuration this round works on */
        portENTER_CRITICAL(&s_mux);
        memcpy(devs, s_devs, sizeof(devs));
        cnt = s_dev_count;
        gen = s_gc.gen;
        portEXIT_CRITICAL(&s_mux);

        bool idle = (slot >= cnt || !devs[slot].enabled || devs[slot].ip[0] == '\0');
        const char *ip = idle ? "" : devs[slot].ip;
        int port = idle ? 0 : (devs[slot].port ? devs[slot].port : 502);

        /* Owner = lowest enabled index with this IP:port; others stay idle. */
        if (!idle)
            for (int j = 0; j < slot; j++)
                if (same_group(&devs[j], &devs[slot])) { idle = true; break; }

        /* The socket is shared with modbus_tcp_borrow(): every touch of it
         * happens under this slot's lock, the naps outside it. */
        xSemaphoreTake(s_io_mx[slot], portMAX_DELAY);

        /* Drop the held socket if we're going idle or the target IP changed. */
        if (s_sk[slot] >= 0 && (idle || strcmp(s_sk_ip[slot], ip) != 0 || s_sk_port[slot] != port))
            sk_close(slot, MBT_CL_RECONF);
        if (idle) { xSemaphoreGive(s_io_mx[slot]); vTaskDelay(pdMS_TO_TICKS(500)); continue; }

        /* Priority 1/2: a worker serving a grid / Deye-meter device runs higher. */
        bool critical = false;
        for (int j = 0; j < cnt; j++)
            if (same_group(&devs[j], &devs[slot]) && is_ctrl_role(devs[j].role))
                critical = true;
        int want_prio = critical ? MB_PRIO_CRIT : MB_PRIO_BG;
        if (want_prio != cur_prio) { vTaskPrioritySet(NULL, want_prio); cur_prio = want_prio; }

        /* Which same-IP devices are due now? Control-critical roles FIRST: on a
         * shared IP (Fronius Smart Meter on unit 240 + inverter on unit 1) the
         * meter must not end up behind an inverter that is off and eats the
         * round's time budget. */
        uint32_t now = now_ms();
        int due[MB_MAX_DEVICES], ndue = 0, fastest = MB_MAX_POLL_MS;
        for (int pass = 0; pass < 2; pass++) {
            for (int j = 0; j < cnt; j++) {
                if (!same_group(&devs[j], &devs[slot])) continue;
                if (is_ctrl_role(devs[j].role) != (pass == 0)) continue;
                uint16_t iv = devs[j].poll_ms ? devs[j].poll_ms : MB_DEFAULT_POLL_MS;
                if (iv < fastest) fastest = iv;
                uint32_t last; bool valid;
                portENTER_CRITICAL(&s_mux); last = s_last_ms[j]; valid = s_valid[j]; portEXIT_CRITICAL(&s_mux);
                if (valid && (uint32_t)(now - last) < iv) continue;
                due[ndue++] = j;
            }
        }
        int nap = fastest < 250 ? fastest : 250;   /* re-check due devices ~>=4x/s */
        if (ndue == 0) { xSemaphoreGive(s_io_mx[slot]); vTaskDelay(pdMS_TO_TICKS(nap > 0 ? nap : 50)); continue; }

        /* Connect only when we don't already hold a socket. Keeping it open is
         * essential: Fronius dataloggers are flaky with connect/close churn and
         * gateways (ZGW) allow only one connection. */
        if (s_sk[slot] < 0) {
            int tmo   = devs[slot].timeout_ms ? devs[slot].timeout_ms : MB_DEFAULT_TIMEOUT_MS;
            int io_ms = tmo < 2000 ? 2000 : tmo;
            s_sk[slot] = sk_connect(slot, ip, port, tmo, io_ms);    /* I/O -- no spinlock held */
            strncpy(s_sk_ip[slot], ip, sizeof(s_sk_ip[slot]) - 1); s_sk_ip[slot][sizeof(s_sk_ip[slot]) - 1] = '\0';
            s_sk_port[slot] = port;
        }

        bool trouble = (s_sk[slot] < 0);    /* connect failed -> back off, don't storm */
        for (int k = 0; k < ndue; k++) {
            int j = due[k];
            portENTER_CRITICAL(&s_mux); s_last_ms[j] = now; portEXIT_CRITICAL(&s_mux);

            if (s_sk[slot] < 0) {
                portENTER_CRITICAL(&s_mux);
                if (gen == s_gc.gen) { s_st.err_count++; s_live[j].connected = false; }
                portEXIT_CRITICAL(&s_mux);
                continue;
            }

            agg_t c = {0};
            float pv = 0, w = 0, soc = 0;
            s_cur_dev[slot] = (uint8_t)j;                 /* names the trace records */
            int r = poll_device(s_sk[slot], &devs[j], j, gen, &c, &pv, &w, &soc);   /* I/O -- no spinlock */
            uint32_t fnow = now_ms();

            /* The list may have been replaced while we waited for the device.
             * Then this result -- good or bad -- describes a device that is no
             * longer configured in slot j (another IP, the sign flipped), and
             * nothing of it may land in the new configuration's state. */
            bool current;
            portENTER_CRITICAL(&s_mux);
            current = (gen == s_gc.gen);
            if (!current) {
                /* dropped */
            } else if (r != 0) {
                s_st.err_count++; s_live[j].connected = false;
            } else {
                /* Equipment, not this round's luck: what the device has
                 * shown itself to be (s_ss, just written back by
                 * poll_device). Not touched by a round that failed. */
                s_live[j].bat_has = mb_dev_has_battery(s_live[j].role, s_ss[j].bat_proven);
                s_contrib[j] = c; s_valid[j] = true; s_ok_ms[j] = fnow;
                if (c.bydW_v || c.deye_v || c.deye_ac_v) s_bat_seen[j] = true;
                s_live[j].connected = true; s_live[j].pv_w = pv; s_live[j].w = w; s_live[j].soc = soc;
                s_live[j].pv_unknown = c.pv_miss; s_live[j].w_unknown = c.byd_miss;
                s_live[j].soc_unknown = c.soc_miss;
                /* Validity per field (mb_dev_pv_ok ...): what this round
                 * measured, not what the zeroed outputs happen to say. */
                s_live[j].pv_meas  = c.pv_v || c.deye_present;
                s_live[j].w_meas   = c.bydW_v || c.deye_v || c.deye_ac_v;
                s_live[j].soc_meas = c.byd_v || c.deye_v;
                /* The control-critical grid value is NOT set here any more:
                 * poll_device() publishes it the moment the power answer is
                 * in (grid_publish), with that moment as its age -- not after
                 * the phase block and the energy counters. Still ONLY from a
                 * real grid source: the Deye's CT input (reg 619) used to be
                 * accepted when no grid meter was configured, but that is the
                 * value our own emulation last sent it -- the loop fed itself.
                 * It is still shown (agg_task), never regulated on. Without a
                 * grid meter the value simply ages out, and do_slave() handles
                 * that (bridge, then silence). And only from the ACTIVE grid
                 * meter: a second one is shown, never mixed in
                 * (modbus_tcp_grid_slot). */
            }
            portEXIT_CRITICAL(&s_mux);
            if (!current) {
                ESP_LOGW(TAG, "slot %d: answer belongs to the previous device "
                              "configuration -- dropped", j);
                /* A failed read may have left half a frame on the line. */
                if (r != 0 && !s_stream_ok[slot]) sk_close(slot, MBT_CL_RECONF);
                break;                      /* start over with the new list */
            }

            /* BYD charged/discharged energy (byd_energy.h). A gap of up to
             * three poll intervals is still bridged, a longer one skipped. */
            if (r == 0 && c.bydW_v) {
                uint32_t iv  = devs[j].poll_ms ? devs[j].poll_ms : MB_DEFAULT_POLL_MS;
                uint32_t gap = iv * MB_DEV_STALE_FACTOR;
                byd_energy_sample(j, c.bydW, fnow, gap < 30000 ? 30000 : gap);
            }

            /* A read that failed but left the stream intact (no answer at
             * all, or a Modbus exception) is simply asked again at the next
             * interval, on the SAME connection. Dropping it cost ~5 s every
             * time -- 2 s timeout, close, 3 s back-off, reconnect -- and it
             * is the reconnect that a one-connection gateway like the Eltako
             * ZGW sometimes refuses for good (2026-12-16). Three in a row and
             * the connection is rebuilt after all. */
            static uint8_t soft_fails[MB_MAX_DEVICES];
            if (r == 0) {
                soft_fails[slot] = 0;
            } else if (s_stream_ok[slot] && ++soft_fails[slot] < 3) {
                ESP_LOGW(TAG, "no data from %s id%u (%s/%s) -- asking again on the same connection (%u)",
                         ip, devs[j].slave, modbus_tcp_mfr_name(devs[j].mfr),
                         modbus_tcp_role_name(devs[j].role), soft_fails[slot]);
            } else {
                soft_fails[slot] = 0;
                ESP_LOGW(TAG, "read failed %s id%u (%s/%s) -- reconnecting", ip,
                         devs[j].slave, modbus_tcp_mfr_name(devs[j].mfr),
                         modbus_tcp_role_name(devs[j].role));
                sk_close(slot, MBT_CL_READ_FAIL);
                trouble = true;
                /* Carry on with the rest of this IP instead of abandoning the
                 * round. A single dead unit used to starve everyone sharing its
                 * address: a Fronius Smart Meter on unit 240 was never read
                 * again once the inverter on unit 1 switched off at dusk.
                 * The socket is always dropped first and rebuilt here -- after a
                 * timeout it may be desynced, and reusing it could hand device B
                 * the late answer meant for device A. If the reconnect fails,
                 * the `s_sk[slot] < 0` branch above marks the remaining devices as
                 * failed without further I/O, and the round backs off. */
                if (k + 1 < ndue) {
                    int tmo   = devs[slot].timeout_ms ? devs[slot].timeout_ms : MB_DEFAULT_TIMEOUT_MS;
                    int io_ms = tmo < 2000 ? 2000 : tmo;
                    s_sk[slot] = sk_connect(slot, ip, port, tmo, io_ms);
                    strncpy(s_sk_ip[slot], ip, sizeof(s_sk_ip[slot]) - 1); s_sk_ip[slot][sizeof(s_sk_ip[slot]) - 1] = '\0';
                    s_sk_port[slot] = port;
                }
            }
        }

        xSemaphoreGive(s_io_mx[slot]);

        /* Back off hard after a failed connect/read so a non-responding inverter
         * (e.g. a Fronius datalogger still holding its old slot after a reboot)
         * is retried every few seconds, not several times a second. */
        if (trouble) vTaskDelay(pdMS_TO_TICKS(3000));
        else         vTaskDelay(pdMS_TO_TICKS(nap > 0 ? nap : 50));
    }
}

/* ------------------------- SLS export guard ---------------------------
 * The decision lives in sls_guard.h (pure, host-tested). Here is only what it
 * needs from the device: the mode, a grid reading that is allowed to steer,
 * and the configured fuse rating. */
static volatile bool s_sls_blind;
bool modbus_tcp_sls_blind(void) { return s_sls_blind; }

/* ------------------------- SLS import guard ---------------------------
 * 2026-12-24: the export guard only ever watched a forced DISCHARGE. A night
 * charge from the grid (Deye at 13 kW, the BYD and the house on top) drew
 * 27.8 kW -- 40 A a phase against a 35 A SLS switch, which tripped. Now a
 * forced CHARGE is watched as well: the worst phase's import may reach 90 %
 * of the SLS rating; above it the Deye's charge power comes down (its loop
 * runs on all three phases, so a phase over by X costs 3 X of charge power).
 * The same decision as for the export (sls_guard_decide_fb): prompt down,
 * urgent past 2 kW, back up only after a minute of headroom, never above
 * the power the order asked for. */
static volatile bool s_sls_imp_blind, s_sls_imp_floor;
bool modbus_tcp_sls_import_blind(void) { return s_sls_imp_blind; }
bool modbus_tcp_sls_import_at_floor(void) { return s_sls_imp_floor; }

/* Room kept free for a load that is about to come (the BYD's grid charge,
 * energy_mgr.c): counted as if it were drawn already, for a minute. */
static volatile uint32_t s_imp_rsv_ms;
static volatile int      s_imp_rsv_w;
void modbus_tcp_sls_import_reserve(int w)
{
    s_imp_rsv_w  = w > 0 ? w : 0;
    s_imp_rsv_ms = now_ms() ? now_ms() : 1;
}
static float imp_reserve_ph(void)
{
    uint32_t at = s_imp_rsv_ms;
    if (!at || (uint32_t)(now_ms() - at) > 60000u) return 0.0f;
    return (float)s_imp_rsv_w / 3.0f;
}

/* What a charge may start with (deye_ctrl_set_charge_cap): what the Deye
 * charges now plus what every phase has free under the guard's limit. No
 * fresh meter value: the floor -- a guard that sees nothing lets nothing
 * through. SLS guard off: the wish. */
static int sls_charge_cap(int user_w)
{
    uint8_t a = nvs_store_get_sls_a();
    if (a == 0) return user_w;
    float p[3] = { 0 }, tot = 0;
    bool ph  = modbus_tcp_grid_phases_fresh(p, MB_GRID_MAX_AGE_MS);
    bool any = ph || modbus_tcp_grid_w_fresh(&tot, MB_GRID_MAX_AGE_MS);
    if (!any) return DEYE_POWER_FLOOR;
    float worst = tot / 3.0f;
    if (ph) { worst = p[0]; if (p[1] > worst) worst = p[1]; if (p[2] > worst) worst = p[2]; }
    /* called from whoever places the order (httpd, MQTT, the manager): the
     * live record is too big for their stacks and a static is not theirs */
    float cur = 0.0f;
    mb_deye_live_t *l = malloc(sizeof(*l));
    if (l) {
        modbus_rtu_get_deye_live(l);
        if (l->valid && l->online && (l->blocks & MB_DEYE_BLK_BAT) && l->age_ms < 6000 && isfinite(l->bat_p) &&
            l->bat_p < 0) cur = -l->bat_p;
        free(l);
    }
    float room = (float)a * 230.0f * 0.9f - SLS_IMP_HYST_PH_W - worst - imp_reserve_ph();
    int w = (int)(cur + 3.0f * room);
    if (w > 0) w -= w % SLS_STEP_W;
    if (w < DEYE_POWER_FLOOR) w = DEYE_POWER_FLOOR;
    return w < user_w ? w : user_w;
}

static void sls_import_tick(const deye_power_snap_t *snap, uint8_t sls_a)
{
    static sls_imp_state_t st;
    static uint32_t s_logged_seq;
    sls_imp_bind(&st, snap->seq);
    float p[3] = { 0 }, tot = 0;
    bool ph  = modbus_tcp_grid_phases_fresh(p, MB_GRID_MAX_AGE_MS);
    bool any = ph || modbus_tcp_grid_w_fresh(&tot, MB_GRID_MAX_AGE_MS);
    s_sls_imp_blind = sls_a != 0 && !any;
    if (s_sls_imp_blind && snap->power_w > DEYE_POWER_FLOOR) {
        /* No meter value younger than MB_GRID_MAX_AGE_MS: the charge used to
         * go on at its last power, unseen. Down to the floor until the meter
         * is back; the way up again is the ordinary one (room for 30 s). */
        static uint32_t s_blind_seq;
        if (deye_ctrl_set_throttled(snap->seq, snap->rev, DEYE_POWER_FLOOR) == ESP_OK && s_blind_seq != snap->seq) {
            s_blind_seq = snap->seq;
            ctl_log("SLS-Schutz", "Kein frischer Netzz\xc3\xa4hler-Messwert: Deye-Ladung %d \xe2\x86\x92 %d W, "
                    "bis der Z\xc3\xa4hler wieder misst", snap->power_w, DEYE_POWER_FLOOR);
        }
    }
    if (!any || sls_a == 0) { st.room_ms = 0; s_sls_imp_floor = false; return; }
    float worst = tot / 3.0f;                       /* no phases: assume an even split */
    if (ph) { worst = p[0]; if (p[1] > worst) worst = p[1]; if (p[2] > worst) worst = p[2]; }
    worst += imp_reserve_ph();
    float limit_ph = (float)sls_a * 230.0f * 0.9f;
    /* what the Deye charges right now (cell side, a few % under the AC side) */
    static mb_deye_live_t l;
    modbus_rtu_get_deye_live(&l);
    float measured = (l.valid && l.online && (l.blocks & MB_DEYE_BLK_BAT) && l.age_ms < 6000 && isfinite(l.bat_p))
                         ? (l.bat_p < 0 ? -l.bat_p : 0.0f) : NAN;
    sls_decision_t d = sls_import_decide(worst, limit_ph, snap->power_w, snap->user_power_w, measured, now_ms(),
                                         DEYE_POWER_FLOOR, &st);
    s_sls_imp_floor = d.excess_w > 0 && snap->power_w <= DEYE_POWER_FLOOR;
    if (!d.write) return;
    if (deye_ctrl_set_throttled(snap->seq, snap->rev, d.target_w) != ESP_OK) return;
    if (d.excess_w > 0) {
        ESP_LOGW(TAG, "SLS import guard: worst phase %.0f W over %.0f W (SLS %u A)%s -- charge %d -> %d W",
                 worst, limit_ph, (unsigned)sls_a, d.urgent ? ", urgent" : "", snap->power_w, d.target_w);
        if (s_logged_seq != snap->seq) {          /* once per order in the control log */
            s_logged_seq = snap->seq;
            ctl_log("SLS-Schutz", "Netzbezug %.1f A je Phase \xc3\xbc" "ber %.1f A (SLS %u A): Deye-Ladung %d \xe2\x86\x92 %d W",
                    worst / 230.0f, limit_ph / 230.0f, (unsigned)sls_a, snap->power_w, d.target_w);
        }
    } else {
        ESP_LOGI(TAG, "SLS import guard: room on every phase -- charge back up %d -> %d W", snap->power_w, d.target_w);
    }
}

static void sls_guard_tick(void)
{
    static sls_guard_state_t st;

    /* A protection function must read the CONTROL value with its age bound,
     * not the display aggregate: that one can be a substitute (the Deye's own
     * CT) and carries no age limit, so the guard could throttle -- or fail to
     * throttle -- on a dead sensor. */
    float grid_w = 0;
    uint8_t sls_a = nvs_store_get_sls_a();
    /* The order, its version, request, wish and read-back in ONE step (F08):
     * read one by one, a new order could slip in between, and the correction
     * computed from the old one's 10 kW land on the new one's 2 kW. */
    deye_power_snap_t snap;
    deye_ctrl_power_snapshot(&snap);
    if (snap.mode == DEYE_MODE_FORCE_CHARGE) sls_import_tick(&snap, sls_a);
    else { s_sls_imp_blind = false; s_sls_imp_floor = false; }
    bool discharging = snap.mode == DEYE_MODE_FORCE_DISCHARGE;
    sls_guard_bind(&st, snap.seq);                 /* the state belongs to ONE order */
    bool fresh = discharging && modbus_tcp_grid_w_fresh(&grid_w, MB_GRID_MAX_AGE_MS);
    /* Discharging with the guard switched on but nothing to steer by: the
     * limit is NOT being watched. Said out loud (ctl_who, "ohne Messwert")
     * instead of looking like a guard that has nothing to do. */
    s_sls_blind = discharging && sls_a != 0 && !fresh;
    if (!discharging) st.unconf = false;           /* a wait belongs to one discharge */
    if (!fresh) {
        st.below_ms = 0;
        return;
    }
    if (sls_a == 0) { st.below_ms = 0; return; }   /* guard switched off */

    /* max_export = SLS_A x 3 phases x 230 V x 0.9 */
    float max_export_w = (float)sls_a * 3.0f * 230.0f * 0.9f;
    float export_w     = -grid_w;                  /* grid negative = export */
    /* Requested, read back, and when the meter looked -- three different
     * things (sls_guard_decide_fb). `applied` is the REQUEST; whether the
     * inverter holds it is fb.confirmed. A sample whose age cannot be told
     * (the meter was reconfigured this instant) counts as old: no step on
     * it, the next one is a poll away. */
    int   applied      = snap.power_w;
    sls_feedback_t fb  = { .confirmed = snap.confirmed, .confirmed_w = snap.confirmed_w,
                           .conf_age_ms = snap.conf_age_ms, .sample_age_ms = UINT32_MAX };
    if (!modbus_tcp_grid_age_ms(&fb.sample_age_ms)) fb.sample_age_ms = UINT32_MAX;

    static bool s_wait_logged;
    sls_decision_t d = sls_guard_decide_fb(export_w, max_export_w, applied,
                                           snap.user_power_w, now_ms(),
                                           DEYE_POWER_MIN, &st, &fb);
    if (d.waiting && d.excess_w > 0 && !s_wait_logged) {
        s_wait_logged = true;
        ESP_LOGW(TAG, "SLS guard: %.0f W over, but %d W is not confirmed yet (inverter last "
                      "read back %d W) -- not reducing twice for the same excess",
                 d.excess_w, applied, fb.confirmed_w);
    } else if (!d.waiting) {
        s_wait_logged = false;
    }
    if (!d.write) return;

    /* Refused = the order or its set-points changed since the snapshot (a
     * new order, also of the same mode; a retune; no discharge any more):
     * the correction was for something no longer in force, nothing was
     * written. The next round decides afresh for what stands then. */
    if (deye_ctrl_set_throttled(snap.seq, snap.rev, d.target_w) != ESP_OK) return;

    if (d.excess_w > 0)
        ESP_LOGW(TAG, "SLS guard: export %.0f W is %.0f W over the %.0f W limit "
                      "(SLS %u A)%s -- %d -> %d W",
                 export_w, d.excess_w, max_export_w, (unsigned)sls_a,
                 d.urgent ? ", urgent" : "", applied, d.target_w);
    else
        ESP_LOGI(TAG, "SLS guard: export %.0f W has headroom under %.0f W "
                      "-- stepping back up %d -> %d W",
                 export_w, max_export_w, applied, d.target_w);
}

/* Where the sun stands, for judging a PV source that delivers nothing
 * (mb_pv_src_judge). Unknown without a clock or a location. */
static mb_sun_t sun_now(void)
{
    float elev = 0.0f;
    bool  known = pv_forecast_sun_elev((int64_t)time(NULL), &elev);
    return mb_sun_judge(known, elev);
}

/* An enabled device that books PV into the sum: a Fronius inverter or a
 * production meter. (A Deye over TCP is only the fallback when nothing else
 * delivers PV; a Fronius with role BATTERY books none.) */
static bool pv_expected(const mb_dev_cfg_t *d)
{
    if (!d->enabled || d->ip[0] == '\0') return false;
    return d->role == MB_ROLE_PRODMETER ||
           (d->role == MB_ROLE_INVERTER && d->mfr == MB_MFR_FRONIUS);
}

/* Aggregator: applies reconfig, then every AGG_TICK_MS rebuilds the energy
 * model from the per-device contributions the workers filled, and updates the UI. */
static void agg_task(void *arg)
{
    (void)arg;
    for (;;) {
        if (s_reconf) { s_reconf = false; reconfigure_apply(); }

        agg_t contrib[MB_MAX_DEVICES]; bool valid[MB_MAX_DEVICES]; int cnt;
        bool bat_seen[MB_MAX_DEVICES];
        uint32_t ok_ms[MB_MAX_DEVICES]; uint16_t iv[MB_MAX_DEVICES];
        mb_rtu_deye_t rtu_d; int gidx;
        portENTER_CRITICAL(&s_mux);
        cnt = s_dev_count;
        gidx = s_grid_idx;
        memcpy(contrib, s_contrib, sizeof(contrib));
        memcpy(valid,   s_valid,   sizeof(valid));
        memcpy(bat_seen, s_bat_seen, sizeof(bat_seen));
        memcpy(ok_ms,   s_ok_ms,   sizeof(ok_ms));
        mb_pv_src_t src[MB_MAX_DEVICES];
        memset(src, 0, sizeof(src));
        for (int i = 0; i < MB_MAX_DEVICES; i++) {
            iv[i] = s_devs[i].poll_ms ? s_devs[i].poll_ms : MB_DEFAULT_POLL_MS;
            src[i].expected = i < cnt && pv_expected(&s_devs[i]);
        }
        rtu_d = s_rtu_deye;
        portEXIT_CRITICAL(&s_mux);

        agg_t a = {0};
        bool has_any = false;
        bool bat_missing = false;     /* a battery's power is not coming in */
        bool pv_missing  = false;     /* a producing unit cannot state its PV */
        uint32_t anow = now_ms();
        for (int i = 0; i < cnt; i++) {
            /* The last PV value it delivered stays known after it has gone
             * quiet: it says whether it went out asleep or under load. */
            if (valid[i] && contrib[i].pv_v) { src[i].had = true; src[i].pv = contrib[i].pv; }
            if (!valid[i]) continue;
            /* Drop a device that has gone quiet, instead of carrying its last
             * value forever (PV at night, see MB_DEV_STALE_*). */
            uint32_t max_age = (uint32_t)iv[i] * MB_DEV_STALE_FACTOR;
            if (max_age < MB_DEV_STALE_MIN_MS) max_age = MB_DEV_STALE_MIN_MS;
            if ((uint32_t)(anow - ok_ms[i]) > max_age) {
                if (bat_seen[i]) bat_missing = true;
                continue;
            }
            has_any = true;
            agg_t *c = &contrib[i];
            src[i].fresh = true; src[i].pv_v = c->pv_v; src[i].pv_miss = c->pv_miss;
            /* A value from a device that is not an expected source (there is
             * none today) still counts as it always did. */
            if (!src[i].expected) { a.pv += c->pv; if (c->pv_v) a.pv_v = true; }
            if (c->netz_v && i == gidx) { a.netz = c->netz; a.netz_v = true; }
            /* SoC and power are judged separately: a hybrid whose AC or DC
             * read failed still delivers its SoC, but no power. */
            if (c->byd_v)  { a.bydSoc = c->bydSoc; a.byd_v = true; }
            if (c->bydW_v) { a.bydW = c->bydW; a.bydW_v = true; }
            else if (c->byd_v || c->byd_miss) bat_missing = true;
            if (c->pv_miss) pv_missing = true;
            if (c->deye_v) { a.deyeW = c->deyeW; a.deyeSoc = c->deyeSoc; a.deye_v = true; }
            if (c->deye_ac_v) { a.deye_ac = c->deye_ac; a.deye_ac_v = true; }
            if (c->deye_present) {
                a.deye_mppt = c->deye_mppt; a.deye_ct = c->deye_ct;
                a.deye_load = c->deye_load; a.deye_present = true;
            }
        }

        /* RTU Deye (modbus_rtu.c) is the SoC source and overrides reg-590; only
         * while FRESH, else it would ghost after the Deye-read bus is turned off. */
        mb_rtu_deye_state_t rtu_st = mb_rtu_deye_judge(&rtu_d, now_ms(), MB_RTU_DEYE_MAX_AGE_MS);
        bool  tcp_deye_v = a.deye_v;          /* the battery register over TCP */
        float tcp_deye_w = a.deyeW;
        if (rtu_st == MB_RTU_DEYE_OK) {
            a.deyeW = rtu_d.w; a.deyeSoc = rtu_d.soc; a.deye_v = true;
        }

        /* The Deye's share of the balance. A Deye that is read over RS485 and
         * does not answer -- explicitly failed, or gone quiet -- leaves a
         * hole unless its AC meter still delivers: unknown, not zero. Without
         * any Deye there is simply no such term (mb_deye_term). */
        float deye_pw = 0.0f;
        bool  deye_missing = false;
        bool  deye_pw_v = mb_deye_term(a.deye_ac_v, a.deye_ac, tcp_deye_v, tcp_deye_w,
                                       rtu_st, rtu_d.w, &deye_pw, &deye_missing);
        if (deye_missing) bat_missing = true;

        /* The expected PV sources, each judged: delivered, asleep by night
         * (a measured 0 W) or a hole by day (mb_pv_sum). With a hole the
         * others' production is only a PART: it used to stand as the total,
         * and house balance and load profile took 3 kW for 6. */
        mb_pv_sum_t ps;
        mb_pv_sum(src, cnt, sun_now(), &ps);
        a.pv += ps.pv;
        if (ps.pv_v) a.pv_v = true;
        if (ps.partial) pv_missing = true;
        static bool was_partial;
        if (ps.partial != was_partial) {
            was_partial = ps.partial;
            if (ps.partial) ESP_LOGW(TAG, "agg: %u PV source(s) not delivering by day -- "
                                          "PV sum is partial (%.0f W), no house balance",
                                     (unsigned)ps.n_gap, (double)a.pv);
            else            ESP_LOGI(TAG, "agg: all PV sources accounted for again");
        }
        float pv_part = (pv_missing && has_any && plausible_w(a.pv)) ? a.pv : NAN;

        /* A unit that produces but could not say how much makes the PV sum a
         * guess: no PV value, and so no house balance, this round. */
        if (pv_missing) a.pv_v = false;
        if (!a.pv_v   && a.deye_present && !pv_missing) { a.pv = a.deye_mppt; a.pv_v = true; }
        if (!a.netz_v && a.deye_present) { a.netz = a.deye_ct;  a.netz_v = true; }

        if (mb_house_balance(a.pv_v, a.pv, a.netz_v, a.netz, a.bydW_v, a.bydW,
                             deye_pw_v, deye_pw, bat_missing, &a.haus)) {
            a.haus_v = true;
        } else if (a.deye_present && !(a.pv_v && a.netz_v) && !pv_missing) {
            a.haus = a.deye_load; a.haus_v = true;   /* pure-Deye fallback */
        }

        /* Second plausibility gate: the primary filter is in poll_device();
         * this catches anything that slips through (e.g. RTU-fed values).
         * What fails it has no value this round, like a source that is gone. */
        if (a.pv_v   && !plausible_w(a.pv))   { ESP_LOGW(TAG, "agg: implausible pv %.0f W skipped",   a.pv);   a.pv_v = false; }
        if (a.haus_v && !plausible_w(a.haus)) { ESP_LOGW(TAG, "agg: implausible haus %.0f W skipped", a.haus); a.haus_v = false; }
        if (a.netz_v && !plausible_w(a.netz)) { ESP_LOGW(TAG, "agg: implausible netz %.0f W skipped", a.netz); a.netz_v = false; }
        if (deye_pw_v && !plausible_w(deye_pw)) { ESP_LOGW(TAG, "agg: implausible deye %.0f W skipped", deye_pw); deye_pw_v = false; }
        if (a.bydW_v && !plausible_w(a.bydW)) { ESP_LOGW(TAG, "agg: implausible byd %.0f W skipped",  a.bydW); a.bydW_v = false; }

        /* Every quantity is written on EVERY round, with its value or with
         * NAN. This used to sit behind `has_any` and wrote only what was
         * valid: the BYD's last SoC and power, the grid, the house and the PV
         * value of a device that had dropped out stayed in s_st for as long as
         * any other device answered -- and for ever once none did. An
         * RTU-only setup (no TCP device at all) never got its Deye values in
         * here either. */
        int connected = 0;
        portENTER_CRITICAL(&s_mux);
        for (int i = 0; i < cnt; i++) if (s_live[i].connected) connected++;
        if (has_any) s_st.poll_count++;
        s_st.pv_w     = a.pv_v   ? a.pv   : NAN;
        s_st.pv_part_w = a.pv_v  ? NAN    : pv_part;
        s_st.house_w  = a.haus_v ? a.haus : NAN;
        s_st.grid_w   = a.netz_v ? a.netz : NAN;
        s_st.deye_w   = deye_pw_v ? deye_pw : NAN;
        s_st.deye_soc = a.deye_v ? a.deyeSoc : NAN;
        s_st.byd_w    = a.bydW_v ? a.bydW   : NAN;
        s_st.byd_soc  = a.byd_v  ? a.bydSoc : NAN;
        s_st.dev_count = cnt;
        s_st.connected = connected;
        portEXIT_CRITICAL(&s_mux);

        sls_guard_tick();

        /* The tiles follow the same rule, on every round: this used to be
         * skipped as soon as no TCP device was connected, which left the last
         * numbers standing on the glass exactly when all of them were gone. */
        if (app_lvgl_lock(100)) {
            if (a.pv_v)    ui_flow_set_pv(a.pv / 1000.0f);     else ui_flow_clear_pv();
            if (a.haus_v)  ui_flow_set_house(a.haus / 1000.0f); else ui_flow_clear_house();
            if (a.netz_v)  ui_flow_set_grid(a.netz / 1000.0f); else ui_flow_clear_grid();
            /* The state of charge may be unknown while the power is not (no
             * SoC source, or a register that held no percentage: NAN). The
             * tile takes a number -- 0 as before, never the NAN. */
            if (deye_pw_v) ui_flow_set_deye(deye_pw / 1000.0f, (a.deye_v && mb_val_ok(a.deyeSoc)) ? a.deyeSoc : 0.0f); else ui_flow_clear_deye();
            /* SoC known, power not: NAN = "Leistung unbekannt" on the tile,
             * not 0 kW, which read as "idle". */
            if (a.byd_v)   ui_flow_set_byd(a.bydW_v ? a.bydW / 1000.0f : NAN, a.bydSoc); else ui_flow_clear_byd();
            bat_cost_status_t bs;
            bat_cost_get(&bs);
            ui_flow_set_bat_price(bs.deye.valid ? bs.deye.out_ct : NAN,
                                  (bs.byd.valid && a.byd_v) ? bs.byd.out_ct : NAN);
            app_lvgl_unlock();
        }

        vTaskDelay(pdMS_TO_TICKS(AGG_TICK_MS));
    }
}

/* --------------------------- public API -------------------------------- */

const char *modbus_tcp_mfr_name(uint8_t mfr)
{
    switch (mfr) {
    case MB_MFR_FRONIUS: return "Fronius";
    case MB_MFR_DEYE:    return "Deye";
    case MB_MFR_ELTAKO:  return "Eltako";
    default:             return "?";
    }
}

const char *modbus_tcp_role_name(uint8_t role)
{
    switch (role) {
    case MB_ROLE_GRID:      return "Netz-Zaehler";
    case MB_ROLE_PRODMETER: return "Erzeugungs-Zaehler";
    case MB_ROLE_INVERTER:  return "Wechselrichter";
    case MB_ROLE_BATTERY:   return "Batterie";
    case MB_ROLE_DEYE_METER:return "Deye-AC-Zaehler";
    default:                return "?";
    }
}

esp_err_t modbus_tcp_start(void)
{
    portENTER_CRITICAL(&s_mux);
    st_clear_values();     /* nothing measured yet -- not "0 W" */
    portEXIT_CRITICAL(&s_mux);
    byd_energy_init();     /* stored sums first: the workers feed them */
    deye_ctrl_set_charge_cap(sls_charge_cap);
    mbt_set_cfg(nvs_store_get_mbt_level(), nvs_store_get_mbt_mask());
    for (int i = 0; i < MB_MAX_DEVICES; i++)
        if (!s_io_mx[i] && !(s_io_mx[i] = xSemaphoreCreateMutex())) return ESP_FAIL;

    /* One worker per device slot (each polls its own IP concurrently) + one
     * aggregator that builds the energy model and drives the UI. */
    for (int i = 0; i < MB_MAX_DEVICES; i++) {
        char name[16];
        snprintf(name, sizeof(name), "mb_w%d", i);
        /* Pinned to core 0: LVGL/touch owns core 1 (see app_lvgl_start), so the
         * poll workers never compete with the UI for CPU. */
        if (xTaskCreatePinnedToCore(worker_task, name, 4096, (void *)(intptr_t)i,
                                    MB_PRIO_BG, NULL, 0) != pdPASS) {
            return ESP_FAIL;
        }
    }
    if (xTaskCreatePinnedToCore(agg_task, "mb_agg", 5120, NULL, MB_PRIO_BG, NULL, 0) != pdPASS) {
        return ESP_FAIL;
    }
    return ESP_OK;
}

void modbus_tcp_reconfigure(void) { s_reconf = true; }

void modbus_tcp_get_status(modbus_tcp_status_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s_mux);
    *out = s_st;
    portEXIT_CRITICAL(&s_mux);
}

bool modbus_tcp_get_phases(int idx, mb_phases_t *out)
{
    if (!out || idx < 0 || idx >= MB_MAX_DEVICES) return false;
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    portENTER_CRITICAL(&s_mux);
    *out = s_ph[idx];
    if (out->valid) out->age_ms = (uint32_t)(now - s_ph_ms[idx]);
    portEXIT_CRITICAL(&s_mux);
    return out->valid;
}

bool modbus_tcp_get_energy(int idx, mb_energy_t *out)
{
    if (!out || idx < 0 || idx >= MB_MAX_DEVICES) return false;
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    portENTER_CRITICAL(&s_mux);
    en_slot_t e = s_en[idx];
    portEXIT_CRITICAL(&s_mux);
    memset(out, 0, sizeof(*out));
    if (!e.imp.valid || !e.exp.valid) return false;
    uint32_t ai = (uint32_t)(now - e.imp.ms), ae = (uint32_t)(now - e.exp.ms);
    out->valid      = true;
    out->age_ms     = ai > ae ? ai : ae;                       /* the older one */
    out->import_kwh = e.imp.val / 100.0;
    out->export_kwh = e.exp.val / 100.0;
    return true;
}

static volatile uint8_t s_slow_gain_pct = MB_SLOW_GAIN_DEFAULT_PCT;

float modbus_tcp_grid_ctrl_gain(void)
{
    portENTER_CRITICAL(&s_mux);
    int g = s_grid_idx;
    bool slow = g >= 0 && s_devs[g].mfr == MB_MFR_FRONIUS;
    portEXIT_CRITICAL(&s_mux);
    return slow ? (float)s_slow_gain_pct / 100.0f : 1.0f;
}

void modbus_tcp_set_slow_gain_pct(int pct)
{
    if (pct < 5) pct = 5;
    if (pct > 100) pct = 100;
    s_slow_gain_pct = (uint8_t)pct;
    ESP_LOGW(TAG, "damping for a late meter (Fronius): %d %% of the deviation", pct);
}

int modbus_tcp_get_slow_gain_pct(void) { return s_slow_gain_pct; }

int modbus_tcp_grid_slot(void)
{
    portENTER_CRITICAL(&s_mux);
    int g = s_grid_idx;
    portEXIT_CRITICAL(&s_mux);
    return g;
}

esp_err_t modbus_tcp_set_grid_meter(int idx)
{
    mb_dev_cfg_t devs[MB_MAX_DEVICES];
    int n = modbus_tcp_get_devices(devs, MB_MAX_DEVICES);
    if (idx < 0 || idx >= n || !devs[idx].enabled || devs[idx].role != MB_ROLE_GRID)
        return ESP_ERR_INVALID_ARG;
    for (int i = 0; i < n; i++) devs[i].ctrl = (i == idx) ? 1 : 0;
    ESP_LOGW(TAG, "grid meter for the Deye -> slot %d (%s, %s id%u)", idx,
             devs[idx].name[0] ? devs[idx].name : modbus_tcp_mfr_name(devs[idx].mfr),
             devs[idx].ip, devs[idx].slave);
    esp_err_t e = nvs_store_set_mb_devices(devs, (size_t)n * sizeof(mb_dev_cfg_t));
    if (e != ESP_OK) return e;
    /* No reconfiguration: every grid meter is polled all the time, so the
     * new one's next reading is at most a poll away. A full reload dropped
     * every device's state and SunSpec layout and left the Deye bridged with
     * 0 W for many seconds per switch. Only the choice changes -- and the
     * control value is invalid until the NEW meter has delivered one. */
    portENTER_CRITICAL(&s_mux);
    bool same_list = (n == s_dev_count);
    if (same_list) {
        for (int i = 0; i < n; i++) s_devs[i].ctrl = devs[i].ctrl;
        s_grid_idx   = idx;
        /* No new generation: the devices are the same, and grid_publish()
         * checks the slot against s_grid_idx at the moment it stores. */
        s_gc.valid   = false;
        s_gc_inval_ms = now_ms();
    }
    portEXIT_CRITICAL(&s_mux);
    if (!same_list) modbus_tcp_reconfigure();      /* list changed underneath: reload */
    return ESP_OK;
}

bool modbus_tcp_grid_phases_fresh(float p[3], uint32_t max_age_ms)
{
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    bool ok = false;
    portENTER_CRITICAL(&s_mux);
    int g = s_grid_idx;
    /* The Deye runs one control loop per phase and needs each phase's REAL
     * value: shown the same number on all three (total/3) it cannot see its
     * phases drift apart, and they did -- 9 kW on L2 against -1.5 kW on L1/L3
     * with a balanced total (2026-12-16, build 422). So the phases of the
     * Fronius Smart Meter are forwarded like the Eltako's (same L1..L3 order,
     * compared side by side that day). What made them unusable in 418-421 was
     * their AGE -- read every 3-4 s behind the inverter on a shared
     * connection and then served for up to 12 s. Both are fixed at the source
     * (same_group, MB_CTRL_MAX_AGE_MS); a meter role is still required, an
     * inverter's U x I snapshot never steers. */
    /* ...and only phases that are not OLDER than the total they would
     * replace (modbus_tcp_grid_split, which the emulation uses, estimates
     * from the older ones instead). */
    if (g >= 0 && s_devs[g].role == MB_ROLE_GRID &&
        mb_gridctl_fresh(&s_gc, now, max_age_ms, NULL) &&
        s_ph[g].valid && (uint32_t)(now - s_ph_ms[g]) <= max_age_ms &&
        (int32_t)(s_ph_ms[g] - s_gc.rx_ms) >= 0) {
        if (p) { p[0] = s_ph[g].p[0]; p[1] = s_ph[g].p[1]; p[2] = s_ph[g].p[2]; }
        ok = true;
    }
    portEXIT_CRITICAL(&s_mux);
    return ok;
}

mb_split_t modbus_tcp_grid_split(float p[3], uint32_t max_age_ms)
{
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    mb_split_t r = MB_SPLIT_EVEN;
    float total = 0.0f, out[3] = { 0.0f, 0.0f, 0.0f };
    bool have = false;
    portENTER_CRITICAL(&s_mux);
    int g = s_grid_idx;
    if (mb_gridctl_fresh(&s_gc, now, max_age_ms, &total)) {
        /* A meter role is required, see modbus_tcp_grid_phases_fresh(). */
        bool ph_ok = g >= 0 && s_devs[g].role == MB_ROLE_GRID && s_ph[g].valid;
        r = mb_phase_split(total, s_gc.rx_ms, ph_ok, ph_ok ? s_ph[g].p : out,
                           ph_ok ? s_ph_ms[g] : 0, now, max_age_ms, out);
        have = true;
    }
    portEXIT_CRITICAL(&s_mux);
    if (have && p) { p[0] = out[0]; p[1] = out[1]; p[2] = out[2]; }
    return r;
}

bool modbus_tcp_grid_w_fresh(float *out_w, uint32_t max_age_ms)
{
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    bool ok;
    portENTER_CRITICAL(&s_mux);
    ok = mb_gridctl_fresh(&s_gc, now, max_age_ms, out_w);
    portEXIT_CRITICAL(&s_mux);
    return ok;
}

bool modbus_tcp_grid_age_ms(uint32_t *age_ms)
{
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    portENTER_CRITICAL(&s_mux);
    bool     valid = s_gc.valid;
    uint32_t age   = (uint32_t)(now - (valid ? s_gc.rx_ms : s_gc_inval_ms));
    portEXIT_CRITICAL(&s_mux);
    if (age_ms) *age_ms = age;
    return valid;
}

int modbus_tcp_cmp_meters(uint8_t slot[MB_CMP_METERS])
{
    portENTER_CRITICAL(&s_mux);
    int n = s_cmp_n;
    if (slot) memcpy(slot, s_cmp_slot, sizeof(s_cmp_slot));
    portEXIT_CRITICAL(&s_mux);
    return n;
}

mb_cmp_t *modbus_tcp_cmp_snapshot(int64_t *now_ms_out)
{
    portENTER_CRITICAL(&s_mux);
    bool on = s_cmp && s_cmp_n >= 2;
    portEXIT_CRITICAL(&s_mux);
    if (!on) return NULL;
    mb_cmp_t *c = heap_caps_malloc(sizeof(*c), MALLOC_CAP_SPIRAM);
    if (!c) return NULL;
    /* Section by section, so the workers are never kept out for longer than
     * one 64-byte copy. A section is only ever written while it is the
     * current one, and the evaluation leaves that one out -- the copy needs
     * no consistency across sections. s_cmp is never freed once set. */
    portENTER_CRITICAL(&s_mux);
    c->first = s_cmp->first;
    portEXIT_CRITICAL(&s_mux);
    for (int i = 0; i < MB_CMP_SLOTS; i++) {
        portENTER_CRITICAL(&s_mux);
        c->s[i] = s_cmp->s[i];
        portEXIT_CRITICAL(&s_mux);
    }
    if (now_ms_out) *now_ms_out = esp_timer_get_time() / 1000;
    return c;
}

int modbus_tcp_get_device_live(mb_dev_live_t *out, int max)
{
    portENTER_CRITICAL(&s_mux);
    int n = s_live_count < max ? s_live_count : max;
    for (int i = 0; i < n; i++) out[i] = s_live[i];
    portEXIT_CRITICAL(&s_mux);
    return n;
}

int modbus_tcp_get_devices(mb_dev_cfg_t *out, int max)
{
    uint8_t raw[MB_MAX_DEVICES * sizeof(mb_dev_cfg_t)];
    size_t len = sizeof(raw);
    mb_dev_cfg_t tmp[MB_MAX_DEVICES];
    int n = 0;
    if (nvs_store_get_mb_devices(raw, &len) == ESP_OK) {
        n = modbus_tcp_cfg_decode(raw, len, tmp, MB_MAX_DEVICES);
        if (n < 0) n = 0;
    }
    if (n > max) n = max;
    for (int i = 0; i < n; i++) out[i] = tmp[i];
    return n;
}

esp_err_t modbus_tcp_set_devices(const mb_dev_cfg_t *list, int count)
{
    if (count < 0) count = 0;
    if (count > MB_MAX_DEVICES) count = MB_MAX_DEVICES;
    esp_err_t e = nvs_store_set_mb_devices(list, (size_t)count * sizeof(mb_dev_cfg_t));
    if (e == ESP_OK) modbus_tcp_reconfigure();
    return e;
}
