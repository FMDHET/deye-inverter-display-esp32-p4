#include <stddef.h>
#include "harness.h"
#include "fakes.h"

/* The BYD behind the Fronius is the household's last-resort reserve. What
 * matters here is what the module WRITES to it: exactly the three registers
 * of a block, nothing without a request, the originals back on release, and
 * an error -- not "blocked" -- when the inverter acknowledges a write and keeps
 * its old value. A simulated Fronius with the register values read from the
 * real device (192.168.177.33, 2026-10) answers instead of the network. */
#define FRONIUS_STORAGE_HOST_TEST
#include "fronius_storage.c"

/* ------------------------- a simulated Fronius ------------------------- */

#define FBASE   40000
#define FN      400
#define M124    40303                 /* model start as found on the device */
#define P(f)    (M124 + 2 + (f))      /* payload register of field f        */

typedef struct {
    const char *ip;
    uint16_t    r[FN];
} fdev_t;

static fdev_t   f_dev[2];
static int      f_cur = -1;           /* open handle, -1 = none          */
static int      f_opens, f_closes, f_requests;
static int      f_broken;             /* closes that reported a failed transaction */
static bool     f_dead;               /* connect refused                 */
static bool     f_mute;               /* connects, never answers         */
static int      f_cut_after = -1;     /* requests answered, then silence */
static int      f_ignore_reg;         /* write acknowledged, not stored  */
static int      f_exc_reg;            /* write answered with exception 4 */
static int      f_exc_rd_reg;         /* read starting here answered with exception 2 */
static int      f_foreign;            /* stale frames to send first      */
static uint8_t  f_out[2048];
static int      f_out_len, f_out_pos;

static int      f_nw;                 /* writes seen by the inverter     */
static uint16_t f_wreg[256], f_wval[256];
static uint8_t  f_wdev[256];          /* ... and which inverter got it   */
static int      f_opens_dev[2];       /* connections per inverter        */
static int      f_own_ok[2];          /* opens during which a connection of our own was allowed */

static mb_dev_cfg_t f_list[MB_MAX_DEVICES];
static int          f_nlist;

int modbus_tcp_get_devices(mb_dev_cfg_t *out, int max)
{
    int n = f_nlist < max ? f_nlist : max;
    memcpy(out, f_list, sizeof(mb_dev_cfg_t) * (size_t)n);
    return n;
}

static uint16_t *R(int dev, int reg) { return &f_dev[dev].r[reg - FBASE]; }

/* The register map as read from the real inverter. */
static void f_map_real(int dev)
{
    memset(f_dev[dev].r, 0, sizeof(f_dev[dev].r));
    *R(dev, 40000) = 0x5375; *R(dev, 40001) = 0x6E53;
    static const uint16_t chain[][3] = {
        { 40002,   1, 65 }, { 40069, 103, 50 }, { 40121, 120, 26 },
        { 40149, 121, 30 }, { 40181, 122, 44 }, { 40227, 123, 24 },
        { 40253, 160, 48 }, { 40303, 124, 24 }, { 40329, 0xFFFF, 0 },
    };
    for (size_t i = 0; i < sizeof(chain) / sizeof(chain[0]); i++) {
        *R(dev, chain[i][0]) = chain[i][1]; *R(dev, chain[i][0] + 1) = chain[i][2];
    }
    static const uint16_t pl[24] = {
        7680, 100, 100, 3, 0xFFFF, 1200, 7920, 0xFFFF, 0xFFFF, 3,
        2604, 2604, 0, 65535, 0, 1,
        0, 0, 0x8000, (uint16_t)-2, (uint16_t)-2, 0x8000, 0x8000, (uint16_t)-2,
    };
    for (int i = 0; i < 24; i++) *R(dev, P(i)) = pl[i];
}

static void put(uint8_t **o, uint16_t v) { (*o)[0] = (uint8_t)(v >> 8); (*o)[1] = (uint8_t)v; *o += 2; }

static void f_reply(const uint8_t *pdu, int pdu_len, uint16_t tid, uint8_t unit)
{
    uint8_t *o = f_out + f_out_len;
    put(&o, tid); put(&o, 0); put(&o, (uint16_t)(pdu_len + 1));
    *o++ = unit;
    memcpy(o, pdu, (size_t)pdu_len);
    f_out_len += 7 + pdu_len;
}

static void f_exc(uint8_t fc, uint8_t code, uint16_t tid, uint8_t unit)
{
    uint8_t pdu[2] = { (uint8_t)(fc | 0x80), code };
    f_reply(pdu, 2, tid, unit);
}

static int f_open(const char *ip, uint16_t port, int timeout_ms)
{
    CHECK(f_cur < 0);                          /* one connection at a time */
    CHECK_I(timeout_ms, 3000);
    if (f_dead || port != 502) return -1;
    for (int i = 0; i < 2; i++)
        if (f_dev[i].ip && !strcmp(f_dev[i].ip, ip)) {
            f_cur = i; f_opens++; f_out_len = f_out_pos = 0;
            f_opens_dev[i]++;
            if (fs_restore_owed()) f_own_ok[i]++;
            return i;
        }
    return -1;
}

static void f_close_h(int h, bool broken) { CHECK_I(h, f_cur); f_cur = -1; f_closes++; f_broken += broken; }

static int f_recv(int h, uint8_t *b, int n)
{
    if (h != f_cur || f_out_len - f_out_pos < n) return -1;   /* timeout */
    memcpy(b, f_out + f_out_pos, (size_t)n);
    f_out_pos += n;
    return 0;
}

static int f_send(int h, const uint8_t *b, int len)
{
    if (h != f_cur || len < 12) return -1;
    f_requests++;
    if (f_mute) return 0;
    if (f_cut_after >= 0 && f_requests > f_cut_after) return 0;
    if (f_out_pos == f_out_len) f_out_len = f_out_pos = 0;

    uint16_t tid = (uint16_t)((b[0] << 8) | b[1]);
    uint8_t  unit = b[6], fc = b[7];
    uint16_t reg = (uint16_t)((b[8] << 8) | b[9]), n = (uint16_t)((b[10] << 8) | b[11]);
    CHECK_I((b[4] << 8) | b[5], len - 6);

    if (f_foreign > 0) {                       /* a late answer from before */
        f_foreign--;
        uint8_t pdu[4] = { 0x03, 2, 0xAB, 0xCD };
        f_reply(pdu, 4, (uint16_t)(tid ^ 0x5555), unit);
    }
    if (reg < FBASE || reg + n > FBASE + FN || n == 0) { f_exc(fc, 2, tid, unit); return 0; }

    if (fc == 0x03 && f_exc_rd_reg && reg == f_exc_rd_reg) { f_exc(fc, 2, tid, unit); return 0; }
    if (fc == 0x03) {
        uint8_t pdu[2 + 250], *o = pdu + 2;
        pdu[0] = 0x03; pdu[1] = (uint8_t)(2 * n);
        for (int i = 0; i < n; i++) put(&o, *R(h, reg + i));
        f_reply(pdu, 2 + 2 * n, tid, unit);
    } else if (fc == 0x10) {
        CHECK_I(b[12], 2 * n);
        CHECK_I(len, 13 + 2 * n);
        if (reg == f_exc_reg) { f_exc(fc, 4, tid, unit); return 0; }
        for (int i = 0; i < n; i++) {
            uint16_t v = (uint16_t)((b[13 + 2 * i] << 8) | b[14 + 2 * i]);
            if (f_nw < 256) { f_wreg[f_nw] = (uint16_t)(reg + i); f_wval[f_nw] = v; f_wdev[f_nw] = (uint8_t)h; }
            f_nw++;
            if (reg + i != f_ignore_reg) *R(h, reg + i) = v;
        }
        uint8_t pdu[5], *o = pdu + 1;
        pdu[0] = 0x10; put(&o, reg); put(&o, n);
        f_reply(pdu, 5, tid, unit);
    } else {
        f_exc(fc, 1, tid, unit);
    }
    return 0;
}

static const fs_io_t f_io = { f_open, f_send, f_recv, f_close_h };

static void add_dev(const char *ip, uint8_t mfr, uint8_t role, bool en)
{
    mb_dev_cfg_t *d = &f_list[f_nlist++];
    memset(d, 0, sizeof(*d));
    snprintf(d->ip, sizeof(d->ip), "%s", ip);
    d->port = 502; d->slave = 1; d->mfr = mfr; d->role = role; d->enabled = en;
}

#define T0 1760000000LL

static void reset(void)
{
    /* module state */
    memset(&s_st, 0, sizeof(s_st));
    s_req_on = false; s_req_rvrt = 0; s_req_seq = 0;
    s_lock = NULL;
    memset(&s_dev, 0, sizeof(s_dev));
    s_owned = s_orig_known = s_active = false;
    s_orig_ctl = s_orig_out = s_orig_rvrt = 0;
    s_in_known = s_in_touched = false; s_orig_in = 0;
    s_applied = FS_M_NONE; s_applied_w = 0;
    memset(&s_tgt, 0, sizeof(s_tgt));
    memset(&s_man, 0, sizeof(s_man)); s_man_end[0] = 0;
    s_req_cap = 0; s_applied_cap = false; s_cap_want = false; s_req_lock = false;
    s_applied_rvrt = 0;
    s_last_read = s_last_refresh = 0;
    s_seen_seq = 0; s_writes = 0;
    s_no_revert = false; s_loaded = false;
    memset(&s_nr, 0, sizeof(s_nr)); s_dev_nobat = false; s_sel_at = 0; s_ncand = 0;
    s_dis_seq = 0; s_dis_soc_at = 0; s_dis_hold = false; s_dis_note[0] = 0;
    s_restore_only = s_dev_pending = s_again = s_rec_dirty = false;
    s_rst_due = s_rst_failed = s_rst_confirmed = false;
    s_rst_rc = 0; s_rst_tries = 0; s_rst_last = s_rst_ok_at = 0; s_rst_err[0] = 0;
    s_man_seq = 0; s_man_end_seq = 0;
    s_own_sn[0] = 0; s_sn_fresh = s_swap = s_orphan = false;
    s_try_seq = 0; s_applied_seq = 0; s_adopt_rvrt = false;
    fake_nvs_fail = false;
    fake_nvs_reset_em();
    s_io = &f_io;
    memset(f_opens_dev, 0, sizeof(f_opens_dev)); memset(f_own_ok, 0, sizeof(f_own_ok));
    /* the inverter */
    memset(f_dev, 0, sizeof(f_dev));
    f_dev[0].ip = "192.168.177.33"; f_map_real(0);
    f_cur = -1; f_opens = f_closes = f_requests = f_broken = 0;
    f_dead = f_mute = false; f_cut_after = -1;
    f_ignore_reg = f_exc_reg = f_exc_rd_reg = 0; f_foreign = 0;
    f_out_len = f_out_pos = 0; f_nw = 0;
    f_nlist = 0;
    add_dev("192.168.177.33", MB_MFR_FRONIUS, MB_ROLE_INVERTER, true);
}

static fronius_storage_status_t st(void)
{
    fronius_storage_status_t s;
    fronius_storage_get(&s);
    return s;
}

/* ------------------------------- tests --------------------------------- */

static void test_frame_encode_decode(void)
{
    uint8_t b[64];
    CHECK_I(mbt_build_read(b, 0x1234, 1, 40303, 26), 12);
    static const uint8_t rd[12] = { 0x12, 0x34, 0, 0, 0, 6, 1, 3, 0x9D, 0x6F, 0, 26 };
    CHECK(memcmp(b, rd, 12) == 0);

    uint16_t v[2] = { 0x0708, 0xFFFF };
    CHECK_I(mbt_build_write(b, sizeof(b), 7, 1, 40315, 2, v), 17);
    static const uint8_t wr[17] = { 0, 7, 0, 0, 0, 11, 1, 0x10, 0x9D, 0x7B, 0, 2, 4,
                                    0x07, 0x08, 0xFF, 0xFF };
    CHECK(memcmp(b, wr, 17) == 0);
    CHECK_I(mbt_build_write(b, 14, 7, 1, 40315, 2, v), -1);       /* does not fit */
    CHECK_I(mbt_build_write(b, sizeof(b), 7, 1, 40315, 0, v), -1);

    /* read answer */
    uint16_t out[2] = { 0, 0 };
    uint8_t exc = 0;
    uint8_t ok[] = { 0x12, 0x34, 0, 0, 0, 7, 1, 3, 4, 0x1E, 0xF0, 0xFF, 0xFE };
    CHECK_I(mbt_parse_read(ok, sizeof(ok), 0x1234, 1, 2, out, &exc), FS_OK);
    CHECK_I(out[0], 7920); CHECK_I(out[1], 0xFFFE);
    CHECK_I(mbt_parse_read(ok, sizeof(ok), 0x1235, 1, 2, out, &exc), FS_E_FOREIGN);
    CHECK_I(mbt_parse_read(ok, sizeof(ok), 0x1234, 2, 2, out, &exc), FS_E_FOREIGN);
    CHECK_I(mbt_parse_read(ok, sizeof(ok), 0x1234, 1, 3, out, &exc), FS_E_FRAME);
    uint8_t badproto[sizeof(ok)]; memcpy(badproto, ok, sizeof(ok)); badproto[3] = 1;
    CHECK_I(mbt_parse_read(badproto, sizeof(ok), 0x1234, 1, 2, out, &exc), FS_E_FRAME);
    CHECK_I(mbt_parse_read(ok, sizeof(ok) - 1, 0x1234, 1, 2, out, &exc), FS_E_FRAME);
    uint8_t badcnt[sizeof(ok)]; memcpy(badcnt, ok, sizeof(ok)); badcnt[8] = 2;
    CHECK_I(mbt_parse_read(badcnt, sizeof(ok), 0x1234, 1, 2, out, &exc), FS_E_FRAME);

    /* exceptions */
    uint8_t ex[] = { 0x12, 0x34, 0, 0, 0, 3, 1, 0x83, 0x02 };
    CHECK_I(mbt_parse_read(ex, sizeof(ex), 0x1234, 1, 2, out, &exc), FS_E_EXC);
    CHECK_I(exc, 2);
    uint8_t exw[] = { 0x12, 0x34, 0, 0, 0, 3, 1, 0x90, 0x04 };
    CHECK_I(mbt_parse_write(exw, sizeof(exw), 0x1234, 1, 40315, 1, &exc), FS_E_EXC);
    CHECK_I(exc, 4);
    /* an exception for another function is not ours to interpret */
    CHECK_I(mbt_parse_write(ex, sizeof(ex), 0x1234, 1, 40315, 1, &exc), FS_E_FRAME);

    /* write echo */
    uint8_t we[] = { 0, 9, 0, 0, 0, 6, 1, 0x10, 0x9D, 0x7B, 0, 1 };
    CHECK_I(mbt_parse_write(we, sizeof(we), 9, 1, 40315, 1, &exc), FS_OK);
    CHECK_I(mbt_parse_write(we, sizeof(we), 9, 1, 40316, 1, &exc), FS_E_FRAME);
    CHECK_I(mbt_parse_write(we, sizeof(we), 9, 1, 40315, 2, &exc), FS_E_FRAME);
}

