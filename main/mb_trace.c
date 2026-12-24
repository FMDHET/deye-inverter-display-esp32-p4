#include "mb_trace.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_attr.h"
#include "freertos/FreeRTOS.h"

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

/* The ring lives in PSRAM: 512 x 36 B is too much for internal DRAM, which
 * the TLS handshakes need (see the note in modbus_tcp.h on the socket pool). */
static EXT_RAM_BSS_ATTR mbt_rec_t s_ring[MBT_RING];
static uint32_t    s_seq;                    /* last assigned               */
static EXT_RAM_BSS_ATTR mbt_stats_t s_win[MBT_DEVS], s_tot[MBT_DEVS];
static uint32_t    s_last_req_up[MBT_DEVS];  /* 0 = none yet                */
static uint8_t     s_level, s_mask = 0xFF;
static bool        s_inited;                 /* stats start at the first record */

static void stats_init(mbt_stats_t *s, uint32_t up)
{
    memset(s, 0, sizeof(*s));
    s->start_up_ms = up;
    s->last_ok_up  = up;
    s->lat_min     = UINT32_MAX;
}

static int hist_bucket(uint32_t ms)
{
    static const uint16_t lim[MBT_HIST - 1] = { 50, 100, 200, 500, 1000, 2000 };
    for (int i = 0; i < MBT_HIST - 1; i++) if (ms < lim[i]) return i;
    return MBT_HIST - 1;
}

static void stats_add(mbt_stats_t *s, const mbt_rec_t *r)
{
    if (r->kind == MBT_CONNECT) {
        if (r->res == MBT_OK)                s->conn_ok++;
        else if (r->res == MBT_NO_SOCKET)  { s->conn_fail++; s->no_socket++; }
        else                                 s->conn_fail++;
        return;
    }
    if (r->kind == MBT_CLOSE) { s->closes++; return; }

    s->req++;
    if (r->gap_ms > s->gap_req_max) s->gap_req_max = r->gap_ms;
    uint32_t done = r->up_ms + r->dur_ms;
    if (r->res == MBT_OK) {
        s->ok++;
        if (r->dur_ms >= MBT_SLOW_MS) s->slow++;
        if (r->dur_ms < s->lat_min) s->lat_min = r->dur_ms;
        if (r->dur_ms > s->lat_max) s->lat_max = r->dur_ms;
        s->lat_sum += r->dur_ms;
        s->hist[hist_bucket(r->dur_ms)]++;
        uint32_t g = done - s->last_ok_up;
        if (g > s->gap_ok_max) s->gap_ok_max = g;
        s->last_ok_up = done;
        s->fail_run = 0;
        return;
    }
    if (r->res == MBT_TIMEOUT)        s->timeout++;
    else if (r->res == MBT_EXCEPTION) { s->exc++; s->last_exc = r->exc; }
    else                              s->other++;
    /* An exception is still an answer -- it took that long to arrive. */
    if (r->res == MBT_EXCEPTION) s->hist[hist_bucket(r->dur_ms)]++;
    if (++s->fail_run > s->fail_run_max) s->fail_run_max = s->fail_run;
}

void mbt_record(mbt_rec_t *rec)
{
    if (!rec || rec->dev >= MBT_DEVS) return;
    portENTER_CRITICAL(&s_mux);
    if (!s_inited) {
        for (int i = 0; i < MBT_DEVS; i++) { stats_init(&s_win[i], rec->up_ms); stats_init(&s_tot[i], rec->up_ms); }
        s_inited = true;
    }
    rec->seq = ++s_seq;
    if (rec->kind == MBT_READ) {
        uint32_t last = s_last_req_up[rec->dev];
        rec->gap_ms = last ? rec->up_ms - last : 0;
        s_last_req_up[rec->dev] = rec->up_ms ? rec->up_ms : 1;
    }
    s_ring[rec->seq % MBT_RING] = *rec;
    stats_add(&s_win[rec->dev], rec);
    stats_add(&s_tot[rec->dev], rec);
    portEXIT_CRITICAL(&s_mux);
}

uint32_t mbt_last_seq(void)
{
    portENTER_CRITICAL(&s_mux);
    uint32_t s = s_seq;
    portEXIT_CRITICAL(&s_mux);
    return s;
}

int mbt_since(uint32_t after, mbt_rec_t *out, int max, uint32_t *lost)
{
    int n = 0;
    uint32_t gone = 0;
    portENTER_CRITICAL(&s_mux);
    uint32_t last = s_seq;
    uint32_t oldest = last > MBT_RING ? last - MBT_RING + 1 : 1;
    if (after > last) after = last;                 /* counter went backwards */
    uint32_t from = after + 1;
    if (from < oldest) { gone = oldest - from; from = oldest; }
    for (uint32_t q = from; q <= last && n < max; q++) out[n++] = s_ring[q % MBT_RING];
    portEXIT_CRITICAL(&s_mux);
    if (lost) *lost = gone;
    return n;
}

