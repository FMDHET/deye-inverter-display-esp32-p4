#include "fronius_storage.h"
#include "esp_attr.h"
#include "nvs_store.h"
#include "modbus_tcp.h"

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "fr_stor";

/* ------------------------------ constants ------------------------------ */

#define FS_TIMEOUT_MS      3000   /* connect and each read/write (host fake) */
#define FS_BORROW_WAIT_MS  8000   /* the poll may be mid-round on that address */
#define FS_READ_EVERY_S    30     /* status poll period                     */
#define FS_LOCK_WAIT_MS    15000  /* tick waits this long for set_reserve   */
#define FS_RESYNC          4      /* foreign frames skipped per request     */
#define FS_WALK_MAX        64     /* models walked before giving up         */
#define FS_FORCE_RVRT_S    600    /* dead-man revert for a forced mode, where the device has one */
#define FS_CAP_HYST        2.0f   /* charge cap: off again this many points below */
/* A forced discharge whose measured state of charge went missing is kept for
 * this long (untouched: no reapply, no timer refresh), then taken back. The
 * same patience the Deye side has with its own SoC. */
#define FS_SOC_GRACE_S     120
/* A device chosen although its model 124 shows no state of charge (no
 * battery attached?) is looked for again this often while another candidate
 * could be the one with the storage. */
#define FS_RESCAN_S        600
#define M1_ID              1      /* SunSpec common model                    */
#define M1_SN_OFF          48     /* serial number: 16 registers of text     */
#define M1_SN_REGS         16
#define FS_SN_LEN          32

#define SUNS_HI            0x5375 /* "Su" */
#define SUNS_LO            0x6E53 /* "nS" */
#define M124_ID            124
#define M124_LEN           24     /* payload registers                       */
#define M124_REGS          (2 + M124_LEN)   /* header + payload, one read   */

#define CTL_CHARGE_LIM     0x0001 /* StorCtl_Mod bit0: InWRte in force      */
#define CTL_DISCHARGE_LIM  0x0002 /* StorCtl_Mod bit1: OutWRte in force     */

/* SunSpec "not implemented" markers. */
#define SS_NI_U16          0xFFFF
#define SS_NI_I16          0x8000

/* Model 124 payload layout (offsets from the first payload register, i.e.
 * model start + 2). Order as read from the device and as in the SunSpec spec. */
enum {
    F_WCHAMAX = 0, F_WCHAGRA, F_WDISCHAGRA, F_STORCTL_MOD, F_VACHAMAX,
    F_MINRSVPCT, F_CHASTATE, F_STORAVAL, F_INBATV, F_CHAST,
    F_OUTWRTE, F_INWRTE, F_WINTMS, F_RVRTTMS, F_RMPTMS, F_CHAGRISET,
    F_WCHAMAX_SF, F_WCHADISCHAGRA_SF, F_VACHAMAX_SF, F_MINRSVPCT_SF,
    F_CHASTATE_SF, F_STORAVAL_SF, F_INBATV_SF, F_INOUTWRTE_SF,
};
_Static_assert(F_INOUTWRTE_SF == M124_LEN - 1, "model 124 layout");

/* Modbus function codes. */
#define FC_READ_HOLDING    0x03
#define FC_WRITE_MULTIPLE  0x10
#define MBT_MAX_READ       125
#define MBT_MAX_WRITE      123
#define MBT_MAX_ADU        260

/* Internal result codes. Negative = failure; the connection struct carries
 * the detail for the user-facing message. */
enum {
    FS_OK          =  0,
    FS_E_IO        = -1,   /* send/recv failed or timed out             */
    FS_E_FRAME     = -2,   /* answer is not a valid Modbus-TCP frame    */
    FS_E_EXC       = -3,   /* Modbus exception                          */
    FS_E_FOREIGN   = -4,   /* frame for another transaction/unit        */
    FS_E_VERIFY    = -5,   /* written, but the read-back differs        */
    FS_E_NOTFOUND  = -6,   /* no SunSpec map / no model 124             */
    FS_E_NODEV     = -7,   /* no Fronius inverter configured            */
    FS_E_CONNECT   = -8,   /* TCP connect failed                        */
    FS_E_SF        = -9,   /* scale factor missing / value unencodable  */
    FS_E_BASE      = -10,  /* a base value to change, but none is known */
    FS_E_STORE     = -11,  /* the originals could not be saved: no new setting */
    FS_E_STORE_BASE = -12, /* a changed base value could not be saved: not taken */
    FS_E_DEVPEND   = -13,  /* our settings sit in a device that left the list: restore first */
    FS_E_SWAP      = -14,  /* another inverter answers where the one on record was: nothing is written */
};

/* ------------------------------ I/O hooks -------------------------------
 * The socket layer is the only part that cannot run on the host. It sits
 * behind four function pointers so the host suite can put a simulated
 * inverter (a register map) there and run everything above it unchanged:
 * framing, the model walk, the write/verify sequences and their timing. */
typedef struct {
    int  (*open)(const char *ip, uint16_t port, int timeout_ms); /* handle >= 0 */
    int  (*send)(int h, const uint8_t *buf, int len);            /* 0 = all sent */
    int  (*recv)(int h, uint8_t *buf, int len);                  /* 0 = exactly len */
    void (*close)(int h, bool broken);                           /* broken: a transaction failed */
} fs_io_t;

#ifndef FRONIUS_STORAGE_HOST_TEST
#include "lwip/sockets.h"
#include <errno.h>
#include <fcntl.h>

/* No connection of our own: the batch runs on the one the Modbus-TCP poll
 * keeps to this address anyway (modbus_tcp_borrow). The datalogger sees one
 * client, and a batch no longer needs a free socket on our side -- the
 * second connection per batch used to fail exactly when the pool was
 * tight. The poll of that address waits while we hold it. */
static int  s_own_sock = -1;          /* a connection of our own, see sock_open */
static bool fs_restore_owed(void);

/* Is ip:port still an enabled Modbus-TCP device? */
static bool addr_configured(const char *ip, uint16_t port)
{
    static EXT_RAM_BSS_ATTR mb_dev_cfg_t devs[MB_MAX_DEVICES];
    int n = modbus_tcp_get_devices(devs, MB_MAX_DEVICES);
    if (n > MB_MAX_DEVICES) n = MB_MAX_DEVICES;
    for (int i = 0; i < n; i++)
        if (devs[i].enabled && !strcmp(devs[i].ip, ip) && (devs[i].port ? devs[i].port : 502) == port)
            return true;
    return false;
}

static int own_connect(const char *ip, uint16_t port, int timeout_ms)
{
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port   = htons(port);
    if (inet_pton(AF_INET, ip, &sa.sin_addr) != 1) return -1;
    int sk = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sk < 0) return -1;
    struct timeval tv = { .tv_sec = timeout_ms / 1000, .tv_usec = (timeout_ms % 1000) * 1000 };
    setsockopt(sk, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sk, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    int fl = fcntl(sk, F_GETFL, 0);
    fcntl(sk, F_SETFL, fl | O_NONBLOCK);
    int r = connect(sk, (struct sockaddr *)&sa, sizeof(sa));
    if (r != 0 && errno == EINPROGRESS) {
        fd_set ws;
        FD_ZERO(&ws);
        FD_SET(sk, &ws);
        struct timeval ctv = tv;
        int so_err = 0;
        socklen_t sl = sizeof(so_err);
        if (select(sk + 1, NULL, &ws, NULL, &ctv) == 1 &&
            getsockopt(sk, SOL_SOCKET, SO_ERROR, &so_err, &sl) == 0 && so_err == 0)
            r = 0;
    }
    if (r != 0) { close(sk); return -1; }
    fcntl(sk, F_SETFL, fl);
    return sk;
}

static int sock_open(const char *ip, uint16_t port, int timeout_ms)
{
    int h = modbus_tcp_borrow(ip, port, FS_BORROW_WAIT_MS);
    if (h >= 0) return h;
    /* The poll has no connection to lend when the device was removed,
     * switched off or re-addressed in the settings. If the inverter at the
     * OLD address still carries our settings, the restore must not depend on
     * the device list: for that one purpose we connect ourselves.
     * fs_restore_owed() is only true inside a restore-only session. */
    if (!fs_restore_owed() || addr_configured(ip, port) || s_own_sock >= 0) return -1;
    h = own_connect(ip, port, timeout_ms);
    if (h >= 0) {
        s_own_sock = h;
        ESP_LOGW(TAG, "%s:%u is no longer in the device list -- own connection for the restore", ip, port);
    }
    return h;
}

static int sock_send(int h, const uint8_t *buf, int len)
{
    int sent = 0;
    while (sent < len) {
        int r = send(h, buf + sent, len - sent, 0);
        if (r <= 0) return -1;
        sent += r;
    }
    return 0;
}

static int sock_recv(int h, uint8_t *buf, int len)
{
    int got = 0;
    while (got < len) {
        int r = recv(h, buf + got, len - got, 0);
        if (r <= 0) return -1;            /* timeout, reset or orderly close */
        got += r;
    }
    return 0;
}

static void sock_close(int h, bool broken)
{
    if (h >= 0 && h == s_own_sock) { close(h); s_own_sock = -1; return; }
    modbus_tcp_give_back(h, broken);
}

static const fs_io_t s_sock_io = { sock_open, sock_send, sock_recv, sock_close };
static const fs_io_t *s_io = &s_sock_io;
#else
static const fs_io_t *s_io;               /* the host suite installs its fake */
#endif

/* --------------------------- pure: framing ------------------------------ */

static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static uint16_t get16(const uint8_t *p)   { return (uint16_t)((p[0] << 8) | p[1]); }

/* FC03 request ADU. Always 12 bytes. */
static int mbt_build_read(uint8_t *b, uint16_t tid, uint8_t unit, uint16_t reg, uint16_t n)
{
    put16(b, tid); put16(b + 2, 0); put16(b + 4, 6);
    b[6] = unit; b[7] = FC_READ_HOLDING;
    put16(b + 8, reg); put16(b + 10, n);
    return 12;
}

/* FC16 request ADU. Returns its length, -1 if n does not fit. */
static int mbt_build_write(uint8_t *b, int max, uint16_t tid, uint8_t unit,
                           uint16_t reg, uint16_t n, const uint16_t *v)
{
    if (n == 0 || n > MBT_MAX_WRITE || max < 13 + 2 * n) return -1;
    put16(b, tid); put16(b + 2, 0); put16(b + 4, (uint16_t)(7 + 2 * n));
    b[6] = unit; b[7] = FC_WRITE_MULTIPLE;
    put16(b + 8, reg); put16(b + 10, n); b[12] = (uint8_t)(2 * n);
    for (int i = 0; i < n; i++) put16(b + 13 + 2 * i, v[i]);
    return 13 + 2 * n;
}

/* Checks shared by both answers: MBAP sanity, that the frame is the answer to
 * THIS request, and the exception path. Returns FS_OK when the function code
 * is the expected one and the PDU may be read. */
static int mbt_check(const uint8_t *a, int len, uint16_t tid, uint8_t unit,
                     uint8_t fc, uint8_t *exc)
{
    if (len < 8) return FS_E_FRAME;
    if (get16(a + 2) != 0) return FS_E_FRAME;               /* protocol id */
    if (get16(a + 4) != len - 6) return FS_E_FRAME;         /* MBAP length */
    if (get16(a) != tid || a[6] != unit) return FS_E_FOREIGN;
    if (a[7] == (fc | 0x80)) {
        if (len != 9) return FS_E_FRAME;
        if (exc) *exc = a[8];
        return FS_E_EXC;
    }
    if (a[7] != fc) return FS_E_FRAME;
    return FS_OK;
}

static int mbt_parse_read(const uint8_t *a, int len, uint16_t tid, uint8_t unit,
                          uint16_t n, uint16_t *out, uint8_t *exc)
{
    int rc = mbt_check(a, len, tid, unit, FC_READ_HOLDING, exc);
    if (rc) return rc;
    if (len != 9 + 2 * n || a[8] != 2 * n) return FS_E_FRAME;
    for (int i = 0; i < n; i++) out[i] = get16(a + 9 + 2 * i);
    return FS_OK;
}

/* The FC16 answer echoes start and count. A different echo means the device
 * wrote something other than what we asked for -- treat it as a broken frame,
 * the read-back that follows every write will say what actually happened. */