static void test_scaling(void)
{
    CHECK_F(ss_scale(7920, (uint16_t)-2, false), 79.2, 1e-4);
    CHECK_F(ss_scale(7680, 0, false), 7680, 1e-3);
    CHECK_F(ss_scale(2604, (uint16_t)-2, true), 26.04, 1e-4);
    CHECK_F(ss_scale((uint16_t)-500, (uint16_t)-2, true), -5.0, 1e-4);   /* int16 */
    CHECK_F(ss_scale(12, 2, false), 1200, 1e-3);
    CHECK(isnan(ss_scale(0xFFFF, 0, false)));      /* not implemented */
    CHECK(isnan(ss_scale(0x8000, 0, true)));
    CHECK(isnan(ss_scale(100, 0x8000, false)));    /* SF not implemented */
    CHECK(isnan(ss_scale(100, 40, false)));        /* absurd exponent */

    uint16_t r = 1;
    CHECK(ss_unscale(0.0f, (uint16_t)-2, true, &r));   CHECK_I(r, 0);
    CHECK(ss_unscale(100.0f, (uint16_t)-2, true, &r)); CHECK_I(r, 10000);
    CHECK(ss_unscale(15.0f, (uint16_t)-2, false, &r)); CHECK_I(r, 1500);
    CHECK(ss_unscale(-5.0f, (uint16_t)-2, true, &r));  CHECK_I((int16_t)r, -500);
    CHECK(!ss_unscale(400.0f, (uint16_t)-2, true, &r));   /* > int16 */
    CHECK(!ss_unscale(-1.0f, 0, false, &r));              /* < uint16 */
    CHECK(!ss_unscale(1.0f, 0x8000, false, &r));
    CHECK(!ss_unscale(NAN, 0, false, &r));
}

static void test_model_walk(void)
{
    reset();
    fs_conn_t c;
    CHECK_I(fs_open(&c, "192.168.177.33", 502, 1), FS_OK);
    fs_found_t ff;
    CHECK_I(fs_find_124(&c, &ff), FS_OK);
    CHECK_I(ff.addr, 40303);
    CHECK_I(ff.sn_reg, 40052);                  /* model 1 at 40002, serial at +48 */
    CHECK(ff.walked && ff.sn[0] == '\0');
    fs_close(&c);

    /* the address follows the chain: a longer model 160 moves 124 */
    reset();
    f_map_real(0);
    *R(0, 40254) = 68;                          /* 160 with 3 MPPT */
    memset(R(0, 40303), 0, 2 * 26);
    *R(0, 40323) = 124; *R(0, 40324) = 24;
    *R(0, 40349) = 0xFFFF;                      /* end marker */
    CHECK_I(fs_open(&c, "192.168.177.33", 502, 1), FS_OK);
    CHECK_I(fs_find_124(&c, &ff), FS_OK);
    CHECK_I(ff.addr, 40323);
    fs_close(&c);

    /* no storage model: the chain ends without 124 */
    reset();
    *R(0, 40303) = 125;
    CHECK_I(fs_open(&c, "192.168.177.33", 502, 1), FS_OK);
    CHECK_I(fs_find_124(&c, &ff), FS_E_NOTFOUND);
    CHECK(ff.walked && ff.addr == 0);           /* walked to the end: it is known who answers */
    fs_close(&c);
    fronius_storage_tick(T0);
    fronius_storage_status_t s = st();
    CHECK(!s.ok);
    CHECK_I(s.addr, 0);
    CHECK(strstr(s.err, "124") != NULL);
    CHECK_I(f_opens, f_closes);

    /* no SunSpec at all */
    reset();
    *R(0, 40000) = 0;
    fronius_storage_tick(T0);
    CHECK(!st().ok);
    CHECK(strstr(st().err, "124") != NULL);
    CHECK_I(f_nw, 0);
}

static void test_status_read(void)
{
    reset();
    fronius_storage_tick(T0);
    fronius_storage_status_t s = st();
    CHECK(s.ok);
    CHECK_I(s.addr, 40303);
    CHECK(!strcmp(s.ip, "192.168.177.33"));
    CHECK_F(s.soc_pct, 79.2, 1e-3);
    CHECK_F(s.reserve_pct, 12.0, 1e-3);
    CHECK_F(s.wchamax_w, 7680, 1e-2);
    CHECK_F(s.out_rte_pct, 26.04, 1e-3);
    CHECK_F(s.in_rte_pct, 26.04, 1e-3);
    CHECK_I(s.ctl_mod, 3);
    CHECK_I(s.rvrt_s, 65535);
    CHECK_I(s.cha_st, 3);
    CHECK_I(s.grid_charge, 1);
    CHECK(!s.blocked);
    CHECK_I(s.read_at, T0);
    CHECK(s.err[0] == 0);
    CHECK_I(f_opens, 1); CHECK_I(f_closes, 1);   /* borrowed for the batch */
    CHECK_I(f_broken, 0);                        /* and handed back intact */

    /* steady state: the cached address, one read per 30 s, no walk */
    int req = f_requests;
    fronius_storage_tick(T0 + 10);
    fronius_storage_tick(T0 + 20);
    CHECK_I(f_requests, req);                    /* not due yet */
    fronius_storage_tick(T0 + 30);
    CHECK_I(f_requests, req + 1);
    CHECK_I(st().read_at, T0 + 30);

    /* a foreign frame in the stream is stepped over */
    f_foreign = 1;
    *R(0, P(F_CHASTATE)) = 8000;
    fronius_storage_tick(T0 + 60);
    CHECK(st().ok);
    CHECK_F(st().soc_pct, 80.0, 1e-3);
    CHECK_I(f_broken, 0);                        /* stepped over, still in step */
}

static void test_no_write_without_request(void)
{
    reset();
    for (int t = 0; t < 7200; t += 10) fronius_storage_tick(T0 + t);
    CHECK_I(f_nw, 0);
    CHECK_I(s_writes, 0);
    CHECK(st().ok);
    CHECK_I(f_opens, 240);                       /* one per 30 s */
    CHECK_I(f_opens, f_closes);
    /* a release request with nothing of ours in force writes nothing either */
    fronius_storage_block_discharge(false, 0);
    fronius_storage_tick(T0 + 7200);
    CHECK_I(f_nw, 0);
}

static void test_block_on(void)
{
    reset();
    fronius_storage_tick(T0);
    CHECK_I(f_nw, 0);
    CHECK_I(fronius_storage_block_discharge(true, 1800), ESP_OK);
    CHECK_I(f_nw, 0);                            /* applied in the tick, not here */
    fronius_storage_tick(T0 + 1);                /* request -> at once */
    CHECK_I(f_nw, 3);
    CHECK_I(f_wreg[0], P(F_RVRTTMS));    CHECK_I(f_wval[0], 1800);
    CHECK_I(f_wreg[1], P(F_OUTWRTE));    CHECK_I(f_wval[1], 0);
    CHECK_I(f_wreg[2], P(F_STORCTL_MOD)); CHECK_I(f_wval[2], 3);
    fronius_storage_status_t s = st();
    CHECK(s.blocked);
    CHECK(s.err[0] == 0);
    CHECK_F(s.out_rte_pct, 0.0, 1e-6);
    CHECK_I(s.rvrt_s, 1800);
    CHECK_F(s.in_rte_pct, 26.04, 1e-3);          /* charge limit untouched */
    CHECK_I(*R(0, P(F_INWRTE)), 2604);
    CHECK_I(f_opens, f_closes);

    /* bit0 is kept as found: no charge limit before -> none after */
    reset();
    *R(0, P(F_STORCTL_MOD)) = 0;
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0);
    CHECK_I(f_nw, 3);
    CHECK_I(f_wval[2], 2);
    CHECK(st().blocked);

    /* the revert time is clamped: never "no revert", never hours on end */
    reset();
    fronius_storage_block_discharge(true, 5);
    fronius_storage_tick(T0);
    CHECK_I(f_wval[0], FRONIUS_STORAGE_RVRT_MIN_S);
    reset();
    fronius_storage_block_discharge(true, 65535);
    fronius_storage_tick(T0);
    CHECK_I(f_wval[0], FRONIUS_STORAGE_RVRT_MAX_S);
    reset();
    fronius_storage_block_discharge(true, 0);
    fronius_storage_tick(T0);
    CHECK_I(f_wval[0], FRONIUS_STORAGE_RVRT_DEF_S);
}

static void test_refresh_timing(void)
{
    reset();
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0);
    CHECK_I(f_nw, 3);
    int64_t last = T0;
    int refreshes = 0;
    for (int64_t t = T0 + 10; t <= T0 + 4 * 3600; t += 10) {
        int before = f_nw;
        fronius_storage_tick(t);
        if (f_nw != before) {
            CHECK_I(f_nw - before, 1);           /* only RvrtTms */
            CHECK_I(f_wreg[before], P(F_RVRTTMS));
            CHECK_I(f_wval[before], 1800);
            CHECK(t - last <= 1800 / 3);
            CHECK(t - last >= 1800 / 3);         /* and not more often */
            last = t;
            refreshes++;
        }
    }
    CHECK_I(refreshes, 24);
    CHECK(st().blocked);
    CHECK(st().err[0] == 0);
}

static void test_block_off_restores(void)
{
    reset();
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0);
    CHECK(st().blocked);
    int n0 = f_nw;
    fronius_storage_block_discharge(false, 0);
    fronius_storage_tick(T0 + 5);
    CHECK_I(f_nw - n0, 3);
    CHECK_I(f_wreg[n0 + 0], P(F_OUTWRTE));     CHECK_I(f_wval[n0 + 0], 2604);
    CHECK_I(f_wreg[n0 + 1], P(F_STORCTL_MOD)); CHECK_I(f_wval[n0 + 1], 3);
    CHECK_I(f_wreg[n0 + 2], P(F_RVRTTMS));     CHECK_I(f_wval[n0 + 2], 65535);
    fronius_storage_status_t s = st();
    CHECK(!s.blocked);
    CHECK(s.err[0] == 0);
    CHECK_F(s.out_rte_pct, 26.04, 1e-3);
    CHECK_I(s.rvrt_s, 65535);
    CHECK(!s_owned);
    /* and nothing more after that */
    n0 = f_nw;
    for (int t = 10; t < 3600; t += 10) fronius_storage_tick(T0 + t);
    CHECK_I(f_nw, n0);

    /* a second block captures the originals again, not our 0 */
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0 + 4000);
    CHECK(st().blocked);
    CHECK_I(s_orig_out, 2604);
    CHECK_I(s_orig_rvrt, 65535);
}

static void test_ignored_write(void)
{
    /* the inverter says "ok" and keeps its old discharge limit */
    reset();
    f_ignore_reg = P(F_OUTWRTE);
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0);
    fronius_storage_status_t s = st();
    CHECK(!s.blocked);
    CHECK(s.ok);
    CHECK(strstr(s.err, "Nicht übernommen") != NULL);
    CHECK(strstr(s.err, "40315") != NULL);
    CHECK_F(s.out_rte_pct, 26.04, 1e-3);         /* status shows the truth */
    CHECK(s_owned);                               /* we still owe a restore */
    /* no write storm: the retry waits for the next read */
    int n0 = f_nw;
    fronius_storage_tick(T0 + 10);
    fronius_storage_tick(T0 + 20);
    CHECK_I(f_nw, n0);
    fronius_storage_tick(T0 + 30);
    CHECK_I(f_nw, n0 + 3);
    CHECK(!st().blocked);

    /* release puts back what was there, even after a failed block */
    f_ignore_reg = 0;
    fronius_storage_block_discharge(false, 0);
    fronius_storage_tick(T0 + 31);
    CHECK(!st().blocked);
    CHECK(st().err[0] == 0);
    CHECK_I(*R(0, P(F_OUTWRTE)), 2604);
    CHECK_I(*R(0, P(F_STORCTL_MOD)), 3);
    CHECK_I(*R(0, P(F_RVRTTMS)), 65535);
    CHECK(!s_owned);

    /* ignored StorCtl_Mod and ignored RvrtTms are caught the same way */
    reset();
    *R(0, P(F_STORCTL_MOD)) = 1;
    f_ignore_reg = P(F_STORCTL_MOD);
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0);
    CHECK(!st().blocked);
    CHECK(strstr(st().err, "40308") != NULL);
    /* RvrtTms ignored (stays 0xFFFF, SunSpec "not implemented") is NOT an
     * error: the Symo Hybrid 5.0-3-S does exactly that (2026-10-21). The
     * block stands, flagged as one that will not lift itself. */
    reset();
    f_ignore_reg = P(F_RVRTTMS);
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0);
    CHECK(st().blocked);
    CHECK(st().no_revert);
    CHECK(st().err[0] == 0);
    CHECK_I(*R(0, P(F_OUTWRTE)), 0);
    /* an RvrtTms that keeps an old real value is still a failed write */
    reset();
    *R(0, P(F_RVRTTMS)) = 600;
    f_ignore_reg = P(F_RVRTTMS);
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0);
    CHECK(!st().blocked);
    CHECK(strstr(st().err, "40318") != NULL);
}

/* No revert timer: no refresh writes, no reapply loop -- the 30-s read
 * only checks the block is still there. */
static void test_no_revert_device(void)
{
    reset();
    f_ignore_reg = P(F_RVRTTMS);
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0);
    CHECK(st().blocked && st().no_revert);
    int n0 = f_nw;
    for (int64_t t = T0 + 10; t < T0 + 3 * 3600; t += 10) fronius_storage_tick(t);
    CHECK_I(f_nw, n0);                            /* nothing written in 3 h */
    CHECK(st().blocked);

    /* the Fronius takes its limit back on its own: reapplied once */
    *R(0, P(F_OUTWRTE)) = 2604;
    fronius_storage_tick(T0 + 3 * 3600 + 30);
    CHECK(st().blocked);
    CHECK_I(*R(0, P(F_OUTWRTE)), 0);
}

/* The display restarts while our block is in the inverter. Without a revert
 * timer nobody else lifts it: the persisted state must, with the REAL
 * originals (not 100 %), and on the device it was set on. */
static void test_release_after_restart(void)
{
    reset();
    f_ignore_reg = P(F_RVRTTMS);
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0);
    CHECK(st().blocked);
    CHECK(fronius_storage_owed());

    /* the restart: RAM gone, NVS (fake) kept */
    memset(&s_st, 0, sizeof(s_st));
    s_req_on = false; s_req_rvrt = 0; s_req_seq = 0;
    memset(&s_dev, 0, sizeof(s_dev));
    s_owned = s_orig_known = s_active = false;
    s_orig_ctl = s_orig_out = s_orig_rvrt = 0;
    s_in_known = s_in_touched = false; s_orig_in = 0;
    memset(&s_man, 0, sizeof(s_man));
    s_no_revert = false; s_loaded = false;
    memset(&s_nr, 0, sizeof(s_nr)); s_dev_nobat = false; s_sel_at = 0; s_ncand = 0;
    s_dis_seq = 0; s_dis_soc_at = 0; s_dis_hold = false; s_dis_note[0] = 0;
    s_last_read = s_last_refresh = 0; s_seen_seq = 0;

    CHECK(fronius_storage_owed());                /* known again from NVS */
    fronius_storage_tick(T0 + 100);               /* nothing requested: release */
    CHECK(!st().blocked);
    CHECK(st().err[0] == 0);
    CHECK_I(*R(0, P(F_OUTWRTE)), 2604);           /* the operator's 2 kW, not 100 % */
    CHECK_I(*R(0, P(F_STORCTL_MOD)), 3);
    CHECK(!fronius_storage_owed());

    /* and after that restart again: nothing owed, nothing written */
    s_loaded = false; s_owned = false;
    int n0 = f_nw;
    fronius_storage_tick(T0 + 200);
    CHECK(!fronius_storage_owed());
    CHECK_I(f_nw, n0);
}