bool mbt_stats(int dev, bool window, bool reset_window, uint32_t now_up_ms, mbt_stats_t *out)
{
    if (dev < 0 || dev >= MBT_DEVS || !out) return false;
    portENTER_CRITICAL(&s_mux);
    mbt_stats_t *s = window ? &s_win[dev] : &s_tot[dev];
    *out = *s;
    if (window && reset_window) {
        stats_init(&s_win[dev], now_up_ms);
        s_win[dev].fail_run = out->fail_run;      /* a run spans windows     */
    }
    portEXIT_CRITICAL(&s_mux);
    if (out->lat_min == UINT32_MAX) out->lat_min = 0;
    return true;
}

void mbt_set_cfg(uint8_t level, uint8_t mask)
{
    if (level > MBT_LVL_ALL) level = MBT_LVL_ALL;
    portENTER_CRITICAL(&s_mux);
    s_level = level; s_mask = mask;
    portEXIT_CRITICAL(&s_mux);
}

void mbt_get_cfg(uint8_t *level, uint8_t *mask)
{
    portENTER_CRITICAL(&s_mux);
    if (level) *level = s_level;
    if (mask)  *mask  = s_mask;
    portEXIT_CRITICAL(&s_mux);
}

bool mbt_wanted(const mbt_rec_t *r, uint8_t level, uint8_t mask)
{
    if (!r || r->dev >= MBT_DEVS || !(mask & (1u << r->dev))) return false;
    if (level >= MBT_LVL_ALL) return true;
    if (level == MBT_LVL_OFF) return false;
    return r->kind != MBT_READ || r->res != MBT_OK || r->dur_ms >= MBT_SLOW_MS;
}

const char *mbt_res_name(uint8_t res)
{
    static const char *const n[MBT_RES_COUNT] = {
        "ok", "timeout", "peer_closed", "send_fail", "exception", "bad_frame",
        "bad_len", "foreign", "io_error", "connect_fail", "no_socket",
    };
    return res < MBT_RES_COUNT ? n[res] : "?";
}

const char *mbt_kind_name(uint8_t kind)
{
    switch (kind) {
    case MBT_READ:    return "read";
    case MBT_CONNECT: return "connect";
    case MBT_CLOSE:   return "close";
    default:          return "?";
    }
}

const char *mbt_close_name(uint8_t reason)
{
    switch (reason) {
    case MBT_CL_READ_FAIL: return "read_fail";
    case MBT_CL_RECONF:    return "reconfig";
    case MBT_CL_BORROWED:  return "borrower_broken";
    default:               return "";
    }
}

const char *mbt_exc_name(uint8_t exc)
{
    switch (exc) {
    case 0x01: return "illegal function";
    case 0x02: return "illegal data address";
    case 0x03: return "illegal data value";
    case 0x04: return "server device failure";
    case 0x05: return "acknowledge";
    case 0x06: return "server device busy";
    case 0x0A: return "gateway path unavailable";
    case 0x0B: return "gateway target failed to respond";
    default:   return NULL;
    }
}

const char *mbt_level_name(uint8_t level)
{
    switch (level) {
    case MBT_LVL_OFF:    return "off";
    case MBT_LVL_ERRORS: return "errors";
    case MBT_LVL_ALL:    return "all";
    default:             return "?";
    }
}

int mbt_level_parse(const char *s)
{
    if (!s) return -1;
    if (!strcmp(s, "off")    || !strcmp(s, "0")) return MBT_LVL_OFF;
    if (!strcmp(s, "errors") || !strcmp(s, "1")) return MBT_LVL_ERRORS;
    if (!strcmp(s, "all")    || !strcmp(s, "2")) return MBT_LVL_ALL;
    return -1;
}

int mbt_mask_parse(const char *s)
{
    if (!s || !*s) return -1;
    if (!strcmp(s, "*") || !strcmp(s, "all")) return 0xFF;
    int m = 0;
    while (*s) {
        if (*s < '0' || *s >= '0' + MBT_DEVS) return -1;
        m |= 1 << (*s - '0');
        s++;
        if (*s == ',') { s++; if (!*s) return -1; }
        else if (*s) return -1;
    }
    return m;
}

/* Bounded append: returns the new offset, or -1 once something did not fit. */
static int put(char *b, size_t cap, int o, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));
static int put(char *b, size_t cap, int o, const char *fmt, ...)
{
    if (o < 0 || (size_t)o >= cap) return -1;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b + o, cap - (size_t)o, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)(o + n) >= cap) return -1;
    return o + n;
}