static int mbt_parse_write(const uint8_t *a, int len, uint16_t tid, uint8_t unit,
                           uint16_t reg, uint16_t n, uint8_t *exc)
{
    int rc = mbt_check(a, len, tid, unit, FC_WRITE_MULTIPLE, exc);
    if (rc) return rc;
    if (len != 12 || get16(a + 8) != reg || get16(a + 10) != n) return FS_E_FRAME;
    return FS_OK;
}

/* --------------------------- pure: scaling ------------------------------ */

/* raw * 10^sf. NAN for "not implemented" markers or an absurd exponent: a
 * missing value must stay recognisably missing, never turn into 0. */
static float ss_scale(uint16_t raw, uint16_t sf_raw, bool is_signed)
{
    int16_t sf = (int16_t)sf_raw;
    if (sf_raw == SS_NI_I16 || sf < -10 || sf > 10) return NAN;
    float v;
    if (is_signed) {
        if (raw == SS_NI_I16) return NAN;
        v = (float)(int16_t)raw;
    } else {
        if (raw == SS_NI_U16) return NAN;
        v = (float)raw;
    }
    return v * powf(10.0f, (float)sf);
}

/* Inverse of ss_scale(): the register value for `val`. false when the scale
 * factor is unusable or the result does not fit the register type. */
static bool ss_unscale(float val, uint16_t sf_raw, bool is_signed, uint16_t *out)
{
    int16_t sf = (int16_t)sf_raw;
    if (!isfinite(val) || sf_raw == SS_NI_I16 || sf < -10 || sf > 10) return false;
    float r = roundf(val / powf(10.0f, (float)sf));
    if (is_signed) {
        if (r < -32767.0f || r > 32767.0f) return false;    /* 0x8000 = NI */
        *out = (uint16_t)(int16_t)r;
    } else {
        if (r < 0.0f || r > 65534.0f) return false;         /* 0xFFFF = NI */
        *out = (uint16_t)r;
    }
    return true;
}

/* ------------------------------- state ---------------------------------- */

/* What the inverter should be doing. BLOCK comes from the energy manager,
 * CHARGE/DISCHARGE from the operator (and win over the block while they run);
 * NONE = our hands off, the originals back. */
enum { FS_M_NONE = 0, FS_M_BLOCK, FS_M_CHARGE, FS_M_DISCHARGE };

static portMUX_TYPE      s_mux = portMUX_INITIALIZER_UNLOCKED;
static fronius_storage_status_t s_st;            /* under s_mux            */
static bool              s_req_on;               /* under s_mux            */
static uint16_t          s_req_rvrt;             /* under s_mux            */
static uint32_t          s_req_seq;              /* under s_mux            */
/* The operator's forced mode -- under s_mux. Not persisted on purpose: after
 * a restart of the display nobody may be watching, so a forced charge or
 * discharge ends with it (the registers are put back, see `owed`). */
typedef struct {
    uint8_t  mode;                                /* FRONIUS_FORCE_*        */
    uint16_t w;
    int64_t  until;                               /* unix                   */
    float    soc;                                 /* stop at this SoC       */
    uint32_t seq;                                 /* the order's number, never 0 */
    uint8_t  src;                                 /* fronius_src_t          */
} fs_man_t;
static fs_man_t          s_man;
static char              s_man_end[48];          /* under s_mux            */
static uint32_t          s_man_seq;              /* under s_mux: last number given */
static uint32_t          s_man_end_seq;          /* under s_mux: the order s_man_end is about */
static uint8_t           s_req_cap;              /* under s_mux: charge cap %, 0 = off */
static bool              s_req_lock;             /* under s_mux: the operator's discharge lock */
/* s_man is the newest REQUEST and can be seconds ahead of the device: "a
 * forced mode is in force" says nothing about the order that is asked for now
 * (a confirmed charge, then a discharge requested: the charge is what the
 * registers hold). What the inverter CONFIRMED is kept by order number
 * (s_applied_seq below, published as status.force_conf*); forcing compares
 * the two when someone asks. */
static uint32_t          s_try_seq;              /* the order the last session worked on, 0 = none */

/* Serialises the network work of tick and set_reserve. Everything below is
 * only touched with it held. */
static SemaphoreHandle_t s_lock;

static struct {
    char     ip[32];
    uint16_t port;
    uint8_t  unit;
    uint16_t addr;       /* model 124 start (header), 0 = rediscover */
    uint16_t sn_reg;     /* where its serial number is read, 0 = no common model seen */
    char     sn[FS_SN_LEN];  /* serial from the common model, "" = not read */
} s_dev;

/* s_owned: we have written to the storage registers and not yet put them
 * back. Set BEFORE the first write -- a block that half-failed still has to
 * be undone -- and cleared only by a verified restore. While it is set the
 * device is never switched (the restore must reach the same inverter).
 * s_in_touched: the same for InWRte, which only the forced modes write. */
static bool     s_owned;
static bool     s_orig_known;
static uint16_t s_orig_ctl, s_orig_out, s_orig_rvrt;
static bool     s_in_known, s_in_touched;
static uint16_t s_orig_in;
/* The originals above are ONE inverter's: its serial number is kept with
 * them ("" = it gave none, or the record is older than this). An address
 * names a place, not a device -- after an exchange another inverter answers
 * there, and the originals of the old one must not be written into it. Who
 * answers is asked in every session before anything is written or taken back
 * (fs_who); two serial numbers that differ are a proven swap (fs_ident), and
 * what happens then is the operator's decision (fronius_storage_restore_*). */
static char     s_own_sn[FS_SN_LEN];
static bool     s_sn_fresh;          /* s_dev.sn was read in the session that is open */
static bool     s_swap;              /* proven swap -- as last seen, for the status   */
static bool     s_orphan;            /* s_dev left the device list -- as last seen    */
/* "This inverter ignores RvrtTms" is a property of ONE device: it is kept
 * with the identity of the inverter it was seen on (address, unit and --
 * where the common model gives one -- the serial number). s_no_revert is the
 * answer for the device in s_dev and nothing else: fs_nr_bind() sets it anew
 * whenever s_dev changes, so a successor at another address, or another
 * inverter at the same one, has its timer tried again. */
static struct {
    bool     valid;
    char     ip[32];
    uint16_t port;
    uint8_t  unit;
    char     sn[FS_SN_LEN];
} s_nr;
static bool     s_no_revert;         /* s_dev ignores RvrtTms (reads 0xFFFF)  */
/* s_dev was taken although its model 124 delivers no state of charge. */
static bool     s_dev_nobat;
static int64_t  s_sel_at;            /* unix, when that choice was made, 0 = not noted yet */
static int      s_ncand;             /* storage candidates in the list, as last counted */
/* The forced discharge and its measured SoC: the order that was started with
 * one (0 = none), when a usable value was last read, and whether the order is
 * being held without one right now. */
static uint32_t s_dis_seq;
static int64_t  s_dis_soc_at;
static bool     s_dis_hold;
static char     s_dis_note[72];      /* German, for the status; "" = nothing */
static bool     s_loaded;            /* persisted state read                 */
/* The device that carries our settings left the device list (removed,
 * replaced, re-addressed): the session on it restores and does nothing else.
 * Set by fs_session() for the session it opens, cleared when that closes. */
static bool     s_restore_only;
static bool     s_dev_pending;       /* ... as last seen, for the status      */
static bool     s_again;             /* act in the next tick as on a changed request */
/* The NVS record differs from the state in RAM: a write failed. Retried with
 * every session; until then a restart would act on the old record. */
static bool     s_rec_dirty;
/* The restore, apart from "readable": see fronius_storage_status_t. */
static bool     s_rst_due, s_rst_failed, s_rst_confirmed;
static int16_t  s_rst_rc;
static uint16_t s_rst_tries;
static int64_t  s_rst_last, s_rst_ok_at;
static char     s_rst_err[80];

/* The block state survives a restart of the display. Without it a block
 * that was in force when the display went down would stay in the inverter
 * forever: this Fronius has no working revert timer, and the RAM copy of the
 * originals is gone -- the release would then write defaults instead of the
 * operator's own limits (2026-10-21: StorCtl_Mod 3, OutWRte 26.04 %).
 *
 * The InWRte fields came later and are APPENDED with the version left at 1:
 * nvs_store reads a longer record by its prefix, so a rolled-back firmware
 * still finds and releases a block. It cannot put InWRte back, though --
 * hence fronius_storage_rollback_safe(). */
typedef struct {
    uint16_t ver;
    uint8_t  owned, orig_known, no_revert, unit;
    uint16_t ctl, out, rvrt, port;
    char     ip[32];
    uint16_t in;
    uint8_t  in_known, in_touched;
    /* Appended as well: the device `no_revert` was observed on. A record
     * without it (nr_valid 0, older firmware) proves nothing about the
     * device in use now -- the property is then found out again. */
    char     nr_ip[32];
    char     nr_sn[FS_SN_LEN];
    uint16_t nr_port;
    uint8_t  nr_unit, nr_valid;
    /* Appended as well: the serial number of the inverter the originals
     * above were read from ("" = it gave none). Firmware that does not read
     * this far restores by the address alone, as it always did; a record
     * written by such firmware comes back without it and is then "not
     * verified" here, never a swap. */
    char     own_sn[FS_SN_LEN];
} fs_rec_t;
#define FS_REC_VER 1
/* What older firmware reads must stay where it is: builds 380..438 take the
 * first 50 bytes, build 439 the first 118. */
_Static_assert(offsetof(fs_rec_t, nr_ip) == 50 && offsetof(fs_rec_t, own_sn) == 118 &&
               sizeof(fs_rec_t) == 150, "fs_rec_t is read by its prefix");

/* A serial number as it is kept, compared, shown on the pages and sent back
 * by them: without the padding, and with nothing in it that would need
 * escaping in JSON, a URL or a log line. */