static void test_write_exception(void)
{
    reset();
    f_exc_reg = P(F_STORCTL_MOD);
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0);
    CHECK(!st().blocked);
    CHECK(strstr(st().err, "Ausnahme 4") != NULL);
    CHECK_I(f_nw, 2);                            /* stopped at the failing write */
}

static void test_dead_connection(void)
{
    /* connect refused */
    reset();
    f_dead = true;
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0);
    fronius_storage_status_t s = st();
    CHECK(!s.ok);
    CHECK(!s.blocked);
    CHECK(strstr(s.err, "Keine Verbindung") != NULL);
    CHECK_I(f_nw, 0);
    CHECK_I(fronius_storage_set_reserve(20.0f), ESP_FAIL);

    /* connects, never answers */
    reset();
    f_mute = true;
    fronius_storage_tick(T0);
    CHECK(!st().ok);
    CHECK(strstr(st().err, "Keine Antwort") != NULL);
    CHECK_I(f_opens, f_closes);
    /* the poll's connection goes back marked: an answer may still come */
    CHECK_I(f_broken, f_closes);

    /* dies in the middle of a block: error, rediscovery, restore later */
    reset();
    fronius_storage_tick(T0);
    CHECK(st().ok);
    fronius_storage_block_discharge(true, 1800);
    f_cut_after = f_requests + 2;               /* read + first write answered */
    fronius_storage_tick(T0 + 1);
    CHECK(st().ok);                              /* the read itself worked */
    CHECK(!st().blocked);
    CHECK(strstr(st().err, "Keine Antwort") != NULL);
    CHECK_I(s_dev.addr, 0);                      /* walk again next time */
    CHECK(s_owned);
    CHECK_I(f_opens, f_closes);
    /* the inverter comes back: block completes */
    f_cut_after = -1;
    fronius_storage_tick(T0 + 31);
    CHECK(st().ok);
    CHECK(st().blocked);
    CHECK_I(s_orig_rvrt, 65535);                 /* the first capture, not 1800 */

    /* dies while blocked: the refresh fails, nothing crashes, the inverter's
     * own timer is the safety net; back again -> block re-applied */
    f_dead = true;
    for (int t = 60; t <= 700; t += 10) fronius_storage_tick(T0 + t);
    CHECK(!st().blocked);
    CHECK(!st().ok);
    f_dead = false;
    fronius_storage_tick(T0 + 730);
    CHECK(st().blocked);
}

static void test_drift_reapplied(void)
{
    reset();
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0);
    CHECK(st().blocked);
    /* the Fronius takes its own limit back (revert ran out / own management) */
    *R(0, P(F_OUTWRTE)) = 2604;
    *R(0, P(F_RVRTTMS)) = 65535;
    int n0 = f_nw;
    fronius_storage_tick(T0 + 30);
    CHECK_I(f_nw - n0, 3);
    CHECK(st().blocked);
    CHECK_I(*R(0, P(F_OUTWRTE)), 0);
    CHECK_I(s_orig_out, 2604);
    /* a block whose timer was reset to "never" counts as not intact */
    *R(0, P(F_RVRTTMS)) = 65535;
    n0 = f_nw;
    fronius_storage_tick(T0 + 60);
    CHECK_I(f_nw - n0, 3);
    CHECK_I(*R(0, P(F_RVRTTMS)), 1800);
}

static void test_leftover_after_reboot(void)
{
    /* the display restarted inside a block: the inverter still shows our 0 */
    reset();
    *R(0, P(F_OUTWRTE)) = 0;
    *R(0, P(F_RVRTTMS)) = 1200;
    fronius_storage_tick(T0);
    CHECK_I(f_nw, 0);                            /* never touched unasked */
    CHECK(!st().blocked);
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0 + 1);
    CHECK(st().blocked);
    CHECK(!s_orig_known);
    int n0 = f_nw;
    fronius_storage_block_discharge(false, 0);
    fronius_storage_tick(T0 + 2);
    CHECK_I(f_nw - n0, 2);                       /* RvrtTms stays running */
    CHECK_I(f_wreg[n0], P(F_OUTWRTE));      CHECK_I(f_wval[n0], 10000);
    CHECK_I(f_wreg[n0 + 1], P(F_STORCTL_MOD)); CHECK_I(f_wval[n0 + 1], 1);
    CHECK(!st().blocked);
    CHECK(!s_owned);
}

static void test_set_reserve(void)
{
    reset();
    CHECK_I(fronius_storage_set_reserve(15.0f), ESP_ERR_INVALID_STATE);  /* no tick yet */
    fronius_storage_tick(T0);
    CHECK_I(fronius_storage_set_reserve(-1.0f), ESP_ERR_INVALID_ARG);
    CHECK_I(fronius_storage_set_reserve(100.5f), ESP_ERR_INVALID_ARG);
    CHECK_I(fronius_storage_set_reserve(NAN), ESP_ERR_INVALID_ARG);
    CHECK_I(f_nw, 0);
    CHECK_I(fronius_storage_set_reserve(15.0f), ESP_OK);
    CHECK_I(f_nw, 1);
    CHECK_I(f_wreg[0], P(F_MINRSVPCT)); CHECK_I(f_wval[0], 1500);
    CHECK_F(st().reserve_pct, 15.0, 1e-3);
    CHECK(st().err[0] == 0);
    CHECK_I(f_opens, f_closes);

    f_ignore_reg = P(F_MINRSVPCT);
    CHECK_I(fronius_storage_set_reserve(20.0f), ESP_FAIL);
    CHECK_F(st().reserve_pct, 15.0, 1e-3);
    CHECK(strstr(st().err, "Nicht übernommen") != NULL);
}

static void test_device_choice(void)
{
    /* nothing configured */
    reset();
    f_nlist = 0;
    fronius_storage_tick(T0);
    CHECK(!st().ok);
    CHECK(strstr(st().err, "Kein Fronius") != NULL);
    CHECK_I(f_opens, 0);

    /* wrong role, disabled, other maker: skipped. A Fronius without 124
     * (plain string inverter): tried, passed over. */
    reset();
    f_nlist = 0;
    f_dev[1].ip = "192.168.177.34"; f_map_real(1); *R(1, 40303) = 125;
    add_dev("192.168.177.50", MB_MFR_FRONIUS, MB_ROLE_GRID, true);
    add_dev("192.168.177.51", MB_MFR_FRONIUS, MB_ROLE_INVERTER, false);
    add_dev("192.168.177.52", MB_MFR_DEYE, MB_ROLE_INVERTER, true);
    add_dev("192.168.177.34", MB_MFR_FRONIUS, MB_ROLE_INVERTER, true);
    add_dev("192.168.177.33", MB_MFR_FRONIUS, MB_ROLE_INVERTER, true);
    fronius_storage_tick(T0);
    CHECK(st().ok);
    CHECK(!strcmp(st().ip, "192.168.177.33"));
    CHECK_I(f_opens, 2);

    /* removed from the settings -> forgotten (nothing of ours in force) */
    f_nlist = 0;
    fronius_storage_tick(T0 + 30);
    CHECK(!st().ok);
    CHECK(strstr(st().err, "Kein Fronius") != NULL);

    /* ...but a device that still carries our block is kept for the restore */
    reset();
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0);
    CHECK(st().blocked);
    f_nlist = 0;
    fronius_storage_block_discharge(false, 0);
    fronius_storage_tick(T0 + 1);
    CHECK(!s_owned);
    CHECK_I(*R(0, P(F_OUTWRTE)), 2604);
}

/* 1.6: the originals could not be saved -> no new setting is written (it
 * could not be taken back after a restart). A release still works. */
static void test_no_setting_without_saved_originals(void)
{
    reset();
    fronius_storage_tick(T0);
    int n0 = f_nw;
    fake_nvs_fail = true;
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0 + 1);
    CHECK_I(f_nw, n0);                      /* not one Modbus write */
    CHECK(!s_owned);
    CHECK(!st().blocked);
    CHECK(strstr(st().err, "nicht speicherbar") != NULL);

    /* NVS works again: the block goes in ... */
    fake_nvs_fail = false;
    fronius_storage_tick(T0 + 40);
    CHECK(st().blocked);
    /* ... and can be released even while NVS fails. */
    fake_nvs_fail = true;
    fronius_storage_block_discharge(false, 0);
    fronius_storage_tick(T0 + 41);
    CHECK(!st().blocked);
    CHECK_I(*R(0, P(F_OUTWRTE)), 2604);
    fake_nvs_fail = false;
}

/* ------------------------- forced charge/discharge ---------------------- */

#define NEG(v) ((uint16_t)(int16_t)-(v))

/* The writes since n0 are exactly these (register, value) pairs, in order. */
static void expect_writes(int n0, int n, const uint16_t (*w)[2])
{
    CHECK_I(f_nw - n0, n);
    for (int i = 0; i < n && n0 + i < f_nw; i++) {
        CHECK_I(f_wreg[n0 + i], w[i][0]);
        CHECK_I(f_wval[n0 + i], w[i][1]);
    }
}

/* Restart of the display: RAM gone, NVS (fake) kept. */
static void restart(void)
{
    memset(&s_st, 0, sizeof(s_st));
    s_req_on = false; s_req_rvrt = 0; s_req_seq = 0;
    memset(&s_dev, 0, sizeof(s_dev));
    s_owned = s_orig_known = s_active = false;
    s_orig_ctl = s_orig_out = s_orig_rvrt = 0;
    s_in_known = s_in_touched = false; s_orig_in = 0;
    s_applied = FS_M_NONE; s_applied_w = 0;
    memset(&s_tgt, 0, sizeof(s_tgt));
    memset(&s_man, 0, sizeof(s_man)); s_man_end[0] = 0;
    s_req_cap = 0; s_applied_cap = false; s_cap_want = false; s_req_lock = false;
    s_no_revert = false; s_loaded = false;
    memset(&s_nr, 0, sizeof(s_nr)); s_dev_nobat = false; s_sel_at = 0; s_ncand = 0;
    s_dis_seq = 0; s_dis_soc_at = 0; s_dis_hold = false; s_dis_note[0] = 0;
    s_last_read = s_last_refresh = 0; s_seen_seq = 0;
    s_restore_only = s_dev_pending = s_again = s_rec_dirty = false;
    s_rst_due = s_rst_failed = s_rst_confirmed = false;
    s_rst_rc = 0; s_rst_tries = 0; s_rst_last = s_rst_ok_at = 0; s_rst_err[0] = 0;
    s_man_seq = 0; s_man_end_seq = 0;
    s_own_sn[0] = 0; s_sn_fresh = s_swap = s_orphan = false;
    s_try_seq = 0; s_applied_seq = 0; s_adopt_rvrt = false;
}

/* ------------- 1.4: a replaced inverter only gets its restore ----------- */

#define IP_A "192.168.177.33"
#define IP_B "192.168.177.34"

/* Fronius A carries our block; the operator replaces it by B in the list. */
static void block_a_then_replace_by_b(void)
{
    reset();
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0);
    CHECK(st().blocked);
    CHECK_I(*R(0, P(F_OUTWRTE)), 0);
    f_nlist = 0;
    f_dev[1].ip = IP_B; f_map_real(1);
    add_dev(IP_B, MB_MFR_FRONIUS, MB_ROLE_INVERTER, true);
}

static int writes_to(int dev, int n0)
{
    int n = 0;
    for (int i = n0; i < f_nw && i < 256; i++) n += f_wdev[i] == dev;
    return n;
}

static void test_replaced_device_gets_only_the_restore(void)
{
    block_a_then_replace_by_b();
    /* a charge is asked for before any tick has seen the replacement */
    uint32_t seq = 0;
    CHECK_I(fronius_storage_force_start(FRONIUS_FORCE_CHARGE, 3000, 60, 90, T0 + 1, FRONIUS_SRC_WEB, &seq), ESP_OK);
    CHECK(seq != 0);
    int n0 = f_nw;
    fronius_storage_tick(T0 + 1);
    /* A: exactly the restore -- the operator's limits, the bits, the timer */
    static const uint16_t rst[][2] = {
        { P(F_OUTWRTE), 2604 }, { P(F_STORCTL_MOD), 3 }, { P(F_RVRTTMS), 65535 },
    };
    expect_writes(n0, 3, rst);
    CHECK_I(writes_to(0, n0), 3);
    CHECK_I(writes_to(1, n0), 0);
    CHECK_I(f_opens_dev[1], 0);                    /* B not even opened */
    CHECK_I(*R(0, P(F_OUTWRTE)), 2604);
    CHECK_I(*R(0, P(F_INWRTE)), 2604);             /* no charge order reached A */
    CHECK_I(*R(0, P(F_STORCTL_MOD)), 3);
    CHECK_I(f_own_ok[0], 1);                       /* own connection: for this session only */
    CHECK(!fs_restore_owed());
    fronius_storage_status_t s = st();
    CHECK(!s.forcing && !s.blocked && !s.own_active);
    CHECK_I(s.force, FRONIUS_FORCE_OFF);           /* the order was refused, not parked */
    CHECK_I(s.force_seq, 0);
    CHECK_I(s.force_end_seq, seq);
    CHECK(strstr(s.force_end, "Fronius ersetzt") != NULL);
    CHECK(s.restore_confirmed && !s.restore_failed && !s.restore_needed && !s.owed);
    CHECK(!s.dev_pending);
    CHECK(!s_owned);

    /* assignment settled: the block the manager still asks for goes to B,
     * at the next tick and without waiting for the 30-s read */
    n0 = f_nw;
    fronius_storage_tick(T0 + 11);
    CHECK(st().blocked);
    CHECK(!strcmp(st().ip, IP_B));
    CHECK_I(*R(1, P(F_OUTWRTE)), 0);
    CHECK_I(writes_to(0, n0), 0);
    CHECK_I(f_opens_dev[0], 2);
    CHECK_I(f_own_ok[1], 0);                       /* B is in the list: never a connection of our own */
    CHECK_I(*R(0, P(F_OUTWRTE)), 2604);
    /* and a new order is taken again */
    CHECK_I(fronius_storage_force_start(FRONIUS_FORCE_CHARGE, 3000, 60, 90, T0 + 12, FRONIUS_SRC_WEB, &seq), ESP_OK);
    fronius_storage_tick(T0 + 12);
    CHECK(st().forcing);
    CHECK_I((int16_t)*R(1, P(F_OUTWRTE)), -3906);  /* 3000 W of 7680 W */
    CHECK_I(*R(0, P(F_OUTWRTE)), 2604);
}