int mbt_rec_json(const mbt_rec_t *r, const char *name, const char *ip, char *buf, size_t cap)
{
    int o = 0;
    o = put(buf, cap, o, "{\"seq\":%lu,\"t\":", (unsigned long)r->seq);
    if (r->wall_ms > 0) {
        time_t tt = (time_t)(r->wall_ms / 1000);
        struct tm tm;
        localtime_r(&tt, &tm);
        char ts[24];
        strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%S", &tm);
        o = put(buf, cap, o, "\"%s.%03d\"", ts, (int)(r->wall_ms % 1000));
    } else {
        o = put(buf, cap, o, "null");
    }
    o = put(buf, cap, o, ",\"up\":%lu,\"dev\":%u", (unsigned long)r->up_ms, r->dev);
    if (name && name[0]) o = put(buf, cap, o, ",\"name\":\"%s\"", name);
    if (ip && ip[0])     o = put(buf, cap, o, ",\"ip\":\"%s\"", ip);
    o = put(buf, cap, o, ",\"ev\":\"%s\",\"res\":\"%s\",\"ms\":%u",
            mbt_kind_name(r->kind), mbt_res_name(r->res), r->dur_ms);
    if (r->kind == MBT_READ) {
        o = put(buf, cap, o, ",\"u\":%u,\"fc\":%u,\"a\":%u,\"n\":%u,\"tid\":%u,\"gap\":%lu",
                r->unit, r->fc, r->addr, r->count, r->tid, (unsigned long)r->gap_ms);
        if (r->skipped) o = put(buf, cap, o, ",\"skip\":%u", r->skipped);
    }
    if (r->res == MBT_EXCEPTION) {
        const char *en = mbt_exc_name(r->exc);
        o = put(buf, cap, o, ",\"exc\":%u", r->exc);
        if (en) o = put(buf, cap, o, ",\"exc_txt\":\"%s\"", en);
    }
    if (r->err)    o = put(buf, cap, o, ",\"err\":%d", r->err);
    if (r->reason) o = put(buf, cap, o, ",\"why\":\"%s\"", mbt_close_name(r->reason));
    o = put(buf, cap, o, "}");
    return o;
}

int mbt_stats_json(int dev, const mbt_stats_t *s, uint32_t now_up_ms, const char *name,
                   const char *extra, char *buf, size_t cap)
{
    uint32_t answered = s->ok;
    uint32_t avg = answered ? (uint32_t)(s->lat_sum / answered) : 0;
    /* A stretch without a good answer that is still running counts too. */
    uint32_t open_gap = now_up_ms - s->last_ok_up;
    uint32_t gap_ok = s->gap_ok_max > open_gap ? s->gap_ok_max : open_gap;
    int o = 0;
    o = put(buf, cap, o, "{\"dev\":%d", dev);
    if (name && name[0]) o = put(buf, cap, o, ",\"name\":\"%s\"", name);
    o = put(buf, cap, o,
            ",\"win_s\":%lu,\"req\":%lu,\"ok\":%lu,\"timeout\":%lu,\"exc\":%lu,\"other\":%lu,"
            "\"slow\":%lu,\"conn_ok\":%lu,\"conn_fail\":%lu,\"no_socket\":%lu,\"closes\":%lu,"
            "\"lat_min\":%lu,\"lat_avg\":%lu,\"lat_max\":%lu,"
            "\"hist\":[%lu,%lu,%lu,%lu,%lu,%lu,%lu],"
            "\"fail_run\":%lu,\"fail_run_max\":%lu,\"gap_ok_max\":%lu,\"gap_req_max\":%lu",
            (unsigned long)((now_up_ms - s->start_up_ms) / 1000),
            (unsigned long)s->req, (unsigned long)s->ok, (unsigned long)s->timeout,
            (unsigned long)s->exc, (unsigned long)s->other, (unsigned long)s->slow,
            (unsigned long)s->conn_ok, (unsigned long)s->conn_fail,
            (unsigned long)s->no_socket, (unsigned long)s->closes,
            (unsigned long)s->lat_min, (unsigned long)avg, (unsigned long)s->lat_max,
            (unsigned long)s->hist[0], (unsigned long)s->hist[1], (unsigned long)s->hist[2],
            (unsigned long)s->hist[3], (unsigned long)s->hist[4], (unsigned long)s->hist[5],
            (unsigned long)s->hist[6],
            (unsigned long)s->fail_run, (unsigned long)s->fail_run_max,
            (unsigned long)gap_ok, (unsigned long)s->gap_req_max);
    if (s->exc) o = put(buf, cap, o, ",\"last_exc\":%u", s->last_exc);
    if (extra && extra[0]) o = put(buf, cap, o, ",%s", extra);
    o = put(buf, cap, o, "}");
    return o;
}

void mbt_reset_all(void)
{
    portENTER_CRITICAL(&s_mux);
    memset(s_ring, 0, sizeof(s_ring));
    memset(s_last_req_up, 0, sizeof(s_last_req_up));
    s_seq = 0; s_level = 0; s_mask = 0xFF; s_inited = false;
    memset(s_win, 0, sizeof(s_win)); memset(s_tot, 0, sizeof(s_tot));
    portEXIT_CRITICAL(&s_mux);
}