static void fs_sn_clean(char sn[FS_SN_LEN])
{
    sn[FS_SN_LEN - 1] = '\0';
    size_t n = strlen(sn);
    while (n > 0 && sn[n - 1] == ' ') n--;
    sn[n] = '\0';
    for (size_t i = 0; i < n; i++) {
        char ch = sn[i];
        bool plain = (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                     ch == '.' || ch == '-' || ch == '_';
        if (!plain) sn[i] = '_';
    }
}

/* Does the remembered "no revert timer" belong to the device in s_dev? A
 * serial number known on one side only is no match: wrongly "has a timer"
 * costs one ignored write, wrongly "has none" would leave a setting without
 * its dead-man timer. */
static bool fs_nr_matches(void)
{
    return s_nr.valid && s_dev.ip[0] && !strcmp(s_nr.ip, s_dev.ip) &&
           s_nr.port == s_dev.port && s_nr.unit == s_dev.unit &&
           !strcmp(s_nr.sn, s_dev.sn);
}

static void fs_nr_bind(void) { s_no_revert = fs_nr_matches(); }

static void fs_flags_locked(void);

static bool fs_persist(void)
{
    fs_rec_t r;
    memset(&r, 0, sizeof(r));
    r.ver = FS_REC_VER;
    r.owned = s_owned; r.orig_known = s_orig_known;
    /* For a rolled-back firmware, which knows no binding: the answer for the
     * device this record names. */
    r.no_revert = s_no_revert;
    r.nr_valid = s_nr.valid; r.nr_port = s_nr.port; r.nr_unit = s_nr.unit;
    memcpy(r.nr_ip, s_nr.ip, sizeof(r.nr_ip));
    memcpy(r.nr_sn, s_nr.sn, sizeof(r.nr_sn));
    r.ctl = s_orig_ctl; r.out = s_orig_out; r.rvrt = s_orig_rvrt;
    r.in = s_orig_in; r.in_known = s_in_known; r.in_touched = s_in_touched;
    r.port = s_dev.port; r.unit = s_dev.unit;
    memcpy(r.ip, s_dev.ip, sizeof(r.ip));
    if (s_owned) memcpy(r.own_sn, s_own_sn, sizeof(r.own_sn));
    if (nvs_store_set_fs_state(&r, sizeof(r)) != ESP_OK) {
        ESP_LOGE(TAG, "block state NOT saved -- a restart now would act on the old record");
        s_rec_dirty = true;
        return false;
    }
    s_rec_dirty = false;
    return true;
}

/* May a connection of our own be opened (sock_open)? Only for a session that
 * does nothing but restore: s_owned alone says that settings of ours sit in
 * the inverter, not what the next access is going to be. */
static bool fs_restore_owed(void) { return s_owned && s_restore_only; }

static void fs_load(void)
{
    if (s_loaded) return;
    s_loaded = true;
    fs_rec_t r;
    memset(&r, 0, sizeof(r));
    if (nvs_store_get_fs_state(&r, sizeof(r)) != ESP_OK || r.ver != FS_REC_VER) return;
    /* Only what is bound to a device is taken over, and only as that: which
     * inverter it applies to is decided when one is in s_dev (fs_nr_bind),
     * never here. r.no_revert alone (older firmware) is not trusted. */
    if (r.nr_valid == 1) {
        s_nr.valid = true;
        memcpy(s_nr.ip, r.nr_ip, sizeof(s_nr.ip)); s_nr.ip[sizeof(s_nr.ip) - 1] = '\0';
        memcpy(s_nr.sn, r.nr_sn, sizeof(s_nr.sn)); fs_sn_clean(s_nr.sn);
        s_nr.port = r.nr_port; s_nr.unit = r.nr_unit;
    }
    if (!r.owned) return;
    s_owned = true;
    s_orig_known = r.orig_known;
    s_orig_ctl = r.ctl; s_orig_out = r.out; s_orig_rvrt = r.rvrt;
    s_orig_in = r.in; s_in_known = r.in_known; s_in_touched = r.in_touched;
    memcpy(s_dev.ip, r.ip, sizeof(s_dev.ip));
    s_dev.ip[sizeof(s_dev.ip) - 1] = '\0';
    s_dev.port = r.port; s_dev.unit = r.unit; s_dev.addr = 0;
    /* WHOSE originals these are comes from the record; WHO answers at that
     * address now is not known before the model walk of the first session
     * (s_dev.sn stays empty until then: no timer is assumed missing, and
     * nothing is written before the two were compared). */
    memcpy(s_own_sn, r.own_sn, sizeof(s_own_sn)); fs_sn_clean(s_own_sn);
    s_dev.sn[0] = '\0'; s_dev.sn_reg = 0;
    fs_nr_bind();
    /* Nothing asks for our setting yet: the restore is due from the first
     * second, also before the first tick got to it. */
    s_rst_due = true;
    portENTER_CRITICAL(&s_mux);
    fs_flags_locked();       /* owed, restore_needed, whose originals: from the record */
    portEXIT_CRITICAL(&s_mux);
    ESP_LOGW(TAG, "restart with our settings still in %s -- originals %s (StorCtl_Mod=%u OutWRte=%u%s)",
             s_dev.ip, s_orig_known ? "known" : "unknown", s_orig_ctl, s_orig_out,
             s_in_touched ? ", InWRte changed too" : "");
}

/* What was written last and verified at the last read. */
typedef struct { uint16_t ctl, out, in; bool set_in; } fs_tgt_t;
static bool     s_active;            /* s_applied is in force               */
static uint8_t  s_applied;           /* FS_M_*                              */
static uint16_t s_applied_w;
static bool     s_applied_cap;       /* the charge cap is part of s_tgt      */
static bool     s_cap_want;          /* SoC at the cap (with hysteresis)     */
static fs_tgt_t s_tgt;
static uint16_t s_applied_rvrt;
/* The forced order whose direction and power were read back in force (0 =
 * none). Set by the tick only after such a read-back in a session that began
 * after the order was requested -- see status.forcing. */
static uint32_t s_applied_seq;
/* The operator declared the originals on record valid for the inverter that
 * answers now (fronius_storage_restore_adopt): its own revert timer is taken
 * as the one to put back once it has been read. */
static bool     s_adopt_rvrt;
static int64_t  s_last_read, s_last_refresh;
static uint32_t s_seen_seq;
static uint16_t s_tid;
static uint32_t s_writes;            /* register writes since boot         */

/* ----------------------------- transactions ----------------------------- */

typedef struct {
    int      h;
    bool     bad;          /* the stream may be out of step: do not reuse it */
    uint8_t  unit;
    const char *ip;
    uint16_t port;
    /* detail of the last failure, for fs_errmsg() */
    uint8_t  exc;
    uint16_t reg;
    uint16_t want, got;
} fs_conn_t;

/* One complete answer ADU: MBAP first, its length field says how much
 * follows. Framing follows the length field, never an assumed size, so a
 * frame that is not ours can be consumed completely and dropped. */
static int fs_recv_adu(fs_conn_t *c, uint8_t *a, int max)
{
    if (s_io->recv(c->h, a, 7) != 0) return FS_E_IO;
    int plen = get16(a + 4);                /* unit + PDU */
    if (get16(a + 2) != 0 || plen < 2 || 6 + plen > max) return FS_E_FRAME;
    if (s_io->recv(c->h, a + 7, plen - 1) != 0) return FS_E_IO;
    return 6 + plen;
}

/* A failure that can leave an answer in flight or half read marks the
 * connection: it goes back to the poll as broken and is rebuilt. */
static int fs_mark(fs_conn_t *c, int rc)
{
    if (rc == FS_E_IO || rc == FS_E_FRAME) c->bad = true;
    return rc;
}

static int fs_read(fs_conn_t *c, uint16_t reg, uint16_t n, uint16_t *out)
{
    uint8_t q[12], a[MBT_MAX_ADU];
    if (n == 0 || n > MBT_MAX_READ) return FS_E_FRAME;
    uint16_t tid = ++s_tid;
    c->reg = reg;
    int ql = mbt_build_read(q, tid, c->unit, reg, n);
    if (s_io->send(c->h, q, ql) != 0) return fs_mark(c, FS_E_IO);
    for (int i = 0; i < FS_RESYNC; i++) {
        int len = fs_recv_adu(c, a, sizeof(a));
        if (len < 0) return fs_mark(c, len);
        int rc = mbt_parse_read(a, len, tid, c->unit, n, out, &c->exc);
        if (rc != FS_E_FOREIGN) return fs_mark(c, rc);
    }
    return fs_mark(c, FS_E_FRAME);
}

static int fs_write(fs_conn_t *c, uint16_t reg, uint16_t val)
{
    uint8_t q[16], a[MBT_MAX_ADU];
    uint16_t tid = ++s_tid;
    c->reg = reg;
    s_writes++;
    int ql = mbt_build_write(q, sizeof(q), tid, c->unit, reg, 1, &val);
    if (ql < 0) return FS_E_FRAME;
    if (s_io->send(c->h, q, ql) != 0) return fs_mark(c, FS_E_IO);
    for (int i = 0; i < FS_RESYNC; i++) {
        int len = fs_recv_adu(c, a, sizeof(a));
        if (len < 0) return fs_mark(c, len);
        int rc = mbt_parse_write(a, len, tid, c->unit, reg, 1, &c->exc);
        if (rc != FS_E_FOREIGN) return fs_mark(c, rc);
    }
    return fs_mark(c, FS_E_FRAME);
}

static void fs_close(fs_conn_t *c)
{
    if (c->h >= 0) s_io->close(c->h, c->bad);
    c->h = -1;
}

/* The serial number from the common model, as identity of the device ("" =
 * it gives none). Soft only where the inverter REFUSES the read: such a
 * device is known by its address alone. Everything else is trouble with the
 * connection and ends the session -- "no answer" must never pass for "no
 * serial number". */
static int fs_read_sn(fs_conn_t *c, uint16_t reg, char sn[FS_SN_LEN])
{
    uint16_t r[M1_SN_REGS];
    sn[0] = '\0';
    int rc = fs_read(c, reg, M1_SN_REGS, r);
    if (rc == FS_E_EXC) return FS_OK;
    if (rc != FS_OK) return rc;
    int n = 0;
    for (int i = 0; i < M1_SN_REGS && n < FS_SN_LEN - 1; i++) {
        char hi = (char)(r[i] >> 8), lo = (char)(r[i] & 0xFF);
        if (!hi) break;
        sn[n++] = hi;
        if (!lo || n >= FS_SN_LEN - 1) break;
        sn[n++] = lo;
    }
    sn[n] = '\0';
    fs_sn_clean(sn);
    return FS_OK;
}

/* What a walk of the model chain found. */
typedef struct {
    uint16_t addr;           /* model 124 start (its header), 0 = none        */
    uint16_t sn_reg;         /* register of the serial number, 0 = no common model */
    /* The chain was read to model 124 or to its end: sn (also an empty one)
     * and sn_reg are this inverter's own answer. False when the walk broke
     * off or no SunSpec map was found -- then nothing is known about it. */
    bool     walked;
    char     sn[FS_SN_LEN];
} fs_found_t;

/* Find the SunSpec map and walk its model chain to model 124. The address is
 * NOT hard-coded: it moves with the inverter's model list (an added MPPT,
 * another firmware). The serial number is read on the way. */
static int fs_find_124(fs_conn_t *c, fs_found_t *f)
{
    memset(f, 0, sizeof(*f));
    static const uint16_t bases[] = { 40000, 0, 50000 };
    for (size_t b = 0; b < sizeof(bases) / sizeof(bases[0]); b++) {
        uint16_t m[2];
        int rc = fs_read(c, bases[b], 2, m);
        if (rc == FS_E_IO) return rc;              /* dead: no point trying on */
        if (rc != FS_OK || m[0] != SUNS_HI || m[1] != SUNS_LO) continue;
        uint32_t off = (uint32_t)bases[b] + 2;
        for (int k = 0; k < FS_WALK_MAX && off + 2 <= 0xFFFF; k++) {
            uint16_t h[2];
            rc = fs_read(c, (uint16_t)off, 2, h);
            if (rc != FS_OK) return rc;
            if (h[0] == 0xFFFF || h[1] == 0) break;          /* end marker */
            if (h[0] == M1_ID && !f->sn_reg && h[1] >= M1_SN_OFF + M1_SN_REGS &&
                off + 2 + M1_SN_OFF + M1_SN_REGS <= 0xFFFF) {
                f->sn_reg = (uint16_t)(off + 2 + M1_SN_OFF);
                if ((rc = fs_read_sn(c, f->sn_reg, f->sn)) != FS_OK) return rc;
            }
            if (h[0] == M124_ID) {
                f->walked = true;
                if (h[1] < M124_LEN) return FS_E_NOTFOUND;
                f->addr = (uint16_t)off;
                return FS_OK;
            }
            off += 2u + h[1];
        }
        f->walked = true;
        return FS_E_NOTFOUND;
    }
    return FS_E_NOTFOUND;
}

/* The full model (header + payload) in one read. The header is checked every
 * time: if model 124 is no longer where we found it, the cached address is
 * stale and the next batch has to walk the chain again. */
static int fs_read_model(fs_conn_t *c, uint16_t m[M124_REGS])
{
    int rc = fs_read(c, s_dev.addr, M124_REGS, m);
    if (rc != FS_OK) return rc;
    if (m[0] != M124_ID || m[1] < M124_LEN) return FS_E_NOTFOUND;
    return FS_OK;
}

static uint16_t reg_of(int field) { return (uint16_t)(s_dev.addr + 2 + field); }

/* German message for the status page. */
static void fs_errmsg(int rc, const fs_conn_t *c, char *buf, size_t n)
{
    const char *ip = (c && c->ip) ? c->ip : "?";
    switch (rc) {
    case FS_E_NODEV:    snprintf(buf, n, "Kein Fronius-Wechselrichter (Modbus TCP) aktiv"); break;
    case FS_E_CONNECT:  snprintf(buf, n, "Keine Verbindung zu %s:%u", ip, c ? c->port : 0); break;
    case FS_E_IO:       snprintf(buf, n, "Keine Antwort von %s", ip); break;
    case FS_E_FRAME:    snprintf(buf, n, "Ungültige Modbus-Antwort von %s", ip); break;
    case FS_E_EXC:      snprintf(buf, n, "Modbus-Ausnahme %u bei Register %u",
                                 c ? c->exc : 0, c ? c->reg : 0); break;
    case FS_E_NOTFOUND: snprintf(buf, n, "SunSpec-Speichermodell 124 nicht gefunden (%s)", ip); break;
    case FS_E_VERIFY:   snprintf(buf, n, "Nicht übernommen: Register %u = %u statt %u",
                                 c ? c->reg : 0, c ? c->got : 0, c ? c->want : 0); break;
    case FS_E_SF:       snprintf(buf, n, "Skalenfaktor fehlt, Wert nicht darstellbar"); break;
    case FS_E_BASE:     snprintf(buf, n, "Ursprungswerte unbekannt -- erst die Sperre aufheben"); break;
    case FS_E_STORE:    snprintf(buf, n, "Ursprungswerte nicht speicherbar -- kein Eingriff"); break;
    case FS_E_STORE_BASE: snprintf(buf, n, "Grundwert nicht speicherbar -- nicht übernommen"); break;
    case FS_E_DEVPEND:  snprintf(buf, n, "Fronius ersetzt: erst Rücknahme an %s", ip); break;
    case FS_E_SWAP:     snprintf(buf, n, "Anderes Gerät an %.15s – Entscheidung in der Fronius-Karte", ip); break;
    default:            snprintf(buf, n, "Fehler %d", rc); break;
    }
}

static bool dev_is_candidate(const mb_dev_cfg_t *d)
{
    return d->enabled && d->mfr == MB_MFR_FRONIUS && d->role == MB_ROLE_INVERTER && d->ip[0];
}

static int fs_open(fs_conn_t *c, const char *ip, uint16_t port, uint8_t unit)
{
    memset(c, 0, sizeof(*c));
    c->ip = ip; c->port = port; c->unit = unit;
    c->h = s_io->open(ip, port, FS_TIMEOUT_MS);
    return c->h < 0 ? FS_E_CONNECT : FS_OK;
}

/* Open a connection to the storage inverter, discovering it (and model 124)
 * when nothing valid is cached. On FS_OK the connection is open and s_dev.addr
 * is set; on failure it is closed. The connection `c` refers to s_dev.ip or to
 * `cand` for its message, so both outlive the call. */
static mb_dev_cfg_t s_cand[MB_MAX_DEVICES];
_Static_assert(sizeof(((mb_dev_cfg_t *)0)->ip) == sizeof(s_dev.ip), "ip buffer sizes");

/* Is the cached device still a storage candidate in the list of n devices? */
static bool dev_listed(const mb_dev_cfg_t *l, int n)
{
    for (int i = 0; i < n; i++)
        if (dev_is_candidate(&l[i]) && !strcmp(l[i].ip, s_dev.ip) &&
            (l[i].port ? l[i].port : 502) == s_dev.port && l[i].slave == s_dev.unit)
            return true;
    return false;
}

static int fs_devices(void)
{
    int n = modbus_tcp_get_devices(s_cand, MB_MAX_DEVICES);
    if (n < 0) n = 0;
    if (n > MB_MAX_DEVICES) n = MB_MAX_DEVICES;
    return n;
}

/* Our settings sit in a device that is no longer a storage candidate in the
 * list. Which device new orders belong to is open until they are taken back
 * there. */
static bool fs_orphaned(void)
{
    return s_owned && s_dev.ip[0] && !dev_listed(s_cand, fs_devices());
}

/* A measured state of charge that can be acted on: a number from 0 to 100 %.
 * "Not implemented", a missing scale factor or a value outside the range is
 * none; 0 % is one. */
static bool soc_usable(float soc)
{
    return isfinite(soc) && soc >= 0.0f && soc <= 100.0f;
}

/* Model 124 at `addr` of the open connection: does it deliver a state of
 * charge? A Fronius without a battery carries the model too, but never a
 * value (see mb_fronius_split in modbus_tcp.h). */
static int fs_has_battery(fs_conn_t *c, uint16_t addr, bool *bat)
{
    uint16_t m[M124_REGS];
    int rc = fs_read(c, addr, M124_REGS, m);
    if (rc != FS_OK) return rc;
    if (m[0] != M124_ID || m[1] < M124_LEN) return FS_E_NOTFOUND;
    *bat = soc_usable(ss_scale(m[2 + F_CHASTATE], m[2 + F_CHASTATE_SF], false));
    return FS_OK;
}

static void fs_select(const mb_dev_cfg_t *d, uint16_t port, const fs_found_t *f, bool nobat)
{
    /* memcpy, not snprintf: GCC cannot see that d->ip is terminated and
     * fails -Wformat-truncation under -Werror. */
    memcpy(s_dev.ip, d->ip, sizeof(s_dev.ip));
    s_dev.ip[sizeof(s_dev.ip) - 1] = 0;
    s_dev.port = port; s_dev.unit = d->slave; s_dev.addr = f->addr;
    s_dev.sn_reg = f->sn_reg;
    memcpy(s_dev.sn, f->sn, sizeof(s_dev.sn));
    s_dev.sn[sizeof(s_dev.sn) - 1] = 0;
    s_dev_nobat = nobat;
    s_sel_at = 0;
    fs_nr_bind();            /* the timer property is this device's own, or unknown */
    ESP_LOGI(TAG, "%s:%u id%u: model 124 at %u%s", s_dev.ip, port, d->slave, f->addr,
             nobat ? " (no state of charge)" : "");
}

/* Walk the model chain of the inverter on the open connection and take what
 * it says about itself: its serial number -- also when it carries no storage
 * model, that is how a successor without a battery is told from a failed
 * read -- and where model 124 is. */
static int fs_walk(fs_conn_t *c)
{
    fs_found_t f;
    int rc = fs_find_124(c, &f);
    if (f.walked) {
        memcpy(s_dev.sn, f.sn, sizeof(s_dev.sn));
        s_dev.sn_reg = f.sn_reg;
        s_sn_fresh   = true;
        fs_nr_bind();        /* another inverter has a revert timer of its own */
    }
    s_dev.addr = rc == FS_OK ? f.addr : 0;
    return rc;
}

/* Is the inverter on the open connection still the one s_dev describes? The
 * connection goes to an ADDRESS; the device behind it can have been exchanged
 * since the model walk, with or without a restart of this display in between.
 * Asked once per session before anything of ours is written or taken back --
 * not for a plain status read, which costs the datalogger nothing extra. A
 * serial number that changed, appeared or went away has the chain walked
 * again: the newcomer may keep model 124 elsewhere. */
static int fs_who(fs_conn_t *c)
{
    if (s_sn_fresh || !s_dev.sn_reg) return FS_OK;
    char sn[FS_SN_LEN];
    int rc = fs_read_sn(c, s_dev.sn_reg, sn);
    if (rc != FS_OK) return rc;
    if (!strcmp(sn, s_dev.sn)) { s_sn_fresh = true; return FS_OK; }
    ESP_LOGW(TAG, "%s: serial number %s -> %s -- another inverter answers here", s_dev.ip,
             s_dev.sn[0] ? s_dev.sn : "(none)", sn[0] ? sn : "(none)");
    return fs_walk(c);
}

/* The inverter at s_dev's address against the one the originals on record
 * were read from. Only two serial numbers that DIFFER prove a swap. One
 * missing on either side (an older record, a device that gives none, a
 * refused read) proves nothing: the address then decides as it always did,
 * and the status says that the identity is not verified. */
static uint8_t fs_ident(void)
{
    if (!s_owned) return FRONIUS_IDENT_NONE;
    if (!s_own_sn[0] || !s_dev.sn[0]) return FRONIUS_IDENT_UNVERIFIED;
    return strcmp(s_own_sn, s_dev.sn) ? FRONIUS_IDENT_OTHER : FRONIUS_IDENT_SAME;
}

static int fs_session(fs_conn_t *c)
{
    memset(c, 0, sizeof(*c));
    c->h = -1;
    s_sn_fresh = false;
    int n = fs_devices();
    s_ncand = 0;
    for (int i = 0; i < n; i++) s_ncand += dev_is_candidate(&s_cand[i]);
    bool listed = s_dev.ip[0] && dev_listed(s_cand, n);

    /* Still owed a restore, but gone from the list: this session restores
     * and nothing else (the caller reads s_restore_only). */
    s_restore_only = s_owned && s_dev.ip[0] && !listed;

    /* Forget a cached device that was removed or changed in the settings --
     * unless we still owe it a restore. */
    if (s_dev.ip[0] && !s_owned && !listed) { memset(&s_dev, 0, sizeof(s_dev)); fs_nr_bind(); }

    if (s_dev.ip[0] && s_dev.addr) {
        int rc = fs_open(c, s_dev.ip, s_dev.port, s_dev.unit);
        if (rc != FS_OK) fs_close(c);
        return rc;
    }

    if (s_owned && s_dev.ip[0]) {
        /* Rediscover at the address of the inverter we changed, and only
         * there. WHO answers there comes out of the same walk (its serial
         * number, taken also when no storage model is found): another
         * inverter than the timer property was seen on has its own timer,
         * and another one than the originals were read from gets none of
         * them -- the caller compares before it writes (fs_ident). */
        int rc = fs_open(c, s_dev.ip, s_dev.port, s_dev.unit);
        if (rc == FS_OK) rc = fs_walk(c);
        if (rc != FS_OK) fs_close(c);
        return rc;
    }

    /* The device with the storage: the first candidate whose model 124
     * delivers a state of charge. One that only carries the model (a second
     * Fronius without a battery) is taken when no other has more to offer. */
    int rc = FS_E_NODEV, fb = -1;
    fs_found_t fb_f;
    memset(&fb_f, 0, sizeof(fb_f));
    for (int i = 0; i < n; i++) {
        const mb_dev_cfg_t *d = &s_cand[i];
        if (!dev_is_candidate(d)) continue;
        uint16_t port = d->port ? d->port : 502;
        rc = fs_open(c, d->ip, port, d->slave);
        if (rc == FS_OK) {
            fs_found_t f;
            rc = fs_find_124(c, &f);
            bool bat = false;
            if (rc == FS_OK) rc = fs_has_battery(c, f.addr, &bat);
            if (rc == FS_OK) {
                bool more = false;
                for (int k = i + 1; k < n; k++) more = more || dev_is_candidate(&s_cand[k]);
                if (bat || (fb < 0 && !more)) {
                    fs_select(d, port, &f, !bat);
                    s_sn_fresh = true;       /* read on this very connection */
                    c->ip = s_dev.ip;
                    return FS_OK;
                }
                if (fb < 0) { fb = i; fb_f = f; }
                ESP_LOGW(TAG, "%s: model 124 without a state of charge -- looking on", d->ip);
                fs_close(c);
                continue;
            }
        }
        ESP_LOGW(TAG, "%s: no storage model (rc=%d)", d->ip, rc);
        fs_close(c);
    }
    if (fb >= 0) {
        const mb_dev_cfg_t *d = &s_cand[fb];
        uint16_t port = d->port ? d->port : 502;
        rc = fs_open(c, d->ip, port, d->slave);
        if (rc == FS_OK) {
            /* Its serial number was read on an earlier connection: fs_who
             * asks again on this one before anything is written. */
            fs_select(d, port, &fb_f, true);
            c->ip = s_dev.ip;
            return FS_OK;
        }
        fs_close(c);
    }
    return rc;
}

/* Publish a model read into the status. */
static void fs_publish(const uint16_t m[M124_REGS], int64_t now)
{
    const uint16_t *p = m + 2;
    portENTER_CRITICAL(&s_mux);
    s_st.ok          = true;
    snprintf(s_st.ip, sizeof(s_st.ip), "%s", s_dev.ip);
    s_st.addr        = s_dev.addr;
    s_st.soc_pct     = ss_scale(p[F_CHASTATE],  p[F_CHASTATE_SF],  false);
    s_st.soc_valid   = soc_usable(s_st.soc_pct);
    s_st.reserve_pct = ss_scale(p[F_MINRSVPCT], p[F_MINRSVPCT_SF], false);
    s_st.wchamax_w   = ss_scale(p[F_WCHAMAX],   p[F_WCHAMAX_SF],   false);
    s_st.out_rte_pct = ss_scale(p[F_OUTWRTE],   p[F_INOUTWRTE_SF], true);
    s_st.in_rte_pct  = ss_scale(p[F_INWRTE],    p[F_INOUTWRTE_SF], true);
    s_st.ctl_mod     = p[F_STORCTL_MOD];
    s_st.rvrt_s      = p[F_RVRTTMS];
    s_st.cha_st      = p[F_CHAST];
    s_st.grid_charge = p[F_CHAGRISET];
    if (now) s_st.read_at = now;
    if (now && s_st.soc_valid) { s_st.soc_last_pct = s_st.soc_pct; s_st.soc_last_at = now; }
    portEXIT_CRITICAL(&s_mux);
}

/* May the operator give the open restore up? Only one that cannot go on by
 * itself: another inverter answers (it will never be made), or it has failed
 * several times in a row -- the old device is gone, or refuses. */
static bool fs_can_discard(void)
{
    return s_owned && s_rst_due &&
           (s_swap || (s_rst_failed && s_rst_tries >= FRONIUS_RESTORE_DISCARD_TRIES));
}

/* May the operator have the originals on record written into the inverter
 * that answers now? Only into a listed one that is known by a serial number
 * and whose storage model was just read -- and only originals that exist. */
static bool fs_can_adopt(void)
{
    return s_owned && s_swap && !s_orphan && s_orig_known &&
           s_dev.addr != 0 && s_dev.sn[0] != '\0' && s_st.ok;
}

/* The module's own state as the flags of the status. Caller holds s_mux. */
static void fs_flags_locked(void)
{
    s_st.force_soc_lost  = s_dis_hold;
    s_st.force_soc_until = s_dis_hold ? s_dis_soc_at + FS_SOC_GRACE_S : 0;
    memcpy(s_st.force_note, s_dis_note, sizeof(s_st.force_note));
    s_st.readable          = s_st.ok;
    s_st.own_active        = s_active && (s_applied != FS_M_NONE || s_applied_cap);
    s_st.restore_needed    = s_owned && s_rst_due;
    s_st.restore_failed    = s_rst_failed;
    s_st.restore_confirmed = s_rst_confirmed && !s_owned;
    s_st.dev_pending       = s_dev_pending;
    s_st.nvs_pending       = s_rec_dirty;
    s_st.restore_rc        = s_rst_rc;
    s_st.restore_tries     = s_rst_tries;
    s_st.restore_last      = s_rst_last;
    s_st.restore_ok_at     = s_rst_ok_at;
    memcpy(s_st.restore_err, s_rst_err, sizeof(s_st.restore_err));
    s_st.blocked   = s_active && s_applied == FS_M_BLOCK;
    /* (forcing is not kept here: it is the answer for the order that is
     * requested at the moment someone asks, see fronius_storage_get) */
    s_st.no_revert = s_no_revert;
    s_st.owed      = s_owned;
    s_st.cap_on     = s_active && s_applied_cap;
    s_st.base_known = s_owned && s_orig_known;
    s_st.base_ctl   = s_orig_ctl;
    s_st.base_out   = s_orig_out;
    s_st.base_in    = s_in_known ? s_orig_in : 0xFFFF;
    /* Confirmed is what was read back in force; the order it belongs to
     * decides whether that is the one asked for (fronius_storage_get). */
    bool conf = s_active && s_applied_seq != 0 &&
                (s_applied == FS_M_CHARGE || s_applied == FS_M_DISCHARGE);
    s_st.force_conf_seq = conf ? s_applied_seq : 0;
    s_st.force_conf     = !conf ? FRONIUS_FORCE_OFF
                        : s_applied == FS_M_CHARGE ? FRONIUS_FORCE_CHARGE : FRONIUS_FORCE_DISCHARGE;
    s_st.force_conf_w   = conf ? (isfinite(s_st.wchamax_w) && s_st.wchamax_w >= 1.0f &&
                                  (float)s_applied_w > s_st.wchamax_w
                                  ? (uint16_t)s_st.wchamax_w : s_applied_w) : 0;
    s_st.force_try_seq  = s_try_seq;
    s_st.ident       = fs_ident();
    s_st.dev_swapped = s_swap;
    s_st.can_discard = fs_can_discard();
    s_st.can_adopt   = fs_can_adopt();
    memset(s_st.restore_sn, 0, sizeof(s_st.restore_sn));
    if (s_owned) memcpy(s_st.restore_sn, s_own_sn, sizeof(s_st.restore_sn));
    memcpy(s_st.dev_sn, s_dev.sn, sizeof(s_st.dev_sn));
    s_st.port = s_dev.port;
    s_st.unit = s_dev.unit;
}

static void fs_set_err(int rc, const fs_conn_t *c, bool read_ok)
{
    char e[80] = "";
    if (rc != FS_OK) fs_errmsg(rc, c, e, sizeof(e));
    portENTER_CRITICAL(&s_mux);
    if (!read_ok) { s_st.ok = false; s_st.addr = s_dev.addr; s_st.soc_valid = false; }
    fs_flags_locked();
    snprintf(s_st.err, sizeof(s_st.err), "%s", e);
    portEXIT_CRITICAL(&s_mux);
}
_Static_assert(sizeof(((fronius_storage_status_t *)0)->restore_sn) == FS_SN_LEN &&
               sizeof(((fronius_storage_status_t *)0)->dev_sn) == FS_SN_LEN, "serial number sizes");

/* Compare a fresh read of the model with the values just written. A device
 * that acknowledges a write and keeps its old value must not count as done. */
static int fs_expect(fs_conn_t *c, const uint16_t *p, int field, uint16_t want)
{
    if (p[field] == want) return FS_OK;
    c->reg = reg_of(field); c->want = want; c->got = p[field];
    ESP_LOGE(TAG, "reg%u = %u: inverter reports %u -- NOT applied", c->reg, want, p[field]);
    return FS_E_VERIFY;
}

/* RvrtTms read-back. Whether the Fronius shows the configured value or the
 * time remaining is not documented; a countdown read a moment after the write
 * would differ by a second or two. Accept a few seconds below the written
 * value -- an ignored write shows the old value (65535 or 0) and still fails. */
#define RVRT_SLACK_S  10
static int fs_expect_rvrt(fs_conn_t *c, const uint16_t *p, uint16_t want)
{
    uint16_t got = p[F_RVRTTMS];
    if (got <= want && got + RVRT_SLACK_S >= want) return FS_OK;
    if (got == 0xFFFF) {
        /* SunSpec "not implemented": the write went in and nothing changed.
         * Seen on the Symo Hybrid 5.0-3-S, fw 0.3.30.0. Not an error of the
         * block -- a property of the device, reported as such. */
        if (!s_no_revert) {
            ESP_LOGW(TAG, "Fronius ignores InOutWRte_RvrtTms -- the block will NOT lift itself");
            /* Learned for THIS device, and kept with its identity. */
            memset(&s_nr, 0, sizeof(s_nr));
            s_nr.valid = true;
            memcpy(s_nr.ip, s_dev.ip, sizeof(s_nr.ip));
            memcpy(s_nr.sn, s_dev.sn, sizeof(s_nr.sn));
            s_nr.port = s_dev.port; s_nr.unit = s_dev.unit;
            s_no_revert = true;
            fs_persist();
        }
        return FS_OK;
    }
    c->reg = reg_of(F_RVRTTMS); c->want = want; c->got = got;
    ESP_LOGE(TAG, "reg%u = %u: inverter reports %u -- NOT applied", c->reg, want, got);
    return FS_E_VERIFY;
}

static bool fs_rate(float pct, const uint16_t *p, uint16_t *out)
{
    return ss_unscale(pct, p[F_INOUTWRTE_SF], true, out);
}

/* The registers for `mode` (w = power of the forced ones).
 *
 * The battery power has to stay inside [-InWRte, +OutWRte] of WChaMax
 * (discharge positive) while the StorCtl_Mod bits are on. A block closes the
 * upper end (OutWRte 0 %). A forced mode sets both ends to the same power with
 * opposite signs, which leaves exactly that power: charge = InWRte +P,
 * OutWRte -P; discharge = OutWRte +P, InWRte -P. Source: community write-ups
 * (libe.net "BYD Modbus", loxforum "Fronius Hybrid with Modbus TCP"), not a
 * Fronius document -- the read-back after every write is the check.
 *
 * NONE puts back what was there; with unknown originals it lifts our limit
 * (discharge bit off, rates to 100 % = no limit). */
static int fs_target(int mode, bool cap, uint16_t w, const uint16_t *p, fs_tgt_t *t)
{
    uint16_t full, zero;
    if (!fs_rate(100.0f, p, &full) || !fs_rate(0.0f, p, &zero)) return FS_E_SF;
    t->set_in = s_in_touched;
    t->in     = (s_orig_known && s_in_known) ? s_orig_in : full;
    switch (mode) {
    case FS_M_NONE:
        if (s_orig_known) { t->ctl = s_orig_ctl; t->out = s_orig_out; }
        else { t->ctl = (uint16_t)(p[F_STORCTL_MOD] & ~CTL_DISCHARGE_LIM); t->out = full; }
        break;
    case FS_M_BLOCK:
        /* bit0 (charge limit) as the operator had it */
        t->ctl = (uint16_t)((s_orig_known ? s_orig_ctl : p[F_STORCTL_MOD]) | CTL_DISCHARGE_LIM);
        t->out = zero;
        break;
    default: {
        float wmax = ss_scale(p[F_WCHAMAX], p[F_WCHAMAX_SF], false);
        if (!isfinite(wmax) || wmax < 1.0f) return FS_E_SF;
        float pct = 100.0f * ((float)w < wmax ? (float)w : wmax) / wmax;
        uint16_t pos, neg;
        if (!fs_rate(pct, p, &pos) || !fs_rate(-pct, p, &neg)) return FS_E_SF;
        t->ctl    = CTL_CHARGE_LIM | CTL_DISCHARGE_LIM;
        t->set_in = true;
        if (mode == FS_M_CHARGE) { t->in = pos; t->out = neg; }
        else                     { t->out = pos; t->in = neg; }
        return FS_OK;            /* forced: the operator's own SoC target rules, not the cap */
    }
    }
    /* The upper charge limit (the Fronius has no register for a maximum SoC):
     * charging held at 0 %, discharging as above. */
    if (cap) {
        t->set_in = true;
        t->in     = zero;
        t->ctl   |= CTL_CHARGE_LIM;
    }
    return FS_OK;
}

static bool fs_intact(const uint16_t *p)
{
    return p[F_OUTWRTE] == s_tgt.out && p[F_STORCTL_MOD] == s_tgt.ctl &&
           (!s_tgt.set_in || p[F_INWRTE] == s_tgt.in);
}

static const char *mode_name(int mode)
{
    switch (mode) {
    case FS_M_BLOCK:     return "discharge block";
    case FS_M_CHARGE:    return "forced charge";
    case FS_M_DISCHARGE: return "forced discharge";
    default:             return "release";
    }
}

/* Bring the inverter to `mode`. Order matters for what a half-done sequence
 * leaves behind:
 *  - the revert timer first (so whatever follows is time-limited), and on a
 *    release last (so the timer we set still runs if the sequence breaks off);
 *  - of the two rates the one that opens up first, the one that closes
 *    second: the allowed window never goes empty in between;
 *  - the enable bits after the values, so a limit is never active with a
 *    stale value. */
static int fs_apply(fs_conn_t *c, uint16_t m[M124_REGS], int mode, bool cap, uint16_t w, uint16_t rvrt)
{
    const uint16_t *p = m + 2;
    fs_tgt_t t;
    int rc = fs_target(mode, cap, w, p, &t);  /* encodable at all? before anything is taken */
    if (rc != FS_OK) return rc;
    bool ours = mode != FS_M_NONE || cap;     /* a setting of ours, not the release */

    if (ours && !s_owned) {
        /* Capture the originals ONCE. A model that already shows "discharge
         * limited to 0 %" or a negative rate is most likely our own setting
         * surviving a reboot of the display (the RAM copy is gone); taking
         * that as the original would make the release a no-op. */
        uint16_t zero = 0;
        fs_rate(0.0f, p, &zero);
        bool leftover = (p[F_OUTWRTE] == zero && (p[F_STORCTL_MOD] & CTL_DISCHARGE_LIM)) ||
                        (int16_t)p[F_OUTWRTE] < 0 || (int16_t)p[F_INWRTE] < 0;
        if (leftover) {
            s_orig_known = false;
            s_in_known   = false;
            ESP_LOGW(TAG, "storage already limited (OutWRte=%u InWRte=%u) -- originals unknown",
                     p[F_OUTWRTE], p[F_INWRTE]);
        } else {
            s_orig_known = true;
            s_orig_ctl  = p[F_STORCTL_MOD];
            s_orig_out  = p[F_OUTWRTE];
            s_orig_rvrt = p[F_RVRTTMS];
            s_orig_in   = p[F_INWRTE];
            s_in_known  = true;
            ESP_LOGI(TAG, "originals: StorCtl_Mod=%u OutWRte=%u InWRte=%u RvrtTms=%u",
                     s_orig_ctl, s_orig_out, s_orig_in, s_orig_rvrt);
        }
        s_owned = true;
        /* Whose originals these are: the inverter asked in this very session
         * (fs_who ran before anything is written), "" if it gives none. */
        memcpy(s_own_sn, s_dev.sn, sizeof(s_own_sn));
        /* Before the first write, see fs_rec_t -- and no write without it: a
         * setting whose originals are not on record cannot be taken back
         * after a restart. (A release never comes through here.) */
        if (!fs_persist()) {
            s_owned = false;
            s_orig_known = false;
            s_own_sn[0] = '\0';
            return FS_E_STORE;
        }
    }
    if ((mode == FS_M_CHARGE || mode == FS_M_DISCHARGE || cap) && !s_in_touched) {
        if (!s_in_known && s_orig_known) {
            /* owned since a firmware that never wrote InWRte: still the original */
            s_orig_in  = p[F_INWRTE];
            s_in_known = true;
        }
        s_in_touched = true;
        if (!fs_persist()) { s_in_touched = false; return FS_E_STORE; }
    }
    if ((rc = fs_target(mode, cap, w, p, &t)) != FS_OK) return rc;

    bool rv_first = ours && !s_no_revert;
    bool rv_last  = !ours && s_orig_known && !s_no_revert;
    if (!ours && s_orig_known && p[F_OUTWRTE] == t.out && p[F_STORCTL_MOD] == t.ctl &&
        (!t.set_in || p[F_INWRTE] == t.in) && (!rv_last || p[F_RVRTTMS] == s_orig_rvrt)) {
        /* The model just read already shows the originals (a setting that
         * never got in, or a restore that was confirmed while its marker
         * could not be cleared before a restart): nothing to write. */
        s_tgt = t;
        ESP_LOGW(TAG, "BYD release: the originals are in place already, nothing written");
        return FS_OK;
    }
    int  din  = t.set_in ? (int)(int16_t)t.in - (int)(int16_t)p[F_INWRTE] : 0;
    int  dout = (int)(int16_t)t.out - (int)(int16_t)p[F_OUTWRTE];
    bool in_first = t.set_in && din >= 0 && dout < 0;

    int      f1 = in_first ? F_INWRTE : F_OUTWRTE;
    uint16_t v1 = in_first ? t.in : t.out;
    if (rv_first && (rc = fs_write(c, reg_of(F_RVRTTMS), rvrt)) != FS_OK) return rc;
    if ((rc = fs_write(c, reg_of(f1), v1)) != FS_OK) return rc;
    if (t.set_in) {
        /* Both rates change: the opening one must really be in before the
         * closing one goes -- an ignored first write would otherwise leave
         * a window with nothing in it. */
        if ((rc = fs_read_model(c, m)) != FS_OK) return rc;
        if ((rc = fs_expect(c, p, f1, v1)) != FS_OK) return rc;
        int f2 = in_first ? F_OUTWRTE : F_INWRTE;
        if ((rc = fs_write(c, reg_of(f2), in_first ? t.out : t.in)) != FS_OK) return rc;
    }
    if ((rc = fs_write(c, reg_of(F_STORCTL_MOD), t.ctl)) != FS_OK) return rc;
    if (rv_last && (rc = fs_write(c, reg_of(F_RVRTTMS), s_orig_rvrt)) != FS_OK) return rc;

    if ((rc = fs_read_model(c, m)) != FS_OK) return rc;
    if (rv_first && (rc = fs_expect_rvrt(c, p, rvrt)) != FS_OK) return rc;
    if ((rc = fs_expect(c, p, F_OUTWRTE, t.out)) != FS_OK) return rc;
    if (t.set_in && (rc = fs_expect(c, p, F_INWRTE, t.in)) != FS_OK) return rc;
    if ((rc = fs_expect(c, p, F_STORCTL_MOD, t.ctl)) != FS_OK) return rc;
    if (rv_last && (rc = fs_expect(c, p, F_RVRTTMS, s_orig_rvrt)) != FS_OK) return rc;
    s_tgt = t;
    ESP_LOGW(TAG, "BYD %s%s %u W (OutWRte=%u InWRte=%u StorCtl_Mod=%u%s) verified", mode_name(mode),
             cap ? " + charge cap" : "", w, t.out, p[F_INWRTE], t.ctl, rv_first ? ", revert timer set" : "");
    return FS_OK;
}

/* Keep the inverter's revert timer from running out while the mode is
 * wanted. Only RvrtTms is rewritten; the rest is verified alongside. */
static int fs_refresh(fs_conn_t *c, uint16_t m[M124_REGS], uint16_t rvrt)
{
    const uint16_t *p = m + 2;
    int rc;
    if (!s_no_revert && (rc = fs_write(c, reg_of(F_RVRTTMS), rvrt)) != FS_OK) return rc;
    if ((rc = fs_read_model(c, m)) != FS_OK) return rc;
    if (!s_no_revert && (rc = fs_expect_rvrt(c, p, rvrt)) != FS_OK) return rc;
    if ((rc = fs_expect(c, p, F_OUTWRTE, s_tgt.out)) != FS_OK) return rc;
    if (s_tgt.set_in && (rc = fs_expect(c, p, F_INWRTE, s_tgt.in)) != FS_OK) return rc;
    if ((rc = fs_expect(c, p, F_STORCTL_MOD, s_tgt.ctl)) != FS_OK) return rc;
    ESP_LOGI(TAG, "%s refreshed (RvrtTms=%u)", mode_name(s_applied), rvrt);
    return FS_OK;
}

/* ------------------------------- public --------------------------------- */

bool fronius_storage_owed(void)
{
    fs_load();          /* only ever called from the energy manager task */
    portENTER_CRITICAL(&s_mux);
    bool man = s_man.mode != FRONIUS_FORCE_OFF || s_req_cap != 0 || s_req_lock;
    portEXIT_CRITICAL(&s_mux);
    return s_owned || man || s_rec_dirty;
}

bool fronius_storage_rollback_safe(void)
{
    /* The stored state is loaded at start (em_mgr_start calls
     * fronius_storage_owed() before any task runs), so this answers from the
     * first second -- also on a cold start without a clock. */
    /* Nor while another inverter answers where our settings were: older
     * firmware restores by the address alone and would write the old
     * device's originals into the newcomer. */
    return !s_in_touched && !(s_owned && s_swap);
}

void fronius_storage_get(fronius_storage_status_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s_mux);
    *out = s_st;
    out->force       = s_man.mode;
    out->force_w     = s_man.w;
    out->force_until = s_man.mode ? s_man.until : 0;
    out->force_soc   = s_man.soc;
    out->force_seq   = s_man.mode ? s_man.seq : 0;
    out->force_src   = s_man.mode ? s_man.src : (uint8_t)FRONIUS_SRC_UNKNOWN;
    out->force_end_seq = s_man_end_seq;
    /* Confirmed means: THIS order, read back in force -- never the previous
     * one that the registers may still hold for a few seconds. */
    out->forcing     = s_man.mode != FRONIUS_FORCE_OFF && s_st.force_conf_seq == s_man.seq &&
                       s_st.force_conf == s_man.mode;
    out->cap_pct     = s_req_cap;
    out->lock_req    = s_req_lock;
    memcpy(out->force_end, s_man_end, sizeof(out->force_end));
    portEXIT_CRITICAL(&s_mux);
}
_Static_assert(sizeof(((fronius_storage_status_t *)0)->force_end) == sizeof(s_man_end), "force_end size");