static void test_replaced_device_restore_fails(void)
{
    block_a_then_replace_by_b();
    f_ignore_reg = P(F_OUTWRTE);                   /* A acknowledges and keeps the block */
    int n0 = f_nw;
    fronius_storage_tick(T0 + 30);                 /* the regular read notices the replacement */
    fronius_storage_status_t s = st();
    CHECK(s.dev_pending);
    CHECK(s.owed && s.restore_needed && s.restore_failed && !s.restore_confirmed);
    CHECK_I(s.restore_tries, 1);
    CHECK_I(writes_to(1, n0), 0);
    CHECK_I(f_opens_dev[1], 0);

    /* no new order while the assignment is open */
    uint32_t seq = 77;
    CHECK_I(fronius_storage_force_start(FRONIUS_FORCE_CHARGE, 3000, 60, 90, T0 + 2, FRONIUS_SRC_MQTT, &seq),
            ESP_ERR_INVALID_STATE);
    CHECK_I(seq, 0);
    CHECK_I(fronius_storage_force(FRONIUS_FORCE_DISCHARGE, 3000, 60, 20, T0 + 2), ESP_ERR_INVALID_STATE);
    CHECK_I(st().force, FRONIUS_FORCE_OFF);

    /* nothing by hand either, and no connection for it -- to neither device */
    int o0 = f_opens, w0 = f_nw;
    bool as_base = true;
    CHECK_I(fronius_storage_set(FRONIUS_REG_OUT, 50.0f, &as_base), ESP_FAIL);
    CHECK(!as_base);
    CHECK(strstr(st().err, "erst Rücknahme an " IP_A) != NULL);
    CHECK_I(fronius_storage_set_reserve(20.0f), ESP_FAIL);
    CHECK_I(fronius_storage_set(FRONIUS_REG_GRID, 0.0f, NULL), ESP_FAIL);
    CHECK_I(f_opens, o0);
    CHECK_I(f_nw, w0);
    CHECK_I(s_orig_out, 2604);                     /* the base to put back is untouched */
    CHECK(st().dev_pending);

    /* the block is still asked for and its refresh would be due: A gets
     * restore attempts only -- no revert timer of ours, no 0 % */
    n0 = f_nw;
    fronius_storage_tick(T0 + 700);
    fronius_storage_tick(T0 + 1400);
    CHECK(f_nw > n0);
    for (int i = n0; i < f_nw; i++) {
        CHECK_I(f_wdev[i], 0);
        CHECK(!(f_wreg[i] == P(F_RVRTTMS) && f_wval[i] == 1800));
        CHECK(!(f_wreg[i] == P(F_OUTWRTE) && f_wval[i] == 0));
        CHECK(f_wreg[i] != P(F_INWRTE));
    }
    CHECK_I(st().restore_tries, 3);
    CHECK_I(f_opens_dev[1], 0);

    /* A takes the restore: confirmed there, then B */
    f_ignore_reg = 0;
    fronius_storage_tick(T0 + 1430);
    s = st();
    CHECK(!s.dev_pending && s.restore_confirmed && !s.restore_failed && !s.owed);
    CHECK_I(s.restore_tries, 0);
    CHECK_I(*R(0, P(F_OUTWRTE)), 2604);
    fronius_storage_tick(T0 + 1440);
    CHECK(st().blocked);
    CHECK_I(*R(1, P(F_OUTWRTE)), 0);
    CHECK_I(fronius_storage_set_reserve(20.0f), ESP_OK);
    CHECK_I(*R(1, P(F_MINRSVPCT)), 2000);
    CHECK_I(*R(0, P(F_MINRSVPCT)), 1200);
}

/* ------------- 2.3: "readable" does not hide a failed restore ----------- */

static void test_restore_failure_shows_despite_good_read(void)
{
    reset();
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0);
    fronius_storage_status_t s = st();
    CHECK(s.readable && s.own_active && s.owed);
    CHECK(!s.restore_needed && !s.restore_failed && !s.restore_confirmed);

    /* release: the model reads fine, one write is acknowledged and not kept */
    f_ignore_reg = P(F_OUTWRTE);
    fronius_storage_block_discharge(false, 0);
    fronius_storage_tick(T0 + 10);
    s = st();
    CHECK(s.ok && s.readable);                     /* the first read succeeded ... */
    CHECK(!s.own_active && !s.blocked);
    CHECK(s.owed && s.restore_needed);             /* ... and the restore is open */
    CHECK(s.restore_failed && !s.restore_confirmed);
    CHECK_I(s.restore_tries, 1);
    CHECK_I(s.restore_rc, FS_E_VERIFY);
    CHECK_I(s.restore_last, T0 + 10);
    CHECK_I(s.restore_ok_at, 0);
    CHECK(strstr(s.restore_err, "Nicht übernommen") != NULL);

    /* a write refused with an exception counts the same */
    f_ignore_reg = 0; f_exc_reg = P(F_STORCTL_MOD);
    fronius_storage_tick(T0 + 40);
    s = st();
    CHECK(s.ok && s.restore_failed && s.restore_needed);
    CHECK_I(s.restore_tries, 2);
    CHECK_I(s.restore_rc, FS_E_EXC);
    CHECK(strstr(s.restore_err, "Modbus-Ausnahme") != NULL);

    /* a successful write by hand in between must not clear it */
    CHECK_I(fronius_storage_set_reserve(15.0f), ESP_OK);
    s = st();
    CHECK(s.err[0] == 0);
    CHECK(s.restore_failed && s.restore_needed && s.restore_err[0] != 0);

    /* no connection at all: still the same open restore, one more attempt */
    f_exc_reg = 0; f_dead = true;
    fronius_storage_tick(T0 + 70);
    s = st();
    CHECK(!s.ok && !s.readable);
    CHECK(s.restore_failed && s.restore_needed);
    CHECK_I(s.restore_tries, 3);

    f_dead = false;
    fronius_storage_tick(T0 + 100);
    s = st();
    CHECK(s.readable && !s.owed && !s.restore_needed && !s.restore_failed && s.restore_confirmed);
    CHECK_I(s.restore_tries, 0);
    CHECK_I(s.restore_rc, 0);
    CHECK(s.restore_err[0] == 0);
    CHECK_I(s.restore_ok_at, T0 + 100);
    CHECK_I(*R(0, P(F_OUTWRTE)), 2604);
    CHECK_I(*R(0, P(F_STORCTL_MOD)), 3);

    /* a new block: nothing confirmed any more, nothing failed */
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0 + 110);
    s = st();
    CHECK(s.own_active && !s.restore_confirmed && !s.restore_needed && !s.restore_failed);

    /* a failed restore, then the block is wanted again and goes in: no
     * restore pending, the warning ends */
    f_ignore_reg = P(F_OUTWRTE);
    fronius_storage_block_discharge(false, 0);
    fronius_storage_tick(T0 + 120);
    CHECK(st().restore_failed);
    f_ignore_reg = 0;
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0 + 130);
    s = st();
    CHECK(s.blocked && !s.restore_failed && !s.restore_needed);
}

/* The restore is confirmed, but its marker in NVS cannot be cleared. */
static void test_marker_not_cleared(void)
{
    reset();
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0);
    fake_nvs_fail = true;
    fronius_storage_block_discharge(false, 0);
    fronius_storage_tick(T0 + 10);
    fronius_storage_status_t s = st();
    CHECK(!s.owed && s.restore_confirmed && !s.restore_failed);
    CHECK(s.nvs_pending);
    CHECK(fronius_storage_owed());                 /* keeps the manager ticking us */
    /* NVS works again: the marker goes with the next session */
    fake_nvs_fail = false;
    fronius_storage_tick(T0 + 40);
    CHECK(!st().nvs_pending);
    CHECK(!fronius_storage_owed());
    restart();
    CHECK(!fronius_storage_owed());

    /* ... and the restart that comes BEFORE the marker could be cleared: the
     * old marker says "owed", the inverter shows the originals -- the marker
     * is cleared without one write to the inverter. */
    reset();
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0);
    fake_nvs_fail = true;
    fronius_storage_block_discharge(false, 0);
    fronius_storage_tick(T0 + 10);
    fake_nvs_fail = false;
    restart();
    CHECK(fronius_storage_owed());
    CHECK(st().restore_needed);                    /* known before the first tick */
    int n0 = f_nw;
    fronius_storage_tick(T0 + 100);
    CHECK_I(f_nw, n0);
    s = st();
    CHECK(!s.owed && s.restore_confirmed && !s.nvs_pending);
    CHECK(!fronius_storage_owed());
    restart();
    CHECK(!fronius_storage_owed());
}

/* A changed base value that cannot be saved is not taken. */
static void test_base_value_not_saved(void)
{
    reset();
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0);
    fake_nvs_fail = true;
    bool as_base = true;
    int n0 = f_nw;
    CHECK_I(fronius_storage_set(FRONIUS_REG_OUT, 50.0f, &as_base), ESP_FAIL);
    CHECK(!as_base);
    CHECK_I(s_orig_out, 2604);
    CHECK_I(f_nw, n0);
    CHECK(strstr(st().err, "Grundwert nicht speicherbar") != NULL);
    CHECK(st().blocked);
    CHECK_I(fronius_storage_set(FRONIUS_REG_CTL, 1.0f, &as_base), ESP_FAIL);
    CHECK_I(s_orig_ctl, 3);
    fake_nvs_fail = false;
    CHECK_I(fronius_storage_set(FRONIUS_REG_OUT, 50.0f, &as_base), ESP_OK);
    CHECK(as_base);
    CHECK_I(s_orig_out, 5000);
    /* on record: the release after a restart puts the NEW base back */
    restart();
    fronius_storage_tick(T0 + 100);
    CHECK_I(*R(0, P(F_OUTWRTE)), 5000);
    CHECK(!fronius_storage_owed());
}

/* ------------------ 1.5: orders by number, not by end time -------------- */

static void test_force_order_numbers(void)
{
    reset();
    fronius_storage_tick(T0);
    uint32_t a = 0, b = 0;
    CHECK_I(fronius_storage_force_start(FRONIUS_FORCE_CHARGE, 3000, 60, 90, T0, FRONIUS_SRC_PLAN, &a), ESP_OK);
    fs_man_t seen_a = s_man;                       /* what a tick working on A holds */
    fronius_storage_status_t s = st();
    CHECK(a != 0);
    CHECK_I(s.force_seq, a);
    CHECK_I(s.force_src, FRONIUS_SRC_PLAN);
    CHECK(!strcmp(fronius_storage_src_name(s.force_src), "Plan"));

    /* the same order again, in the same second, from the web page */
    CHECK_I(fronius_storage_force_start(FRONIUS_FORCE_CHARGE, 3000, 60, 90, T0, FRONIUS_SRC_WEB, &b), ESP_OK);
    CHECK(b != 0 && b != a);
    CHECK_I(s_man.mode, seen_a.mode);              /* indistinguishable by mode ... */
    CHECK(s_man.until == seen_a.until);            /* ... and end time             */

    /* A's end -- by its owner or by the tick that still works on A -- leaves B alone */
    CHECK(!fronius_storage_force_release(a, "Plan beendet"));
    man_finish(&seen_a, "Zeit abgelaufen");
    s = st();
    CHECK_I(s.force, FRONIUS_FORCE_CHARGE);
    CHECK_I(s.force_seq, b);
    CHECK_I(s.force_src, FRONIUS_SRC_WEB);
    CHECK(s.force_end[0] == 0);
    CHECK_I(s.force_end_seq, 0);
    CHECK(!fronius_storage_force_release(0, "x"));
    CHECK_I(st().force, FRONIUS_FORCE_CHARGE);
    fronius_storage_tick(T0 + 1);
    CHECK(st().forcing);

    /* B's own number ends it */
    CHECK(fronius_storage_force_release(b, "im Web beendet"));
    s = st();
    CHECK_I(s.force, FRONIUS_FORCE_OFF);
    CHECK_I(s.force_seq, 0);
    CHECK_I(s.force_end_seq, b);
    CHECK(!strcmp(s.force_end, "im Web beendet"));
    CHECK(!fronius_storage_force_release(b, "nochmal"));   /* over is over */
    CHECK(!strcmp(st().force_end, "im Web beendet"));
    fronius_storage_tick(T0 + 2);
    CHECK(!st().forcing);
    CHECK_I(*R(0, P(F_OUTWRTE)), 2604);

    /* the tick's own endings carry the number too */
    uint32_t c = 0;
    CHECK_I(fronius_storage_force_start(FRONIUS_FORCE_CHARGE, 3000, 1, 90, T0 + 10, FRONIUS_SRC_THRESHOLD, &c), ESP_OK);
    CHECK(c != b && c != a && c != 0);
    fronius_storage_tick(T0 + 10);
    CHECK(st().forcing);
    fronius_storage_tick(T0 + 70);
    s = st();
    CHECK(!s.forcing);
    CHECK_I(s.force_end_seq, c);
    CHECK(strstr(s.force_end, "Zeit abgelaufen") != NULL);

    /* the old calls still work: a number, no source; stop ends whatever runs */
    CHECK_I(fronius_storage_force(FRONIUS_FORCE_DISCHARGE, 2000, 30, 20, T0 + 80), ESP_OK);
    s = st();
    CHECK(s.force_seq != 0 && s.force_seq != c);
    CHECK_I(s.force_src, FRONIUS_SRC_UNKNOWN);
    CHECK(!strcmp(fronius_storage_src_name(s.force_src), ""));
    uint32_t d = s.force_seq;
    fronius_storage_force_stop("über MQTT beendet");
    CHECK_I(st().force, FRONIUS_FORCE_OFF);
    CHECK_I(st().force_end_seq, d);
    CHECK_I(fronius_storage_force_start(FRONIUS_FORCE_OFF, 2000, 30, 20, T0, FRONIUS_SRC_WEB, &d), ESP_ERR_INVALID_ARG);
    CHECK_I(d, 0);
    CHECK(!strcmp(fronius_storage_src_name(FRONIUS_SRC_THRESHOLD), "Preisschwelle"));
    CHECK(!strcmp(fronius_storage_src_name(FRONIUS_SRC_MQTT), "MQTT"));
    CHECK(!strcmp(fronius_storage_src_name(FRONIUS_SRC_DISPLAY), "Display"));
    CHECK(!strcmp(fronius_storage_src_name(FRONIUS_SRC_WEB), "Web"));
}

static void test_force_charge(void)
{
    reset();
    fronius_storage_tick(T0);
    CHECK_I(f_nw, 0);
    /* 3000 W of WChaMax 7680 = 39.0625 % -> 3906 at scale -2 */
    CHECK_I(fronius_storage_force(FRONIUS_FORCE_CHARGE, 3000, 30, 90, T0), ESP_OK);
    CHECK_I(f_nw, 0);                             /* applied in the tick, not here */
    CHECK(fronius_storage_owed());                /* ...so the manager keeps ticking */
    fronius_storage_tick(T0 + 1);
    /* timer first; the charge limit opens (2604 -> 3906) before the discharge
     * side closes (2604 -> -3906); the bits last */
    static const uint16_t w1[][2] = {
        { P(F_RVRTTMS), FS_FORCE_RVRT_S }, { P(F_INWRTE), 3906 },
        { P(F_OUTWRTE), NEG(3906) },       { P(F_STORCTL_MOD), 3 },
    };
    expect_writes(0, 4, w1);
    fronius_storage_status_t s = st();
    CHECK(s.forcing);
    CHECK(!s.blocked);
    CHECK(s.err[0] == 0);
    CHECK_I(s.force, FRONIUS_FORCE_CHARGE);
    CHECK_I(s.force_w, 3000);
    CHECK_I(s.force_until, T0 + 30 * 60);
    CHECK_F(s.in_rte_pct, 39.06, 1e-3);
    CHECK_F(s.out_rte_pct, -39.06, 1e-3);
    CHECK(s.owed);
    CHECK(!fronius_storage_rollback_safe());       /* InWRte is ours now */
    CHECK_I(s_orig_in, 2604);

    /* nothing more while it runs (only the 600-s timer every 200 s) */
    int n0 = f_nw;
    for (int64_t t = T0 + 10; t < T0 + 30 * 60 - 10; t += 10) fronius_storage_tick(t);
    for (int i = n0; i < f_nw; i++) CHECK_I(f_wreg[i], P(F_RVRTTMS));
    CHECK(st().forcing);

    /* the ESP's own time limit: everything back as the operator had it,
     * the discharge side opens first */
    n0 = f_nw;
    fronius_storage_tick(T0 + 30 * 60);
    static const uint16_t w2[][2] = {
        { P(F_OUTWRTE), 2604 }, { P(F_INWRTE), 2604 },
        { P(F_STORCTL_MOD), 3 }, { P(F_RVRTTMS), 65535 },
    };
    expect_writes(n0, 4, w2);
    s = st();
    CHECK(!s.forcing && !s.owed);
    CHECK_I(s.force, FRONIUS_FORCE_OFF);
    CHECK(strcmp(s.force_end, "Zeit abgelaufen") == 0);
    CHECK(fronius_storage_rollback_safe());
    CHECK(!fronius_storage_owed());
    n0 = f_nw;
    for (int t = 10; t < 3600; t += 10) fronius_storage_tick(T0 + 30 * 60 + t);
    CHECK_I(f_nw, n0);
}

static void test_force_discharge(void)
{
    reset();
    fronius_storage_force(FRONIUS_FORCE_DISCHARGE, 3000, 60, 20, T0);
    fronius_storage_tick(T0);
    /* the discharge limit opens before the charge side closes */
    static const uint16_t w1[][2] = {
        { P(F_RVRTTMS), FS_FORCE_RVRT_S }, { P(F_OUTWRTE), 3906 },
        { P(F_INWRTE), NEG(3906) },        { P(F_STORCTL_MOD), 3 },
    };
    expect_writes(0, 4, w1);
    CHECK(st().forcing);

    /* by hand: off */
    int n0 = f_nw;
    fronius_storage_force(FRONIUS_FORCE_OFF, 0, 0, 0, T0 + 50);
    fronius_storage_tick(T0 + 51);
    static const uint16_t w2[][2] = {
        { P(F_INWRTE), 2604 }, { P(F_OUTWRTE), 2604 },
        { P(F_STORCTL_MOD), 3 }, { P(F_RVRTTMS), 65535 },
    };
    expect_writes(n0, 4, w2);
    CHECK(strcmp(st().force_end, "von Hand beendet") == 0);
    CHECK(!st().owed);

    /* more than the inverter can: clamped to WChaMax = 100 % */
    reset();
    fronius_storage_force(FRONIUS_FORCE_DISCHARGE, 9000, 10, 0, T0);
    fronius_storage_tick(T0);
    CHECK_I(*R(0, P(F_OUTWRTE)), 10000);
    CHECK_I(*R(0, P(F_INWRTE)), NEG(10000));
}

static void test_force_soc_end(void)
{
    /* the BYD reads 79.2 %: a charge to 50 % is over before it begins */
    reset();
    fronius_storage_force(FRONIUS_FORCE_CHARGE, 2000, 60, 50, T0);
    fronius_storage_tick(T0);
    CHECK_I(f_nw, 0);
    CHECK(strcmp(st().force_end, "Ziel-SoC erreicht") == 0);
    CHECK(!fronius_storage_owed());

    /* to 90 %: runs until the SoC is there */
    fronius_storage_force(FRONIUS_FORCE_CHARGE, 2000, 60, 90, T0 + 10);
    fronius_storage_tick(T0 + 10);
    CHECK(st().forcing);
    *R(0, P(F_CHASTATE)) = 8990;
    fronius_storage_tick(T0 + 40);
    CHECK(st().forcing);
    *R(0, P(F_CHASTATE)) = 9000;
    fronius_storage_tick(T0 + 70);
    CHECK(!st().forcing && !st().owed);
    CHECK_I(*R(0, P(F_INWRTE)), 2604);
    CHECK_I(*R(0, P(F_OUTWRTE)), 2604);

    /* a discharge stops at or below its SoC */
    reset();
    *R(0, P(F_CHASTATE)) = 2100;
    fronius_storage_force(FRONIUS_FORCE_DISCHARGE, 2000, 60, 20, T0);
    fronius_storage_tick(T0);
    CHECK(st().forcing);
    *R(0, P(F_CHASTATE)) = 2000;
    fronius_storage_tick(T0 + 30);
    CHECK(!st().forcing && !st().owed);
}

/* The operator's forced mode wins over the manager's block; when it ends the
 * block comes back (with InWRte put back), and a release later restores all. */
static void test_force_over_block(void)
{
    reset();
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0);
    CHECK(st().blocked);
    fronius_storage_force(FRONIUS_FORCE_CHARGE, 3000, 30, 100, T0 + 5);
    fronius_storage_tick(T0 + 5);
    CHECK(st().forcing && !st().blocked);
    CHECK_I(*R(0, P(F_INWRTE)), 3906);
    CHECK_I(*R(0, P(F_OUTWRTE)), NEG(3906));
    CHECK_I(s_orig_out, 2604);                    /* not the block's 0 */

    int n0 = f_nw;
    fronius_storage_force(FRONIUS_FORCE_OFF, 0, 0, 0, T0 + 10);
    fronius_storage_tick(T0 + 10);
    static const uint16_t w1[][2] = {
        { P(F_RVRTTMS), 1800 }, { P(F_OUTWRTE), 0 },
        { P(F_INWRTE), 2604 },  { P(F_STORCTL_MOD), 3 },
    };
    expect_writes(n0, 4, w1);
    CHECK(st().blocked && !st().forcing);

    fronius_storage_block_discharge(false, 0);
    fronius_storage_tick(T0 + 20);
    CHECK(!st().owed);
    CHECK_I(*R(0, P(F_OUTWRTE)), 2604);
    CHECK_I(*R(0, P(F_INWRTE)), 2604);
    CHECK_I(*R(0, P(F_STORCTL_MOD)), 3);
    CHECK_I(*R(0, P(F_RVRTTMS)), 65535);
}

/* A forced mode does not survive a restart of the display: the persisted
 * originals (InWRte included) are put back. */
static void test_force_restart_releases(void)
{
    reset();
    f_ignore_reg = P(F_RVRTTMS);                  /* like the real device */
    fronius_storage_force(FRONIUS_FORCE_DISCHARGE, 2500, 120, 15, T0);
    fronius_storage_tick(T0);
    CHECK(st().forcing && st().no_revert);
    restart();
    CHECK(fronius_storage_owed());
    CHECK(!fronius_storage_rollback_safe());
    fronius_storage_tick(T0 + 100);
    CHECK(!st().forcing && !st().owed);
    CHECK_I(*R(0, P(F_OUTWRTE)), 2604);
    CHECK_I(*R(0, P(F_INWRTE)), 2604);
    CHECK_I(*R(0, P(F_STORCTL_MOD)), 3);
    CHECK(fronius_storage_rollback_safe());

    /* without a revert timer the time limit is still kept */
    reset();
    f_ignore_reg = P(F_RVRTTMS);
    fronius_storage_force(FRONIUS_FORCE_CHARGE, 2500, 5, 100, T0);
    fronius_storage_tick(T0);
    CHECK(st().forcing);
    for (int64_t t = T0 + 10; t < T0 + 300; t += 10) fronius_storage_tick(t);
    CHECK(st().forcing);
    fronius_storage_tick(T0 + 300);
    CHECK(!st().forcing && !st().owed);

    /* a clock step backwards does not stretch it */
    reset();
    fronius_storage_force(FRONIUS_FORCE_CHARGE, 2500, 5, 100, T0 + 100000);
    fronius_storage_tick(T0);
    CHECK(!st().forcing);
    CHECK(strcmp(st().force_end, "Zeit abgelaufen") == 0);
}

/* A block record written by the firmware before forced modes (no InWRte
 * fields) is read, released correctly, and a forced mode on top of it takes
 * InWRte's original from the inverter. */
static void test_force_old_record(void)
{
    reset();
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0);
    fs_rec_t r;
    CHECK_I(nvs_store_get_fs_state(&r, sizeof(r)), ESP_OK);
    nvs_store_set_fs_state(&r, offsetof(fs_rec_t, in));   /* the old length */
    restart();
    CHECK(fronius_storage_owed());
    CHECK(fronius_storage_rollback_safe());
    CHECK(!s_in_known);
    fronius_storage_force(FRONIUS_FORCE_CHARGE, 3000, 30, 100, T0 + 10);
    fronius_storage_tick(T0 + 10);
    CHECK(st().forcing);
    CHECK(s_in_known);
    CHECK_I(s_orig_in, 2604);
    fronius_storage_force(FRONIUS_FORCE_OFF, 0, 0, 0, T0 + 20);
    fronius_storage_tick(T0 + 20);
    CHECK(!st().owed);
    CHECK_I(*R(0, P(F_INWRTE)), 2604);
    CHECK_I(*R(0, P(F_OUTWRTE)), 2604);
}

static void test_force_args(void)
{
    reset();
    CHECK_I(fronius_storage_force(FRONIUS_FORCE_CHARGE, 50, 10, 100, T0), ESP_ERR_INVALID_ARG);
    CHECK_I(fronius_storage_force(FRONIUS_FORCE_CHARGE, 20000, 10, 100, T0), ESP_ERR_INVALID_ARG);
    CHECK_I(fronius_storage_force(FRONIUS_FORCE_CHARGE, 1000, FRONIUS_FORCE_MAX_MIN + 1, 100, T0), ESP_ERR_INVALID_ARG);
    CHECK_I(fronius_storage_force(FRONIUS_FORCE_CHARGE, 1000, 10, 101, T0), ESP_ERR_INVALID_ARG);
    CHECK_I(fronius_storage_force(FRONIUS_FORCE_CHARGE, 1000, 10, NAN, T0), ESP_ERR_INVALID_ARG);
    CHECK_I(fronius_storage_force((fronius_force_t)7, 1000, 10, 50, T0), ESP_ERR_INVALID_ARG);
    CHECK_I(st().force, FRONIUS_FORCE_OFF);
    CHECK_I(fronius_storage_force(FRONIUS_FORCE_CHARGE, 1000, 0, 100, T0), ESP_OK);
    CHECK_I(st().force_until, T0 + FRONIUS_FORCE_DEF_MIN * 60);
    fronius_storage_tick(T0);
    CHECK_I(f_opens, f_closes);
}

/* The inverter acknowledges, keeps its old InWRte: an error, not "forcing". */
static void test_force_ignored(void)
{
    reset();
    f_ignore_reg = P(F_INWRTE);
    fronius_storage_force(FRONIUS_FORCE_CHARGE, 3000, 30, 100, T0);
    fronius_storage_tick(T0);
    CHECK(!st().forcing);
    CHECK(strstr(st().err, "Nicht übernommen") != NULL);
    CHECK_I(f_nw, 2);                             /* timer, InWRte -- and stopped there: */
    CHECK_I(*R(0, P(F_OUTWRTE)), 2604);           /* the discharge side never closed */
    CHECK(st().owed);                             /* the half that went in comes back out */
    fronius_storage_force(FRONIUS_FORCE_OFF, 0, 0, 0, T0 + 5);
    f_ignore_reg = 0;
    fronius_storage_tick(T0 + 5);
    CHECK(!st().owed);
    CHECK_I(*R(0, P(F_OUTWRTE)), 2604);
}

/* ------------------------- settings by hand --------------------------- */

static void test_set_by_hand(void)
{
    reset();
    bool base = true;
    CHECK_I(fronius_storage_set(FRONIUS_REG_OUT, 50.0f, &base), ESP_ERR_INVALID_STATE);  /* no tick yet */
    fronius_storage_tick(T0);

    /* Nothing of ours in force: straight to the inverter, read back. */
    CHECK_I(fronius_storage_set(FRONIUS_REG_OUT, 50.0f, &base), ESP_OK);
    CHECK(!base);
    CHECK_I(*R(0, P(F_OUTWRTE)), 5000);
    CHECK_I(fronius_storage_set(FRONIUS_REG_IN, 12.5f, &base), ESP_OK);
    CHECK_I(*R(0, P(F_INWRTE)), 1250);
    CHECK_I(fronius_storage_set(FRONIUS_REG_RESERVE, 10.0f, NULL), ESP_OK);
    CHECK_I(*R(0, P(F_MINRSVPCT)), 1000);
    CHECK_I(fronius_storage_set(FRONIUS_REG_CTL, 1.0f, NULL), ESP_OK);
    CHECK_I(*R(0, P(F_STORCTL_MOD)), 1);
    CHECK_I(fronius_storage_set(FRONIUS_REG_GRID, 0.0f, NULL), ESP_OK);
    CHECK_I(*R(0, P(F_CHAGRISET)), 0);
    CHECK(!fronius_storage_owed());
    CHECK_F(st().out_rte_pct, 50.0, 1e-3);

    /* Out of range: refused before anything is sent. */
    int n0 = f_nw;
    CHECK_I(fronius_storage_set(FRONIUS_REG_OUT, -10.0f, NULL), ESP_ERR_INVALID_ARG);   /* that is forcing */
    CHECK_I(fronius_storage_set(FRONIUS_REG_OUT, 100.5f, NULL), ESP_ERR_INVALID_ARG);
    CHECK_I(fronius_storage_set(FRONIUS_REG_CTL, 4.0f, NULL), ESP_ERR_INVALID_ARG);
    CHECK_I(fronius_storage_set(FRONIUS_REG_CTL, 1.5f, NULL), ESP_ERR_INVALID_ARG);
    CHECK_I(fronius_storage_set(FRONIUS_REG_GRID, 2.0f, NULL), ESP_ERR_INVALID_ARG);
    CHECK_I(fronius_storage_set(FRONIUS_REG_RESERVE, NAN, NULL), ESP_ERR_INVALID_ARG);
    CHECK_I(fronius_storage_set((fronius_reg_t)9, 1.0f, NULL), ESP_ERR_INVALID_ARG);
    CHECK_I(f_nw, n0);

    /* An ignored write is an error, not a success. */
    f_ignore_reg = P(F_INWRTE);
    CHECK_I(fronius_storage_set(FRONIUS_REG_IN, 40.0f, NULL), ESP_FAIL);
    CHECK(strstr(st().err, "Nicht übernommen") != NULL);
    f_ignore_reg = 0;
}

/* While the block is in force, OutWRte and StorCtl_Mod are ours: a slider
 * changes the operator's BASE value, put back when the block ends. */