esp_err_t fronius_storage_block_discharge(bool on, uint16_t revert_s)
{
    if (on) {
        if (revert_s == 0) revert_s = FRONIUS_STORAGE_RVRT_DEF_S;
        if (revert_s < FRONIUS_STORAGE_RVRT_MIN_S) revert_s = FRONIUS_STORAGE_RVRT_MIN_S;
        if (revert_s > FRONIUS_STORAGE_RVRT_MAX_S) revert_s = FRONIUS_STORAGE_RVRT_MAX_S;
    }
    portENTER_CRITICAL(&s_mux);
    if (s_req_on != on || (on && s_req_rvrt != revert_s)) {
        s_req_on = on;
        s_req_rvrt = on ? revert_s : 0;
        s_req_seq++;
    }
    portEXIT_CRITICAL(&s_mux);
    return ESP_OK;
}

void fronius_storage_lock_discharge(bool on)
{
    portENTER_CRITICAL(&s_mux);
    if (s_req_lock != on) { s_req_lock = on; s_req_seq++; }
    portEXIT_CRITICAL(&s_mux);
}

void fronius_storage_set_charge_cap(uint8_t max_soc_pct)
{
    if (max_soc_pct >= 100) max_soc_pct = 0;
    portENTER_CRITICAL(&s_mux);
    if (s_req_cap != max_soc_pct) { s_req_cap = max_soc_pct; s_req_seq++; }
    portEXIT_CRITICAL(&s_mux);
}