static void test_set_by_hand_during_a_block(void)
{
    reset();
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0);
    CHECK(st().blocked);
    CHECK(st().base_known);
    CHECK_I(st().base_out, 2604);

    bool base = false;
    int n0 = f_nw;
    CHECK_I(fronius_storage_set(FRONIUS_REG_OUT, 50.0f, &base), ESP_OK);
    CHECK(base);
    CHECK_I(f_nw, n0);                            /* the block stays in the inverter */
    CHECK_I(*R(0, P(F_OUTWRTE)), 0);
    CHECK_I(st().base_out, 5000);

    /* StorCtl_Mod: the block keeps bit1, the base's bit0 comes through at
     * the next tick. */
    CHECK_I(fronius_storage_set(FRONIUS_REG_CTL, 0.0f, &base), ESP_OK);
    CHECK(base);
    fronius_storage_tick(T0 + 10);
    CHECK(st().blocked);
    CHECK_I(*R(0, P(F_STORCTL_MOD)), 2);
    CHECK_I(*R(0, P(F_OUTWRTE)), 0);

    /* InWRte is not the block's: live, and the base follows. */
    CHECK_I(fronius_storage_set(FRONIUS_REG_IN, 30.0f, &base), ESP_OK);
    CHECK(!base);
    CHECK_I(*R(0, P(F_INWRTE)), 3000);

    /* Release: the new base values, not the ones from before the block. */
    fronius_storage_block_discharge(false, 0);
    fronius_storage_tick(T0 + 20);
    CHECK(!st().owed);
    CHECK_I(*R(0, P(F_OUTWRTE)), 5000);
    CHECK_I(*R(0, P(F_STORCTL_MOD)), 0);
    CHECK_I(*R(0, P(F_INWRTE)), 3000);

    /* ... and the base survives a restart of the display. */
    reset();
    f_ignore_reg = P(F_RVRTTMS);
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0);
    fronius_storage_set(FRONIUS_REG_OUT, 40.0f, NULL);
    restart();
    fronius_storage_tick(T0 + 100);               /* nothing requested: release */
    CHECK_I(*R(0, P(F_OUTWRTE)), 4000);

    /* Originals unknown (our 0 found after a reboot): no base to change. */
    reset();
    *R(0, P(F_OUTWRTE)) = 0;
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0);
    CHECK(!st().base_known);
    CHECK_I(fronius_storage_set(FRONIUS_REG_OUT, 40.0f, NULL), ESP_FAIL);
    CHECK(strstr(st().err, "Ursprungswerte unbekannt") != NULL);
}

/* --------------------------- upper charge cap --------------------------- */

static void test_charge_cap(void)
{
    reset();
    fronius_storage_set_charge_cap(80);
    CHECK(fronius_storage_owed());                /* the manager keeps ticking */
    fronius_storage_tick(T0);                     /* SoC 79.2 %: below the cap */
    CHECK_I(f_nw, 0);
    CHECK(!st().cap_on);
    CHECK_I(st().cap_pct, 80);

    *R(0, P(F_CHASTATE)) = 8000;                  /* 80 %: charging held */
    fronius_storage_tick(T0 + 30);
    CHECK(st().cap_on);
    CHECK(!st().blocked);
    CHECK_I(*R(0, P(F_INWRTE)), 0);
    CHECK_I(*R(0, P(F_OUTWRTE)), 2604);           /* discharging as the operator had it */
    CHECK_I(*R(0, P(F_STORCTL_MOD)), 3);
    CHECK_I(*R(0, P(F_RVRTTMS)), FRONIUS_STORAGE_RVRT_DEF_S);   /* never "no revert" */

    /* Hysteresis: 79 % stays held, below 78 % it is released. */
    *R(0, P(F_CHASTATE)) = 7900;
    int n0 = f_nw;
    fronius_storage_tick(T0 + 60);
    CHECK(st().cap_on);
    CHECK_I(f_nw, n0);
    *R(0, P(F_CHASTATE)) = 7790;
    fronius_storage_tick(T0 + 90);
    CHECK(!st().cap_on);
    CHECK(!st().owed);
    CHECK_I(*R(0, P(F_INWRTE)), 2604);
    CHECK_I(*R(0, P(F_RVRTTMS)), 65535);

    /* Cap and the manager's block together: both rates held; the block
     * ends, the cap stays. */
    *R(0, P(F_CHASTATE)) = 8500;
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0 + 120);
    CHECK(st().blocked && st().cap_on);
    CHECK_I(*R(0, P(F_OUTWRTE)), 0);
    CHECK_I(*R(0, P(F_INWRTE)), 0);
    fronius_storage_block_discharge(false, 0);
    fronius_storage_tick(T0 + 130);
    CHECK(!st().blocked && st().cap_on);
    CHECK_I(*R(0, P(F_OUTWRTE)), 2604);
    CHECK_I(*R(0, P(F_INWRTE)), 0);

    /* The cap is general: a forced charge above it is over at once ... */
    fronius_storage_force(FRONIUS_FORCE_CHARGE, 2000, 30, 95, T0 + 140);
    fronius_storage_tick(T0 + 140);
    CHECK(!st().forcing && st().cap_on);
    CHECK(strcmp(st().force_end, "Ladegrenze erreicht") == 0);
    CHECK_I(*R(0, P(F_INWRTE)), 0);

    /* ... and one from below runs only up to it. */
    fronius_storage_set_charge_cap(90);
    *R(0, P(F_CHASTATE)) = 8500;
    fronius_storage_tick(T0 + 145);               /* 85 %: under 90 - hyst */
    CHECK(!st().cap_on);
    fronius_storage_force(FRONIUS_FORCE_CHARGE, 2000, 30, 95, T0 + 146);
    fronius_storage_tick(T0 + 146);
    CHECK(st().forcing && !st().cap_on);
    CHECK(*R(0, P(F_INWRTE)) > 2000);
    *R(0, P(F_CHASTATE)) = 9000;
    fronius_storage_tick(T0 + 200);               /* next read */
    CHECK(!st().forcing);
    CHECK(strcmp(st().force_end, "Ladegrenze erreicht") == 0);
    CHECK(st().cap_on);                           /* held at the cap */
    CHECK_I(*R(0, P(F_INWRTE)), 0);
    fronius_storage_set_charge_cap(80);

    /* Cap off: everything back, nothing owed. */
    fronius_storage_set_charge_cap(0);
    fronius_storage_tick(T0 + 210);
    CHECK(!st().cap_on);
    CHECK(!st().owed);
    CHECK(!fronius_storage_owed());
    CHECK_I(*R(0, P(F_INWRTE)), 2604);
    CHECK_I(*R(0, P(F_OUTWRTE)), 2604);
    CHECK_I(*R(0, P(F_STORCTL_MOD)), 3);

    /* 100 % is off as well. */
    fronius_storage_set_charge_cap(100);
    CHECK_I(st().cap_pct, 0);
}

/* The operator's lock next to the manager's block: either blocks, neither
 * lifts the other's. */
static void test_lock_by_hand(void)
{
    reset();
    f_ignore_reg = P(F_RVRTTMS);                  /* like the real device */
    fronius_storage_lock_discharge(true);
    CHECK(fronius_storage_owed());
    fronius_storage_tick(T0);
    CHECK(st().blocked && st().lock_req);
    CHECK_I(*R(0, P(F_OUTWRTE)), 0);

    /* the manager blocks and lets go again: the lock stays */
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0 + 10);
    fronius_storage_block_discharge(false, 0);
    fronius_storage_tick(T0 + 20);
    CHECK(st().blocked);
    CHECK_I(*R(0, P(F_OUTWRTE)), 0);

    /* the lock goes, the manager blocks: still blocked */
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_lock_discharge(false);
    fronius_storage_tick(T0 + 30);
    CHECK(st().blocked && !st().lock_req);

    /* both gone: everything back */
    fronius_storage_block_discharge(false, 0);
    fronius_storage_tick(T0 + 40);
    CHECK(!st().blocked && !st().owed);
    CHECK_I(*R(0, P(F_OUTWRTE)), 2604);
}

/* A1: a forced DISCHARGE lives on the measured state of charge. Model 124
 * answers completely in every case here -- only ChaState is missing. */
static void test_force_discharge_needs_soc(void)
{
    /* missing before the start: refused, nothing written, nothing owed */
    static const uint16_t bad[] = { 0xFFFF /* not implemented */, 10100 /* 101 % */ };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        reset();
        *R(0, P(F_CHASTATE)) = bad[i];
        fronius_storage_force(FRONIUS_FORCE_DISCHARGE, 3000, 60, 20, T0);
        fronius_storage_tick(T0);
        fronius_storage_status_t s = st();
        CHECK(s.ok);                                  /* the model itself was read */
        CHECK(!s.soc_valid);
        CHECK_I(f_nw, 0);
        CHECK(!s.forcing && !s.owed);
        CHECK_I(s.force, FRONIUS_FORCE_OFF);
        CHECK(strcmp(s.force_end, "Ladestand nicht messbar: nicht gestartet") == 0);
        CHECK(!fronius_storage_owed());
        /* ... and it does not start by itself when the value comes back */
        *R(0, P(F_CHASTATE)) = 7920;
        for (int64_t t = T0 + 10; t < T0 + 120; t += 10) fronius_storage_tick(t);
        CHECK_I(f_nw, 0);
        CHECK(st().soc_valid);
    }

    /* the scale factor missing is the same as the value missing */
    reset();
    *R(0, P(F_CHASTATE_SF)) = 0x8000;
    fronius_storage_force(FRONIUS_FORCE_DISCHARGE, 3000, 60, 20, T0);
    fronius_storage_tick(T0);
    CHECK_I(f_nw, 0);
    CHECK(!st().forcing);

    /* a measured 0 % IS a value: at the floor of 0 % the order is over, not refused */
    reset();
    *R(0, P(F_CHASTATE)) = 0;
    fronius_storage_force(FRONIUS_FORCE_DISCHARGE, 3000, 60, 0, T0);
    fronius_storage_tick(T0);
    CHECK(st().soc_valid);
    CHECK_I(f_nw, 0);
    CHECK(strcmp(st().force_end, "Ziel-SoC erreicht") == 0);

    /* charging and the block do not depend on it */
    reset();
    *R(0, P(F_CHASTATE)) = 0xFFFF;
    fronius_storage_force(FRONIUS_FORCE_CHARGE, 2000, 60, 90, T0);
    fronius_storage_tick(T0);
    CHECK(st().forcing);
    reset();
    *R(0, P(F_CHASTATE)) = 0xFFFF;
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0);
    CHECK(st().blocked);
}

/* A1: the SoC goes missing AFTER a successful start. dev_timer = the inverter
 * has a working revert timer; without one nothing but our release ends it. */
static void soc_lost_while_discharging(bool dev_timer)
{
    reset();
    if (!dev_timer) f_ignore_reg = P(F_RVRTTMS);
    fronius_storage_force(FRONIUS_FORCE_DISCHARGE, 3000, 600, 20, T0);
    fronius_storage_tick(T0);
    CHECK(st().forcing && st().soc_valid);
    CHECK_I(st().no_revert, !dev_timer);
    fronius_storage_tick(T0 + 30);
    CHECK(st().forcing && !st().force_soc_lost);

    /* lost: the order is held, and nothing at all is written meanwhile --
     * no refresh of the revert time, no reapply */
    int n0 = f_nw;
    *R(0, P(F_CHASTATE)) = 0xFFFF;
    fronius_storage_tick(T0 + 40);                /* between two reads: not seen yet */
    fronius_storage_tick(T0 + 50);
    for (int64_t t = T0 + 60; t < T0 + 30 + FS_SOC_GRACE_S; t += 10) {
        fronius_storage_tick(t);
        fronius_storage_status_t s = st();
        CHECK(s.ok && !s.soc_valid);
        CHECK_I(s.force, FRONIUS_FORCE_DISCHARGE);
        CHECK(s.force_soc_lost);
        CHECK(s.force_soc_until == T0 + 30 + FS_SOC_GRACE_S);
        CHECK(strstr(s.force_note, "Ladestand nicht messbar") != NULL);
    }
    CHECK_I(f_nw, n0);

    /* the grace period is over (checked with every tick, not only with the
     * 30-s read): the order ends and the originals go back, verified */
    fronius_storage_tick(T0 + 30 + FS_SOC_GRACE_S);
    fronius_storage_status_t s = st();
    CHECK_I(s.force, FRONIUS_FORCE_OFF);
    CHECK(strcmp(s.force_end, "Ladestand nicht messbar: Entladung beendet") == 0);
    CHECK(!s.forcing && !s.force_soc_lost && s.force_note[0] == 0);
    CHECK(!s.owed && !s.restore_needed && s.restore_confirmed);
    CHECK_I(*R(0, P(F_OUTWRTE)), 2604);
    CHECK_I(*R(0, P(F_INWRTE)), 2604);
    CHECK_I(*R(0, P(F_STORCTL_MOD)), 3);
    CHECK(!fronius_storage_owed());

    /* a value that comes back in time: the discharge goes on, the count
     * starts anew at the next loss */
    reset();
    if (!dev_timer) f_ignore_reg = P(F_RVRTTMS);
    fronius_storage_force(FRONIUS_FORCE_DISCHARGE, 3000, 600, 20, T0);
    fronius_storage_tick(T0);
    *R(0, P(F_CHASTATE)) = 0xFFFF;
    for (int64_t t = T0 + 10; t <= T0 + 100; t += 10) fronius_storage_tick(t);
    CHECK(st().force_soc_lost);
    *R(0, P(F_CHASTATE)) = 6000;
    fronius_storage_tick(T0 + 110);
    CHECK(st().forcing && !st().force_soc_lost && st().force_note[0] == 0);
    *R(0, P(F_CHASTATE)) = 0xFFFF;
    for (int64_t t = T0 + 120; t < T0 + 110 + FS_SOC_GRACE_S; t += 10) fronius_storage_tick(t);
    CHECK_I(st().force, FRONIUS_FORCE_DISCHARGE);
    fronius_storage_tick(T0 + 110 + FS_SOC_GRACE_S);
    CHECK_I(st().force, FRONIUS_FORCE_OFF);
    CHECK(!st().owed);

    /* the restore itself fails: it stays due and shown until one is confirmed */
    reset();
    if (!dev_timer) f_ignore_reg = P(F_RVRTTMS);
    fronius_storage_force(FRONIUS_FORCE_DISCHARGE, 3000, 600, 20, T0);
    fronius_storage_tick(T0);
    *R(0, P(F_CHASTATE)) = 0xFFFF;
    f_exc_reg = P(F_INWRTE);                      /* the first write of the restore */
    for (int64_t t = T0 + 10; t <= T0 + FS_SOC_GRACE_S + 60; t += 10) fronius_storage_tick(t);
    s = st();
    CHECK_I(s.force, FRONIUS_FORCE_OFF);
    CHECK(s.owed && s.restore_needed && s.restore_failed && !s.restore_confirmed);
    CHECK(fronius_storage_owed());
    f_exc_reg = 0;
    for (int64_t t = T0 + FS_SOC_GRACE_S + 70; t <= T0 + FS_SOC_GRACE_S + 100; t += 10) fronius_storage_tick(t);
    s = st();
    CHECK(!s.owed && !s.restore_needed && s.restore_confirmed);
    CHECK_I(*R(0, P(F_OUTWRTE)), 2604);

    /* no answer at all counts the same: the order ends after the grace
     * period, the restore is owed and goes out when the inverter is back */
    reset();
    if (!dev_timer) f_ignore_reg = P(F_RVRTTMS);
    fronius_storage_force(FRONIUS_FORCE_DISCHARGE, 3000, 600, 20, T0);
    fronius_storage_tick(T0);
    CHECK(st().forcing);
    f_dead = true;
    n0 = f_nw;
    for (int64_t t = T0 + 10; t <= T0 + FS_SOC_GRACE_S + 30; t += 10) fronius_storage_tick(t);
    s = st();
    CHECK_I(s.force, FRONIUS_FORCE_OFF);
    CHECK(strcmp(s.force_end, "Ladestand nicht messbar: Entladung beendet") == 0);
    CHECK(s.owed && s.restore_needed && s.restore_failed);
    CHECK_I(f_nw, n0);
    f_dead = false;
    for (int64_t t = T0 + FS_SOC_GRACE_S + 40; t <= T0 + FS_SOC_GRACE_S + 70; t += 10) fronius_storage_tick(t);
    CHECK(!st().owed && st().restore_confirmed);
    CHECK_I(*R(0, P(F_OUTWRTE)), 2604);
    CHECK_I(*R(0, P(F_INWRTE)), 2604);
}

static void test_force_discharge_loses_soc(void)
{
    soc_lost_while_discharging(true);
    soc_lost_while_discharging(false);

    /* with a device timer: a drifted register during the hold is NOT written
     * again either (that would be continuing without a measurement) */
    reset();
    fronius_storage_force(FRONIUS_FORCE_DISCHARGE, 3000, 600, 20, T0);
    fronius_storage_tick(T0);
    *R(0, P(F_CHASTATE)) = 0xFFFF;
    *R(0, P(F_OUTWRTE)) = 2604;
    int n0 = f_nw;
    fronius_storage_tick(T0 + 30);
    CHECK_I(f_nw, n0);
    CHECK(!st().forcing && st().force_soc_lost);

    /* a new order during the hold is a new start: refused without a SoC */
    uint32_t seq = 0;
    CHECK_I(fronius_storage_force_start(FRONIUS_FORCE_DISCHARGE, 2000, 60, 10, T0 + 40,
                                        FRONIUS_SRC_WEB, &seq), ESP_OK);
    fronius_storage_tick(T0 + 40);
    CHECK_I(st().force, FRONIUS_FORCE_OFF);
    CHECK_I(st().force_end_seq, seq);
    CHECK(strcmp(st().force_end, "Ladestand nicht messbar: nicht gestartet") == 0);
    CHECK(!st().owed);                             /* and the first one's settings are back */
    CHECK_I(*R(0, P(F_INWRTE)), 2604);
}

/* A4: "has no revert timer" belongs to the inverter it was seen on. */
static void no_revert_other_device(bool with_restart)
{
    /* A ignores RvrtTms */
    reset();
    f_ignore_reg = P(F_RVRTTMS);
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0);
    CHECK(st().blocked && st().no_revert);
    /* A completely released */
    fronius_storage_block_discharge(false, 0);
    fronius_storage_tick(T0 + 10);
    CHECK(!st().owed && !fronius_storage_owed());

    /* B set up instead of A (another address), with a working timer */
    f_ignore_reg = 0;
    f_dev[1].ip = "192.168.177.34"; f_map_real(1);
    f_nlist = 0;
    add_dev("192.168.177.34", MB_MFR_FRONIUS, MB_ROLE_INVERTER, true);
    if (with_restart) {
        restart();
        fronius_storage_owed();                    /* loads the record, as em_mgr_start does */
        CHECK(!s_no_revert);                       /* nothing leaks before a device is known */
    }
    int n0 = f_nw;
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0 + 40);
    fronius_storage_status_t s = st();
    CHECK(s.blocked);
    CHECK(!strcmp(s.ip, "192.168.177.34"));
    CHECK(!s.no_revert);                           /* found out anew: B has one */
    CHECK_I(f_wdev[n0], 1);
    CHECK_I(f_wreg[n0], P(F_RVRTTMS));             /* the timer first, as for any block */
    CHECK_I(f_wval[n0], 1800);
    CHECK_I(*R(1, P(F_RVRTTMS)), 1800);
    /* ... and it is refreshed on B */
    n0 = f_nw;
    for (int64_t t = T0 + 50; t <= T0 + 40 + 700; t += 10) fronius_storage_tick(t);
    CHECK(f_nw > n0);
    CHECK(st().blocked && !st().no_revert);

    /* back to A (B released first): A is still known as it was */
    fronius_storage_block_discharge(false, 0);
    fronius_storage_tick(T0 + 800);
    CHECK(!st().owed);
    f_ignore_reg = P(F_RVRTTMS);
    f_nlist = 0;
    add_dev("192.168.177.33", MB_MFR_FRONIUS, MB_ROLE_INVERTER, true);
    if (with_restart) restart();
    n0 = f_nw;
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0 + 830);
    CHECK(st().blocked && st().no_revert);
    CHECK(!strcmp(st().ip, "192.168.177.33"));
    CHECK(f_wreg[n0] != P(F_RVRTTMS));             /* known: no write that is ignored anyway */
}

static void set_sn(int dev, const char *sn)
{
    for (int i = 0; i < 16; i++) {
        uint8_t hi = (uint8_t)sn[0], lo = hi ? (uint8_t)sn[1] : 0;
        *R(dev, 40004 + 48 + i) = (uint16_t)((hi << 8) | lo);
        sn += hi ? (lo ? 2 : 1) : 0;
    }
}

static void test_no_revert_is_per_device(void)
{
    no_revert_other_device(false);
    no_revert_other_device(true);

    /* the serial number is read with the model walk */
    reset();
    set_sn(0, "29301234");
    fronius_storage_tick(T0);
    CHECK(!strcmp(s_dev.sn, "29301234"));

    /* another inverter at the SAME address (hardware swapped): told apart by
     * its serial number, with and without a restart in between */
    for (int rs = 0; rs < 2; rs++) {
        reset();
        set_sn(0, "29301234");
        f_ignore_reg = P(F_RVRTTMS);
        fronius_storage_block_discharge(true, 1800);
        fronius_storage_tick(T0);
        CHECK(st().blocked && st().no_revert);
        fronius_storage_block_discharge(false, 0);
        fronius_storage_tick(T0 + 10);
        CHECK(!st().owed);
        /* the swap: the connection drops, another device answers */
        f_dead = true;
        fronius_storage_tick(T0 + 40);
        f_dead = false;
        f_ignore_reg = 0;
        f_map_real(0);
        set_sn(0, "31415926");
        if (rs) restart();
        int n0 = f_nw;
        fronius_storage_block_discharge(true, 1800);
        fronius_storage_tick(T0 + 70);
        CHECK(st().blocked && !st().no_revert);
        CHECK_I(f_wreg[n0], P(F_RVRTTMS));
        CHECK_I(*R(0, P(F_RVRTTMS)), 1800);
    }

    /* an open intervention across a restart: the property is known again for
     * the same device once it has been identified, and the restore works */
    reset();
    set_sn(0, "29301234");
    f_ignore_reg = P(F_RVRTTMS);
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0);
    CHECK(st().blocked && st().no_revert);
    restart();
    CHECK(fronius_storage_owed());
    CHECK(!s_no_revert);                           /* not before the device is identified */
    fronius_storage_tick(T0 + 100);
    CHECK(!st().owed && st().restore_confirmed);
    CHECK(st().no_revert);
    CHECK_I(*R(0, P(F_OUTWRTE)), 2604);

    /* a record of the firmware before the binding: no_revert set, bound to
     * nothing -- not taken over, found out again */
    reset();
    f_ignore_reg = P(F_RVRTTMS);
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0);
    fronius_storage_block_discharge(false, 0);
    fronius_storage_tick(T0 + 10);
    fs_rec_t r;
    CHECK_I(nvs_store_get_fs_state(&r, sizeof(r)), ESP_OK);
    CHECK_I(r.no_revert, 1);
    CHECK_I(r.nr_valid, 1);
    CHECK(!strcmp(r.nr_ip, "192.168.177.33"));
    nvs_store_set_fs_state(&r, offsetof(fs_rec_t, nr_ip));   /* the old length */
    restart();
    f_ignore_reg = 0;                              /* this device has a timer */
    int n0 = f_nw;
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0 + 40);
    CHECK(st().blocked && !st().no_revert);
    CHECK_I(f_wreg[n0], P(F_RVRTTMS));
}

/* A4: two Fronius carry model 124, only one has a battery behind it. */
static void test_second_fronius_without_battery(void)
{
    /* the first in the list has the model but no state of charge */
    reset();
    f_nlist = 0;
    f_dev[1].ip = "192.168.177.34"; f_map_real(1);
    *R(1, P(F_CHASTATE)) = 0xFFFF;
    add_dev("192.168.177.34", MB_MFR_FRONIUS, MB_ROLE_INVERTER, true);
    add_dev("192.168.177.33", MB_MFR_FRONIUS, MB_ROLE_INVERTER, true);
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0);
    CHECK(st().blocked);
    CHECK(!strcmp(st().ip, "192.168.177.33"));
    CHECK_F(st().soc_pct, 79.2, 1e-3);
    for (int i = 0; i < f_nw; i++) CHECK_I(f_wdev[i], 0);   /* nothing went to the other one */
    CHECK_I(*R(1, P(F_OUTWRTE)), 2604);
    CHECK_I(f_opens, f_closes);

    /* the one with the battery first: taken at once, the other never opened */
    reset();
    f_dev[1].ip = "192.168.177.34"; f_map_real(1);
    *R(1, P(F_CHASTATE)) = 0xFFFF;
    add_dev("192.168.177.34", MB_MFR_FRONIUS, MB_ROLE_INVERTER, true);
    fronius_storage_tick(T0);
    CHECK(!strcmp(st().ip, "192.168.177.33"));
    CHECK_I(f_opens_dev[1], 0);

    /* none delivers a SoC: the first model match, as before -- and looked
     * for again later, when the battery shows up on the other one */
    reset();
    f_nlist = 0;
    f_dev[1].ip = "192.168.177.34"; f_map_real(1);
    *R(0, P(F_CHASTATE)) = 0xFFFF;
    *R(1, P(F_CHASTATE)) = 0xFFFF;
    add_dev("192.168.177.34", MB_MFR_FRONIUS, MB_ROLE_INVERTER, true);
    add_dev("192.168.177.33", MB_MFR_FRONIUS, MB_ROLE_INVERTER, true);
    fronius_storage_tick(T0);
    CHECK(st().ok && !st().soc_valid);
    CHECK(!strcmp(st().ip, "192.168.177.34"));
    CHECK_I(f_opens, f_closes);
    *R(0, P(F_CHASTATE)) = 7920;
    for (int64_t t = T0 + 10; t <= T0 + FS_RESCAN_S + 90; t += 10) fronius_storage_tick(t);
    CHECK(!strcmp(st().ip, "192.168.177.33"));
    CHECK(st().soc_valid);
    CHECK_I(f_nw, 0);
    CHECK_I(f_opens, f_closes);

    /* a single Fronius without a SoC stays the device (one connection, no
     * second look), and is not walked again every ten minutes */
    reset();
    *R(0, P(F_CHASTATE)) = 0xFFFF;
    fronius_storage_tick(T0);
    CHECK(st().ok);
    CHECK_I(f_opens, 1);
    int rq = 0;
    for (int64_t t = T0 + 30; t <= T0 + 2 * FS_RESCAN_S; t += 30) {
        rq = f_requests;
        fronius_storage_tick(t);
        CHECK_I(f_requests, rq + 1);
    }

    /* while a setting of ours sits in the device it is never switched */
    reset();
    f_nlist = 0;
    f_dev[1].ip = "192.168.177.34"; f_map_real(1);
    *R(0, P(F_CHASTATE)) = 0xFFFF;
    *R(1, P(F_CHASTATE)) = 0xFFFF;
    add_dev("192.168.177.34", MB_MFR_FRONIUS, MB_ROLE_INVERTER, true);
    add_dev("192.168.177.33", MB_MFR_FRONIUS, MB_ROLE_INVERTER, true);
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0);
    CHECK(st().blocked && !strcmp(st().ip, "192.168.177.34"));
    *R(0, P(F_CHASTATE)) = 7920;
    for (int64_t t = T0 + 10; t <= T0 + FS_RESCAN_S + 90; t += 10) fronius_storage_tick(t);
    CHECK(st().blocked && !strcmp(st().ip, "192.168.177.34"));
    for (int i = 0; i < f_nw; i++) CHECK_I(f_wdev[i], 1);
}

/* ------- F07: the originals on record belong to ONE inverter ---------- */

#define SN_A "29301234"
#define SN_B "31415926"

static fs_rec_t rec(void)
{
    fs_rec_t r;
    memset(&r, 0, sizeof(r));
    CHECK_I(nvs_store_get_fs_state(&r, sizeof(r)), ESP_OK);
    return r;
}

/* B's own settings, unlike A's: no limits, discharge 50 %, a timer of 900 s */
static void map_b(void)
{
    f_map_real(0);
    set_sn(0, SN_B);
    *R(0, P(F_OUTWRTE)) = 5000; *R(0, P(F_STORCTL_MOD)) = 0; *R(0, P(F_RVRTTMS)) = 900;
}

/* A gets a block -- its originals go on record with its serial number --,
 * the display restarts, and B answers at the same IP, port and unit. */
static void block_a_restart_b(bool block_wanted)
{
    reset();
    set_sn(0, SN_A);
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0);
    CHECK(st().blocked);
    fs_rec_t r = rec();
    CHECK(r.owned && !strcmp(r.own_sn, SN_A));
    CHECK_I(r.out, 2604);
    restart();
    map_b();
    if (block_wanted) fronius_storage_block_discharge(true, 1800);
}