void fronius_storage_force_stop(const char *why)
{
    portENTER_CRITICAL(&s_mux);
    if (s_man.mode) {
        s_man.mode = FRONIUS_FORCE_OFF;
        s_man_end_seq = s_man.seq;
        snprintf(s_man_end, sizeof(s_man_end), "%s", why ? why : "beendet");
        s_req_seq++;
    }
    portEXIT_CRITICAL(&s_mux);
}

bool fronius_storage_force_release(uint32_t seq, const char *why)
{
    bool same;
    portENTER_CRITICAL(&s_mux);
    same = seq != 0 && s_man.mode != FRONIUS_FORCE_OFF && s_man.seq == seq;
    if (same) {
        s_man.mode = FRONIUS_FORCE_OFF;
        s_man_end_seq = seq;
        snprintf(s_man_end, sizeof(s_man_end), "%s", why ? why : "beendet");
        s_req_seq++;
    }
    portEXIT_CRITICAL(&s_mux);
    return same;
}

const char *fronius_storage_src_name(uint8_t src)
{
    switch (src) {
    case FRONIUS_SRC_PLAN:      return "Plan";
    case FRONIUS_SRC_THRESHOLD: return "Preisschwelle";
    case FRONIUS_SRC_WEB:       return "Web";
    case FRONIUS_SRC_MQTT:      return "MQTT";
    case FRONIUS_SRC_DISPLAY:   return "Display";
    default:                    return "";
    }
}

esp_err_t fronius_storage_force(fronius_force_t mode, uint16_t w, uint16_t minutes,
                                float soc_pct, int64_t now)
{
    if (mode == FRONIUS_FORCE_OFF) {
        fronius_storage_force_stop("von Hand beendet");
        return ESP_OK;
    }
    return fronius_storage_force_start(mode, w, minutes, soc_pct, now, FRONIUS_SRC_UNKNOWN, NULL);
}

esp_err_t fronius_storage_force_start(fronius_force_t mode, uint16_t w, uint16_t minutes,
                                      float soc_pct, int64_t now, fronius_src_t src,
                                      uint32_t *seq)
{
    if (seq) *seq = 0;
    if (mode != FRONIUS_FORCE_CHARGE && mode != FRONIUS_FORCE_DISCHARGE) return ESP_ERR_INVALID_ARG;
    if (w < FRONIUS_FORCE_MIN_W || w > FRONIUS_FORCE_MAX_W) return ESP_ERR_INVALID_ARG;
    if (minutes == 0) minutes = FRONIUS_FORCE_DEF_MIN;
    if (minutes > FRONIUS_FORCE_MAX_MIN) return ESP_ERR_INVALID_ARG;
    if (!isfinite(soc_pct) || soc_pct < 0.0f || soc_pct > 100.0f) return ESP_ERR_INVALID_ARG;
    portENTER_CRITICAL(&s_mux);
    if (s_st.dev_pending) {
        /* Our settings still sit in a device that left the list: which
         * inverter this order would belong to is not settled. */
        portEXIT_CRITICAL(&s_mux);
        return ESP_ERR_INVALID_STATE;
    }
    if (++s_man_seq == 0) ++s_man_seq;           /* 0 = "no order" */
    s_man.mode  = (uint8_t)mode;
    s_man.w     = w;
    s_man.until = now + (int64_t)minutes * 60;
    s_man.soc   = soc_pct;
    s_man.seq   = s_man_seq;
    s_man.src   = (uint8_t)src;
    s_man_end[0] = '\0';
    s_man_end_seq = 0;
    s_req_seq++;
    if (seq) *seq = s_man_seq;
    portEXIT_CRITICAL(&s_mux);
    return ESP_OK;
}

/* The forced mode `seen` is over. Only if it is still the one requested -- a
 * new request in the meantime must not be cancelled by the old one's end.
 * The order number decides: mode and end time are the same for two equally
 * long orders started in the same second. */