static void test_swap_nothing_to_newcomer(void)
{
    for (int want = 0; want < 2; want++) {
        block_a_restart_b(want);
        CHECK(fronius_storage_owed());
        int n0 = f_nw;
        fronius_storage_tick(T0 + 100);
        fronius_storage_status_t s = st();
        CHECK_I(f_nw - n0, 0);                     /* neither A's originals nor a block */
        CHECK(s.dev_swapped);
        CHECK_I(s.ident, FRONIUS_IDENT_OTHER);
        CHECK(s.owed && s.restore_needed && s.dev_pending);
        CHECK(!s.restore_failed && !s.restore_confirmed);
        CHECK_I(s.restore_tries, 0);               /* no attempt was made */
        CHECK(!strcmp(s.restore_sn, SN_A));
        CHECK(!strcmp(s.dev_sn, SN_B));
        CHECK(s.can_discard && s.can_adopt);
        CHECK(strstr(s.err, "Anderes Gerät") != NULL);
        CHECK(!s.blocked && !s.own_active);
        CHECK(s.ok);                               /* B may be read and shown */
        CHECK_I(s.port, 502); CHECK_I(s.unit, 1);  /* the address that is asked */
        CHECK_I(*R(0, P(F_OUTWRTE)), 5000);
        CHECK(!fronius_storage_rollback_safe());   /* older firmware would restore by address */

        /* no order and no hand setting reaches B while the decision is open */
        CHECK_I(fronius_storage_force_start(FRONIUS_FORCE_CHARGE, 3000, 60, 90, T0 + 101,
                                            FRONIUS_SRC_WEB, NULL), ESP_ERR_INVALID_STATE);
        CHECK_I(fronius_storage_set(FRONIUS_REG_RESERVE, 20.0f, NULL), ESP_FAIL);
        fronius_storage_lock_discharge(true);
        fronius_storage_set_charge_cap(50);
        for (int k = 1; k <= 5; k++) fronius_storage_tick(T0 + 100 + 30 * k);
        s = st();
        CHECK_I(f_nw - n0, 0);
        CHECK(s.owed && s.dev_swapped && s.restore_needed);
        CHECK_I(s.restore_tries, 0);
        CHECK_I(f_opens, f_closes);
        fs_rec_t r = rec();
        CHECK(r.owned && !strcmp(r.own_sn, SN_A));  /* still A's, as it was */
        CHECK_I(r.out, 2604);
    }

    /* the same without a restart: exchanged while the display ran on */
    reset();
    set_sn(0, SN_A);
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0);
    CHECK(st().blocked);
    map_b();
    int n0 = f_nw;
    fronius_storage_tick(T0 + 700);                /* the refresh of the timer is due */
    CHECK_I(f_nw - n0, 0);
    CHECK(st().dev_swapped && st().owed && !st().blocked);
}

static void test_swap_discard(void)
{
    block_a_restart_b(true);
    fronius_storage_tick(T0 + 100);
    CHECK(st().dev_swapped);
    int n0 = f_nw;
    CHECK_I(fronius_storage_restore_discard(), ESP_OK);
    CHECK_I(f_nw - n0, 0);                         /* the decision writes nothing */
    fronius_storage_status_t s = st();
    CHECK(!s.owed && !s.restore_needed && !s.dev_pending && !s.dev_swapped);
    CHECK(!s.can_discard && !s.can_adopt);
    CHECK_I(s.ident, FRONIUS_IDENT_NONE);
    CHECK(!rec().owned);
    CHECK(fronius_storage_rollback_safe());
    CHECK_I(fronius_storage_restore_discard(), ESP_ERR_INVALID_STATE);   /* nothing left */

    /* the block the manager still asks for now goes to B -- with B's own
     * originals and serial number on record -- and B gets them back */
    fronius_storage_tick(T0 + 101);
    CHECK(st().blocked);
    CHECK_I(*R(0, P(F_OUTWRTE)), 0);
    fs_rec_t r = rec();
    CHECK(r.owned && !strcmp(r.own_sn, SN_B));
    CHECK_I(r.out, 5000);
    fronius_storage_block_discharge(false, 0);
    fronius_storage_tick(T0 + 111);
    CHECK(st().restore_confirmed && !st().owed);
    CHECK_I(*R(0, P(F_OUTWRTE)), 5000);
    CHECK_I(*R(0, P(F_STORCTL_MOD)), 0);
    CHECK_I(*R(0, P(F_RVRTTMS)), 900);
}

static void test_swap_adopt(void)
{
    block_a_restart_b(false);
    CHECK_I(fronius_storage_restore_adopt(SN_B), ESP_ERR_INVALID_STATE);  /* nothing seen yet */
    fronius_storage_tick(T0 + 100);
    CHECK(st().can_adopt);
    int n0 = f_nw;
    CHECK_I(fronius_storage_restore_adopt(""), ESP_ERR_INVALID_ARG);
    CHECK_I(fronius_storage_restore_adopt(NULL), ESP_ERR_INVALID_ARG);
    CHECK_I(fronius_storage_restore_adopt(SN_A), ESP_ERR_INVALID_ARG);    /* not who answers */
    CHECK_I(fronius_storage_restore_adopt("27182818"), ESP_ERR_INVALID_ARG);
    CHECK(st().dev_swapped);
    CHECK_I(fronius_storage_restore_adopt(SN_B), ESP_OK);
    CHECK_I(f_nw - n0, 0);                         /* written by the next tick, not here */
    fronius_storage_status_t s = st();
    CHECK(!s.dev_swapped && !s.dev_pending && s.owed && s.restore_needed);
    CHECK_I(s.ident, FRONIUS_IDENT_SAME);
    fs_rec_t r = rec();
    CHECK(r.owned && !strcmp(r.own_sn, SN_B));
    CHECK_I(r.out, 2604);                          /* A's originals, now B's to get */

    fronius_storage_tick(T0 + 101);
    s = st();
    CHECK(s.restore_confirmed && !s.owed && !s.restore_failed);
    CHECK_I(*R(0, P(F_OUTWRTE)), 2604);
    CHECK_I(*R(0, P(F_STORCTL_MOD)), 3);
    CHECK_I(*R(0, P(F_RVRTTMS)), 900);             /* B keeps its own revert timer */
    for (int i = n0; i < f_nw && i < 256; i++)
        CHECK(!(f_wreg[i] == P(F_RVRTTMS) && f_wval[i] == 65535));
    CHECK(!rec().owned);

    /* adopted, and exchanged once more before the next tick: still nothing
     * goes to the third one */
    block_a_restart_b(false);
    fronius_storage_tick(T0 + 100);
    CHECK_I(fronius_storage_restore_adopt(SN_B), ESP_OK);
    f_map_real(0); set_sn(0, "27182818");
    n0 = f_nw;
    fronius_storage_tick(T0 + 101);
    CHECK_I(f_nw - n0, 0);
    s = st();
    CHECK(s.dev_swapped && s.owed && !strcmp(s.restore_sn, SN_B) && !strcmp(s.dev_sn, "27182818"));
}

/* A answers again at its address: the restore goes on by itself. */
static void test_swap_old_device_back(void)
{
    block_a_restart_b(false);
    fronius_storage_tick(T0 + 100);
    CHECK(st().dev_swapped);
    f_map_real(0); set_sn(0, SN_A);
    *R(0, P(F_OUTWRTE)) = 0;                       /* our block, still in A */
    fronius_storage_tick(T0 + 130);
    fronius_storage_status_t s = st();
    CHECK(!s.dev_swapped && s.restore_confirmed && !s.owed);
    CHECK_I(*R(0, P(F_OUTWRTE)), 2604);
}

/* Not readable: the serial number is refused, or the record has none (as
 * build 439 and older write it). The address decides, as before -- shown as
 * not verified. */
static void test_swap_unverified(void)
{
    for (int old = 0; old < 2; old++) {
        reset();
        set_sn(0, SN_A);
        fronius_storage_block_discharge(true, 1800);
        fronius_storage_tick(T0);
        CHECK(st().blocked);
        if (old) {
            fs_rec_t r = rec();
            CHECK_I(nvs_store_set_fs_state(&r, offsetof(fs_rec_t, own_sn)), ESP_OK);
        }
        restart();
        map_b();
        *R(0, P(F_OUTWRTE)) = 0;
        if (!old) f_exc_rd_reg = 40052;            /* the serial number is refused */
        f_ignore_reg = P(F_OUTWRTE);               /* the first attempt fails: look at the status */
        int n0 = f_nw;
        fronius_storage_tick(T0 + 100);
        fronius_storage_status_t s = st();
        CHECK(f_nw > n0);                          /* tried, by the address */
        CHECK(!s.dev_swapped);
        CHECK_I(s.ident, FRONIUS_IDENT_UNVERIFIED);
        CHECK(s.restore_failed && s.owed);
        CHECK(!strcmp(s.dev_sn, old ? SN_B : ""));
        CHECK(!strcmp(s.restore_sn, old ? "" : SN_A));
        f_ignore_reg = 0;
        fronius_storage_tick(T0 + 130);
        CHECK(st().restore_confirmed && !st().owed);
        CHECK_I(*R(0, P(F_OUTWRTE)), 2604);
    }
}

/* The old inverter is gone for good: after a few failed attempts the
 * operator may give the restore up. */
static void test_restore_discard_unreachable(void)
{
    reset();
    set_sn(0, SN_A);
    fronius_storage_block_discharge(true, 1800);
    fronius_storage_tick(T0);
    restart();
    f_dead = true;
    int n0 = f_nw;
    for (int k = 0; k < FRONIUS_RESTORE_DISCARD_TRIES; k++) {
        CHECK(!st().can_discard);
        CHECK_I(fronius_storage_restore_discard(), k ? ESP_ERR_INVALID_STATE : ESP_ERR_INVALID_STATE);
        fronius_storage_tick(T0 + 100 + 30 * k);
        CHECK_I(st().restore_tries, k + 1);
    }
    fronius_storage_status_t s = st();
    CHECK(s.can_discard && !s.can_adopt && !s.dev_swapped);
    CHECK(s.restore_failed && s.owed);
    fake_nvs_fail = true;                          /* not saved = nothing changed */
    CHECK_I(fronius_storage_restore_discard(), ESP_FAIL);
    CHECK(st().owed && rec().owned);
    fake_nvs_fail = false;
    CHECK_I(fronius_storage_restore_discard(), ESP_OK);
    CHECK(!st().owed && !st().restore_needed && !st().restore_failed);
    CHECK(!rec().owned);
    CHECK(!fronius_storage_owed());
    CHECK_I(f_nw - n0, 0);
}

/* ------- F14: confirmed means THIS order, read back in force ----------- */

static void test_force_confirmed_per_order(void)
{
    reset();
    uint32_t s1 = 0, s2 = 0, s3 = 0, s4 = 0;
    CHECK_I(fronius_storage_force_start(FRONIUS_FORCE_CHARGE, 3000, 60, 90, T0, FRONIUS_SRC_WEB, &s1), ESP_OK);
    fronius_storage_status_t s = st();
    CHECK(!s.forcing);
    CHECK_I(s.force_conf_seq, 0); CHECK_I(s.force_try_seq, 0);
    fronius_storage_tick(T0);
    s = st();
    CHECK(s.forcing);
    CHECK_I(s.force_conf_seq, s1); CHECK_I(s.force_conf, FRONIUS_FORCE_CHARGE);
    CHECK_I(s.force_conf_w, 3000); CHECK_I(s.force_try_seq, s1);

    /* a discharge is requested: until the device answered, the charge it
     * still holds must not pass for the discharge */
    CHECK_I(fronius_storage_force_start(FRONIUS_FORCE_DISCHARGE, 2000, 60, 20, T0 + 5, FRONIUS_SRC_WEB, &s2), ESP_OK);
    s = st();
    CHECK_I(s.force, FRONIUS_FORCE_DISCHARGE); CHECK_I(s.force_seq, s2);
    CHECK(!s.forcing);
    CHECK_I(s.force_conf_seq, s1); CHECK_I(s.force_conf, FRONIUS_FORCE_CHARGE);
    CHECK(s.force_try_seq != s2);                 /* not tried yet: neither confirmed nor refused */
    fronius_storage_tick(T0 + 5);
    s = st();
    CHECK(s.forcing);
    CHECK_I(s.force_conf_seq, s2); CHECK_I(s.force_conf, FRONIUS_FORCE_DISCHARGE);
    CHECK_I(s.force_conf_w, 2000);

    /* renewed with the same values: a new order, confirmed by the next read */
    int n0 = f_nw;
    CHECK_I(fronius_storage_force_start(FRONIUS_FORCE_DISCHARGE, 2000, 60, 20, T0 + 6, FRONIUS_SRC_WEB, &s3), ESP_OK);
    CHECK(!st().forcing);
    fronius_storage_tick(T0 + 6);
    CHECK(st().forcing);
    CHECK_I(st().force_conf_seq, s3);
    CHECK_I(f_nw - n0, 0);                         /* found in force, nothing to write */

    /* the next order is refused by the inverter */
    f_exc_reg = P(F_INWRTE);
    CHECK_I(fronius_storage_force_start(FRONIUS_FORCE_CHARGE, 3000, 60, 90, T0 + 7, FRONIUS_SRC_WEB, &s4), ESP_OK);
    fronius_storage_tick(T0 + 7);
    s = st();
    CHECK_I(s.force, FRONIUS_FORCE_CHARGE); CHECK_I(s.force_seq, s4);
    CHECK(!s.forcing);
    CHECK(s.force_conf_seq != s4);
    CHECK_I(s.force_try_seq, s4);                 /* tried: the error is this order's */
    CHECK(s.err[0] != '\0');
    /* a refusal by read-back (acknowledged, value kept) is the same */
    f_exc_reg = 0; f_ignore_reg = P(F_INWRTE);
    fronius_storage_tick(T0 + 40);
    s = st();
    CHECK(!s.forcing && s.force_try_seq == s4 && strstr(s.err, "Nicht übernommen") != NULL);
    /* accepted on a later attempt: confirmed */
    f_ignore_reg = 0;
    fronius_storage_tick(T0 + 80);
    s = st();
    CHECK(s.forcing);
    CHECK_I(s.force_conf_seq, s4); CHECK_I(s.force_conf, FRONIUS_FORCE_CHARGE);
    CHECK(s.err[0] == '\0');

    /* stopped: nothing is requested, nothing reads as confirmed */
    fronius_storage_force_stop("Test");
    CHECK(!st().forcing);
    fronius_storage_tick(T0 + 81);
    CHECK(!st().forcing);
    CHECK_I(st().force_conf_seq, 0);
}

int main(void)
{
    RUN(test_no_setting_without_saved_originals);
    RUN(test_frame_encode_decode);
    RUN(test_scaling);
    RUN(test_model_walk);
    RUN(test_status_read);
    RUN(test_no_write_without_request);
    RUN(test_block_on);
    RUN(test_refresh_timing);
    RUN(test_block_off_restores);
    RUN(test_ignored_write);
    RUN(test_no_revert_device);
    RUN(test_release_after_restart);
    RUN(test_write_exception);
    RUN(test_dead_connection);
    RUN(test_drift_reapplied);
    RUN(test_leftover_after_reboot);
    RUN(test_set_reserve);
    RUN(test_device_choice);
    RUN(test_force_charge);
    RUN(test_force_discharge);
    RUN(test_force_soc_end);
    RUN(test_force_over_block);
    RUN(test_force_restart_releases);
    RUN(test_force_old_record);
    RUN(test_force_args);
    RUN(test_force_ignored);
    RUN(test_set_by_hand);
    RUN(test_set_by_hand_during_a_block);
    RUN(test_charge_cap);
    RUN(test_lock_by_hand);
    RUN(test_replaced_device_gets_only_the_restore);
    RUN(test_replaced_device_restore_fails);
    RUN(test_restore_failure_shows_despite_good_read);
    RUN(test_marker_not_cleared);
    RUN(test_base_value_not_saved);
    RUN(test_force_order_numbers);
    RUN(test_force_discharge_needs_soc);
    RUN(test_force_discharge_loses_soc);
    RUN(test_no_revert_is_per_device);
    RUN(test_second_fronius_without_battery);
    RUN(test_swap_nothing_to_newcomer);
    RUN(test_swap_discard);
    RUN(test_swap_adopt);
    RUN(test_swap_old_device_back);
    RUN(test_swap_unverified);
    RUN(test_restore_discard_unreachable);
    RUN(test_force_confirmed_per_order);
    return t_report("fronius_storage");
}