static void man_finish(const fs_man_t *seen, const char *why)
{
    portENTER_CRITICAL(&s_mux);
    bool same = s_man.mode != FRONIUS_FORCE_OFF && s_man.seq == seen->seq;
    if (same) {
        s_man.mode = FRONIUS_FORCE_OFF;
        s_man_end_seq = seen->seq;
        snprintf(s_man_end, sizeof(s_man_end), "%s", why);
    }
    portEXIT_CRITICAL(&s_mux);
    if (same) ESP_LOGW(TAG, "BYD %s ends: %s", seen->mode == FRONIUS_FORCE_CHARGE ? "forced charge" : "forced discharge", why);
}

void fronius_storage_tick(int64_t now)
{
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return;
    fs_load();

    portENTER_CRITICAL(&s_mux);
    bool     want_on = s_req_on;
    uint16_t rvrt    = s_req_rvrt;
    uint32_t seq     = s_req_seq;
    fs_man_t man     = s_man;
    uint8_t  capp    = s_req_cap;
    bool     lockreq = s_req_lock;
    portEXIT_CRITICAL(&s_mux);
    bool     expired = false;

    /* The ESP's own time limit for a forced mode -- this Fronius has no revert
     * timer that would end it. A clock step backwards must not stretch it. */
    if (man.mode && (now >= man.until || man.until - now > (int64_t)FRONIUS_FORCE_MAX_MIN * 60 + 60)) {
        man_finish(&man, "Zeit abgelaufen");
        man.mode = FRONIUS_FORCE_OFF;
        expired  = true;                          /* act on it in this tick */
    }

    /* Clock steps (NTP sync after boot) count as "due" in either direction. */
    bool read_due    = s_last_read == 0 || now - s_last_read >= FS_READ_EVERY_S ||
                       now < s_last_read;
    bool changed     = seq != s_seen_seq || expired || s_again;
    bool refresh_due = s_active && !s_no_revert &&
                       (now - s_last_refresh >= s_applied_rvrt / 3 || now < s_last_refresh);
    /* A discharge without its SoC is looked at with every tick: its grace
     * period must not be stretched by the 30-s read. */
    if (!read_due && !changed && !refresh_due && !s_dis_hold) return;

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(FS_LOCK_WAIT_MS)) != pdTRUE) return;
    s_seen_seq  = seq;
    s_last_read = now;
    s_again     = false;
    if (s_rec_dirty) fs_persist();                /* an NVS write failed earlier */

    fs_conn_t c;
    uint16_t m[M124_REGS];
    s_try_seq = man.mode ? man.seq : 0;
    int rc = fs_session(&c);
    /* WHO answers, before anything of ours is written or taken back -- not
     * for a plain status read with nothing of ours anywhere. */
    bool act = s_owned || man.mode || want_on || lockreq || capp;
    if (rc == FS_OK && act) rc = fs_who(&c);
    /* A proven exchange (two serial numbers that differ) holds everything
     * until the old device answers there again or the operator decides. Only
     * a serial number read in this session counts; one that could not be
     * read leaves the last finding as it is. */
    if (!s_owned)          s_swap = false;
    else if (s_sn_fresh)   s_swap = fs_ident() == FRONIUS_IDENT_OTHER;
    bool swap = s_swap;
    if (swap && s_sn_fresh)
        ESP_LOGW(TAG, "%s: inverter %s answers, the originals on record are from %s -- nothing is written",
                 s_dev.ip, s_dev.sn, s_own_sn);
    /* The device with our settings left the list: this session takes them
     * back and does nothing else. A forced order waiting for it is refused
     * -- it must not start on its own once the assignment is settled. */
    bool orphan = s_restore_only;
    s_orphan = orphan;
    if ((orphan || swap) && man.mode) {
        man_finish(&man, swap ? "Anderes Gerät an der Adresse, Rücknahme offen"
                              : "Fronius ersetzt, Rücknahme offen");
        man.mode = FRONIUS_FORCE_OFF;
    }
    bool forget  = false;
    bool read_ok = false;
    if (rc == FS_OK) {
        rc = fs_read_model(&c, m);
        if (rc == FS_OK) { read_ok = true; fs_publish(m, now); }
    }
    /* After a swap the newcomer's values may be shown -- written is nothing:
     * neither a setting of ours nor the old device's originals. */
    if (swap) rc = FS_E_SWAP;
    /* The operator took the originals on for this inverter: its own revert
     * timer is the one to put back (the old device's means nothing here). */
    if (rc == FS_OK && s_adopt_rvrt && s_owned) {
        uint16_t o = s_orig_rvrt;
        s_orig_rvrt = m[2 + F_RVRTTMS];
        if (fs_persist()) s_adopt_rvrt = false;
        else s_orig_rvrt = o;
    }

    /* A forced DISCHARGE lives on the MEASURED state of charge: its floor
     * cannot be watched without one. A model that answers completely but
     * gives no SoC ("not implemented", out of range) is no basis --
     *  - before the start: the order is refused, nothing is written;
     *  - after it: the order is held untouched (no reapply, no refresh of
     *    the revert timer) for FS_SOC_GRACE_S, counted from the last usable
     *    value, then ended. The registers are then put back like after any
     *    other end, and the restore shows as due until it is confirmed.
     * No answer at all counts the same once the discharge runs. Charging and
     * the block are not concerned. */
    float soc    = read_ok ? ss_scale(m[2 + F_CHASTATE], m[2 + F_CHASTATE_SF], false) : NAN;
    bool  soc_ok = soc_usable(soc);
    bool  hold   = false;
    s_dis_note[0] = '\0';
    if (man.mode == FRONIUS_FORCE_DISCHARGE) {
        bool started = s_dis_seq != 0 && s_dis_seq == man.seq;
        if (soc_ok) {
            s_dis_soc_at = now;
        } else if (!started) {
            if (read_ok) {
                man_finish(&man, "Ladestand nicht messbar: nicht gestartet");
                man.mode = FRONIUS_FORCE_OFF;
            }
        } else if (now < s_dis_soc_at || now - s_dis_soc_at >= FS_SOC_GRACE_S) {
            man_finish(&man, "Ladestand nicht messbar: Entladung beendet");
            man.mode = FRONIUS_FORCE_OFF;
        } else {
            hold = true;
            snprintf(s_dis_note, sizeof(s_dis_note), "Ladestand nicht messbar – Entladung endet in %d s",
                     (int)(s_dis_soc_at + FS_SOC_GRACE_S - now));
        }
    }
    if (man.mode != FRONIUS_FORCE_DISCHARGE) s_dis_seq = 0;
    s_dis_hold = hold;

    /* Is this session about putting our settings back? Decided again below
     * once the mode is settled; this is the answer for a session that does
     * not get that far (no connection, no model). */
    bool rst_due = s_owned && (orphan || swap || (!man.mode && !want_on && !lockreq && !(capp && s_cap_want)));

    if (rc == FS_OK) {
        const uint16_t *p = m + 2;
        if (man.mode) {
            /* The upper charge limit is general (operator, 2026-10-25: "only
             * charge to 80 %"): a forced charge stops there too. */
            bool  at_cap = capp != 0 && capp < man.soc;
            float top    = at_cap ? (float)capp : (float)man.soc;
            if ((man.mode == FRONIUS_FORCE_CHARGE && isfinite(soc) && soc >= top) ||
                (man.mode == FRONIUS_FORCE_DISCHARGE && soc_ok && soc <= man.soc)) {
                man_finish(&man, man.mode == FRONIUS_FORCE_CHARGE && at_cap ? "Ladegrenze erreicht"
                                                                           : "Ziel-SoC erreicht");
                if (man.mode == FRONIUS_FORCE_DISCHARGE) s_dis_seq = 0;
                man.mode = FRONIUS_FORCE_OFF;
            }
        }
        int mode = man.mode == FRONIUS_FORCE_CHARGE    ? FS_M_CHARGE
                 : man.mode == FRONIUS_FORCE_DISCHARGE ? FS_M_DISCHARGE
                 : (want_on || lockreq)                ? FS_M_BLOCK : FS_M_NONE;
        bool     forced = mode == FS_M_CHARGE || mode == FS_M_DISCHARGE;
        uint16_t w  = forced ? man.w : 0;
        /* The manager's block brings its revert time; the operator's lock
         * (bat_lock keeps its duration itself) and the cap take the default. */
        uint16_t rv = forced ? FS_FORCE_RVRT_S : (want_on && rvrt ? rvrt : FRONIUS_STORAGE_RVRT_DEF_S);

        /* The upper charge limit: on at the cap, off again 2 points below it
         * -- without the gap it would toggle with every percent of SoC. */
        if (capp == 0)            s_cap_want = false;
        else if (isfinite(soc))   s_cap_want = s_cap_want ? soc > (float)capp - FS_CAP_HYST : soc >= (float)capp;
        bool cap = s_cap_want && !forced;
        if (orphan) { mode = FS_M_NONE; forced = false; w = 0; cap = false; }
        rst_due = s_owned && mode == FS_M_NONE && !cap;

        if (mode != FS_M_NONE || cap) {
            /* Intact = what we wrote, AND still self-reverting: a setting
             * whose timer was reset to "never" must not stand unrefreshed. */
            bool intact = fs_intact(p) &&
                          (s_no_revert || (p[F_RVRTTMS] != 0 && p[F_RVRTTMS] <= s_applied_rvrt));
            if (s_active && !intact) {
                /* Revert timer ran out, or the Fronius' own management took
                 * its limits back: the setting is gone, apply it again. */
                ESP_LOGW(TAG, "%s no longer in force (OutWRte=%u InWRte=%u StorCtl_Mod=%u) -- reapplying",
                         mode_name(s_applied), p[F_OUTWRTE], p[F_INWRTE], p[F_STORCTL_MOD]);
                s_active = false;
            }
            if (hold) {
                /* The discharge without its SoC: neither renewed nor written
                 * again. Where the inverter has a revert timer it keeps
                 * running down meanwhile. */
            } else if (!s_active || mode != s_applied || cap != s_applied_cap || w != s_applied_w ||
                       rv != s_applied_rvrt) {
                s_active = false;
                rc = fs_apply(&c, m, mode, cap, w, rv);
                if (rc == FS_OK) {
                    s_active = true; s_applied = (uint8_t)mode; s_applied_cap = cap; s_applied_w = w;
                    s_applied_rvrt = rv; s_last_refresh = now;
                    /* started with a measured SoC (soc_ok, or it would not be here) */
                    if (mode == FS_M_DISCHARGE) { s_dis_seq = man.seq; s_dis_soc_at = now; }
                }
            } else if (refresh_due) {
                rc = fs_refresh(&c, m, rv);
                if (rc == FS_OK) s_last_refresh = now;
                else s_active = false;    /* retried as a full apply next time */
            }
            /* Confirmed for THIS order: written and read back, or -- an order
             * renewed with the same values -- found intact in the model read
             * in this session, which began after it was requested. */
            if (rc == FS_OK && s_active && forced) s_applied_seq = man.seq;
        } else if (s_owned) {
            s_active = false;
            rc = fs_apply(&c, m, FS_M_NONE, false, 0, 0);
            if (rc == FS_OK) {
                s_owned = s_orig_known = s_in_known = s_in_touched = false;
                s_own_sn[0] = '\0'; s_adopt_rvrt = false;
                s_applied = FS_M_NONE; s_applied_cap = false;
                /* The marker has to go too. If NVS refuses, the restore is
                 * still done (and confirmed) -- but a restart now would find
                 * the old marker: s_rec_dirty keeps the module ticking and
                 * the write is retried. */
                if (!fs_persist())
                    ESP_LOGE(TAG, "restore confirmed, but its marker in NVS could NOT be cleared -- retrying");
                /* Assignment settled: the old device is forgotten, whatever
                 * is requested goes to the one in the list from the next
                 * tick on. */
                if (orphan) { forget = true; s_again = true; }
            }
        }
        if (rc == FS_OK || rc == FS_E_VERIFY || rc == FS_E_EXC) fs_publish(m, 0);
    }

    if (rc != FS_OK) {
        if (rc != FS_E_VERIFY && rc != FS_E_EXC && rc != FS_E_SF && rc != FS_E_SWAP) {
            /* Connection or map trouble: walk the chain again next time. */
            s_dev.addr = 0;
            s_active = false;
        }
        /* After a swap the model of the newcomer stays known (it is shown,
         * and offered for the decision); who answers is asked again in
         * every session that would write (fs_who). */
        if (rc == FS_E_SWAP) s_active = false;
        ESP_LOGW(TAG, "tick: rc=%d", rc);
    }

    /* The restore on its own record: a model that could be read says nothing
     * about whether the write-back went in. */
    if (rst_due && swap) {
        /* Not an attempt: nothing was tried, the restore waits for the old
         * device or for the operator's decision. */
    } else if (rst_due) {
        s_rst_last = now;
        if (rc == FS_OK) {
            s_rst_failed = false; s_rst_confirmed = true;
            s_rst_tries = 0; s_rst_rc = 0; s_rst_err[0] = '\0';
            s_rst_ok_at = now;
        } else {
            s_rst_failed = true; s_rst_confirmed = false;
            if (s_rst_tries < 0xFFFF) s_rst_tries++;
            s_rst_rc = (int16_t)rc;
            fs_errmsg(rc, &c, s_rst_err, sizeof(s_rst_err));
            ESP_LOGE(TAG, "restore FAILED (attempt %u): %s", s_rst_tries, s_rst_err);
        }
    } else if (s_owned && rc == FS_OK) {
        /* ours is wanted again and in force: no restore pending */
        s_rst_failed = false; s_rst_confirmed = false; s_rst_tries = 0;
    }
    s_rst_due     = s_owned && rst_due;
    s_dev_pending = (orphan || swap) && s_owned;
    if (!s_active) s_applied_seq = 0;
    /* Chosen without a state of charge while another candidate may be the
     * one with the battery: look again from time to time -- never while a
     * setting of ours sits in this one. */
    if (s_dev_nobat && read_ok) {
        if (soc_ok) s_dev_nobat = false;
        else if (s_sel_at == 0) s_sel_at = now;
        else if (!s_owned && s_ncand > 1 && (now < s_sel_at || now - s_sel_at >= FS_RESCAN_S)) forget = true;
    }
    fs_set_err(rc, &c, read_ok);
    fs_close(&c);
    s_restore_only = false;
    if (forget) { memset(&s_dev, 0, sizeof(s_dev)); fs_nr_bind(); }
    xSemaphoreGive(s_lock);
}

/* One of the operator's own settings, by hand (the sliders of the Fronius
 * card). Settings the module does not drive go to the inverter at once.
 * While a block or forced mode of ours is in force, the registers it drives
 * belong to it: then the value becomes the operator's BASE value -- the one
 * put back when the block ends -- and the live register is left alone (it
 * would otherwise be reapplied by the next tick anyway). */
esp_err_t fronius_storage_set(fronius_reg_t reg, float val, bool *as_base)
{
    if (as_base) *as_base = false;
    if (!isfinite(val)) return ESP_ERR_INVALID_ARG;
    switch (reg) {
    case FRONIUS_REG_RESERVE: case FRONIUS_REG_OUT: case FRONIUS_REG_IN:
        if (val < 0.0f || val > 100.0f) return ESP_ERR_INVALID_ARG;
        break;
    case FRONIUS_REG_CTL:
        if (val < 0.0f || val > 3.0f || val != floorf(val)) return ESP_ERR_INVALID_ARG;
        break;
    case FRONIUS_REG_GRID:
        if (val != 0.0f && val != 1.0f) return ESP_ERR_INVALID_ARG;
        break;
    default:
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(FS_LOCK_WAIT_MS)) != pdTRUE) return ESP_ERR_TIMEOUT;

    fs_conn_t c;
    uint16_t m[M124_REGS];
    const uint16_t *p = m + 2;
    uint16_t raw = 0;
    int field = -1;
    bool read_ok = false, base = false;
    int rc;
    if (fs_orphaned()) {
        /* Our settings sit in a device that left the list. Nothing by hand
         * until they are taken back there (the tick does that): neither to
         * the old device nor to its successor. No connection is opened. */
        memset(&c, 0, sizeof(c));
        c.h = -1; c.ip = s_dev.ip; c.port = s_dev.port;
        s_dev_pending = true;
        rc = FS_E_DEVPEND;
    } else if (s_owned && s_swap) {
        /* Another inverter answers where our settings were: nothing by hand
         * until the operator has decided about the open restore. */
        memset(&c, 0, sizeof(c));
        c.h = -1; c.ip = s_dev.ip; c.port = s_dev.port;
        s_dev_pending = true;
        rc = FS_E_SWAP;
    } else {
        rc = fs_session(&c);
        /* A write is coming: who answers, first. */
        if (rc == FS_OK) rc = fs_who(&c);
        if (s_owned && s_sn_fresh && fs_ident() == FRONIUS_IDENT_OTHER) {
            s_swap = s_dev_pending = true;
            if (rc == FS_OK) rc = FS_E_SWAP;
        }
    }
    bool pend = rc == FS_E_DEVPEND || rc == FS_E_SWAP;
    if (rc == FS_OK) rc = fs_read_model(&c, m);
    if (rc == FS_OK) {
        read_ok = true;
        switch (reg) {
        case FRONIUS_REG_RESERVE:
            field = F_MINRSVPCT;
            if (!ss_unscale(val, p[F_MINRSVPCT_SF], false, &raw)) rc = FS_E_SF;
            break;
        case FRONIUS_REG_OUT:
            field = F_OUTWRTE;
            if (!fs_rate(val, p, &raw)) rc = FS_E_SF;
            base = s_owned;                       /* every mode of ours drives OutWRte */
            break;
        case FRONIUS_REG_IN:
            field = F_INWRTE;
            if (!fs_rate(val, p, &raw)) rc = FS_E_SF;
            base = s_owned && s_in_touched;       /* only the forced modes drive InWRte */
            break;
        case FRONIUS_REG_CTL:
            field = F_STORCTL_MOD; raw = (uint16_t)val;
            base = s_owned;
            break;
        case FRONIUS_REG_GRID:
            field = F_CHAGRISET; raw = (uint16_t)val;
            break;
        }
    }
    if (rc == FS_OK && base && !s_orig_known) {
        /* Our setting is in, but what was there before is not known (it
         * survived a reboot of the display): no base to change. */
        rc = FS_E_BASE;
    } else if (rc == FS_OK && base) {
        uint16_t o_out = s_orig_out, o_in = s_orig_in, o_ctl = s_orig_ctl;
        if (field == F_OUTWRTE)     s_orig_out = raw;
        if (field == F_INWRTE)      s_orig_in  = raw;
        if (field == F_STORCTL_MOD) s_orig_ctl = raw;
        if (!fs_persist()) {
            /* Not on record = not taken: after a restart the release would
             * put the OLD base back while the page had said "saved". */
            s_orig_out = o_out; s_orig_in = o_in; s_orig_ctl = o_ctl;
            rc = FS_E_STORE_BASE;
        } else {
            s_active = false;                     /* the next tick reapplies with the new base */
            portENTER_CRITICAL(&s_mux);
            s_req_seq++;                          /* ... at once, not at the next read */
            portEXIT_CRITICAL(&s_mux);
            ESP_LOGW(TAG, "base value reg%u = %u (applies after our setting ends)", reg_of(field), raw);
        }
    } else if (rc == FS_OK) {
        rc = fs_write(&c, reg_of(field), raw);
        if (rc == FS_OK) rc = fs_read_model(&c, m);
        if (rc == FS_OK) rc = fs_expect(&c, p, field, raw);
        if (rc == FS_OK) {
            ESP_LOGW(TAG, "reg%u = %u by hand, verified", reg_of(field), raw);
            /* InWRte while a block holds the others: the base follows, so
             * the release does not take the new value back. */
            /* (a failed save is retried by the tick, see s_rec_dirty) */
            if (field == F_INWRTE && s_owned && s_in_known) { s_orig_in = raw; fs_persist(); }
        }
    }
    if (read_ok && (rc == FS_OK || rc == FS_E_VERIFY || rc == FS_E_EXC || rc == FS_E_BASE ||
                    rc == FS_E_STORE_BASE)) fs_publish(m, 0);
    if (rc != FS_OK && rc != FS_E_VERIFY && rc != FS_E_EXC && rc != FS_E_SF && rc != FS_E_BASE &&
        rc != FS_E_STORE_BASE && rc != FS_E_DEVPEND && rc != FS_E_SWAP)
        s_dev.addr = 0;
    /* refused without a read: says nothing about whether the model is readable */
    fs_set_err(rc, &c, read_ok || pend);
    fs_close(&c);
    s_restore_only = false;
    xSemaphoreGive(s_lock);
    if (as_base) *as_base = base && rc == FS_OK;
    return rc == FS_OK ? ESP_OK : ESP_FAIL;
}

esp_err_t fronius_storage_set_reserve(float pct)
{
    return fronius_storage_set(FRONIUS_REG_RESERVE, pct, NULL);
}

esp_err_t fronius_storage_restore_discard(void)
{
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(FS_LOCK_WAIT_MS)) != pdTRUE) return ESP_ERR_TIMEOUT;
    esp_err_t e = ESP_OK;
    if (!fs_can_discard()) {
        e = ESP_ERR_INVALID_STATE;
    } else {
        bool o_known = s_orig_known, o_in_known = s_in_known, o_touched = s_in_touched;
        char o_sn[FS_SN_LEN];
        memcpy(o_sn, s_own_sn, sizeof(o_sn));
        s_owned = s_orig_known = s_in_known = s_in_touched = false;
        s_own_sn[0] = '\0';
        if (!fs_persist()) {
            /* Still on record: a restart would take it up again. Unchanged. */
            s_owned = true; s_orig_known = o_known; s_in_known = o_in_known; s_in_touched = o_touched;
            memcpy(s_own_sn, o_sn, sizeof(s_own_sn));
            e = ESP_FAIL;
        } else {
            ESP_LOGW(TAG, "restore for %s (serial %s) discarded by the operator -- nothing written",
                     s_dev.ip, o_sn[0] ? o_sn : "unknown");
            s_active = false; s_applied = FS_M_NONE; s_applied_cap = false; s_applied_seq = 0;
            s_adopt_rvrt = false;
            s_swap = s_orphan = s_dev_pending = false;
            s_rst_due = s_rst_failed = s_rst_confirmed = false;
            s_rst_tries = 0; s_rst_rc = 0; s_rst_err[0] = '\0';
            /* The storage inverter is looked up in the list anew. */
            memset(&s_dev, 0, sizeof(s_dev));
            fs_nr_bind();
            s_again = true;
            portENTER_CRITICAL(&s_mux);
            fs_flags_locked();
            s_st.err[0] = '\0';
            portEXIT_CRITICAL(&s_mux);
        }
    }
    xSemaphoreGive(s_lock);
    return e;
}

esp_err_t fronius_storage_restore_adopt(const char *sn)
{
    if (!sn || !sn[0]) return ESP_ERR_INVALID_ARG;
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(FS_LOCK_WAIT_MS)) != pdTRUE) return ESP_ERR_TIMEOUT;
    esp_err_t e = ESP_OK;
    portENTER_CRITICAL(&s_mux);
    bool can = fs_can_adopt();
    portEXIT_CRITICAL(&s_mux);
    if (!can) {
        e = ESP_ERR_INVALID_STATE;
    } else if (strncmp(sn, s_dev.sn, FS_SN_LEN) != 0) {
        e = ESP_ERR_INVALID_ARG;             /* not the inverter the operator saw */
    } else {
        char o_sn[FS_SN_LEN];
        memcpy(o_sn, s_own_sn, sizeof(o_sn));
        memcpy(s_own_sn, s_dev.sn, sizeof(s_own_sn));
        if (!fs_persist()) {
            memcpy(s_own_sn, o_sn, sizeof(s_own_sn));
            e = ESP_FAIL;
        } else {
            ESP_LOGW(TAG, "originals of %s taken over for %s at %s by the operator",
                     o_sn, s_dev.sn, s_dev.ip);
            s_swap = s_dev_pending = false;
            s_adopt_rvrt = true;
            s_rst_failed = false; s_rst_tries = 0; s_rst_rc = 0; s_rst_err[0] = '\0';
            /* The next session asks for the serial number again before it
             * writes (fs_who): the decision holds for this device only. */
            s_sn_fresh = false;
            s_again = true;
            portENTER_CRITICAL(&s_mux);
            fs_flags_locked();
            s_st.err[0] = '\0';
            portEXIT_CRITICAL(&s_mux);
        }
    }
    xSemaphoreGive(s_lock);
    return e;
}
