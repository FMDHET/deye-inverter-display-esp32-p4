/* The real fronius_storage.c for the cycle suite, against simulated
 * dataloggers in the world (the register map read from the real device, as
 * in test_fronius_storage.c). The socket layer sits behind the module's own
 * four I/O hooks; everything above it -- framing, the model walk, the
 * write/verify sequences, the NVS record -- runs unchanged.
 *
 * A datalogger answers only at ITS address: the IP that was opened and the
 * unit id in the frame. Every register write is logged with both. */
#include "cyc_pre.h"
#define FRONIUS_STORAGE_HOST_TEST
#include "fronius_storage.c"

static int     f_cur = -1;
static uint8_t f_out[2048];
static int     f_out_len, f_out_pos;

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
    (void)timeout_ms;
    if (f_cur >= 0 || port != 502) return -1;       /* one connection at a time */
    for (int i = 0; i < CYC_FR_DEVS; i++)
        if (W->fr[i].reachable && !strcmp(W->fr[i].ip, ip)) {
            f_cur = i; f_out_len = f_out_pos = 0;
            return i;
        }
    cyc_time_pass_ms(timeout_ms);                   /* nobody there */
    return -1;
}

static void f_close_h(int h, bool broken) { (void)broken; if (h == f_cur) f_cur = -1; }

static int f_recv(int h, uint8_t *b, int n)
{
    if (h != f_cur || f_out_len - f_out_pos < n) { cyc_time_pass_ms(FS_TIMEOUT_MS); return -1; }
    memcpy(b, f_out + f_out_pos, (size_t)n);
    f_out_pos += n;
    return 0;
}

static int f_send(int h, const uint8_t *b, int len)
{
    if (h != f_cur || len < 12) return -1;
    if (f_out_pos == f_out_len) f_out_len = f_out_pos = 0;
    uint16_t tid = (uint16_t)((b[0] << 8) | b[1]);
    uint8_t  unit = b[6], fc = b[7];
    uint16_t reg = (uint16_t)((b[8] << 8) | b[9]), n = (uint16_t)((b[10] << 8) | b[11]);
    if (unit != W->fr[h].unit) return 0;            /* another unit id: silence */
    cyc_time_pass_ms(30);
    if (reg < CYC_FR_BASE || reg + n > CYC_FR_BASE + CYC_FR_REGS || n == 0) { f_exc(fc, 2, tid, unit); return 0; }

    if (fc == 0x03) {
        uint8_t pdu[2 + 250], *o = pdu + 2;
        pdu[0] = 0x03; pdu[1] = (uint8_t)(2 * n);
        for (int i = 0; i < n; i++) put(&o, *cyc_fr_reg(h, reg + i));
        f_reply(pdu, 2 + 2 * n, tid, unit);
    } else if (fc == 0x10) {
        if (W->fr_lose_writes > 0) { W->fr_lose_writes--; return 0; }   /* never arrived */
        for (int i = 0; i < n; i++) {
            uint16_t v = (uint16_t)((b[13 + 2 * i] << 8) | b[14 + 2 * i]);
            if (W->fr_log_n < CYC_FR_LOG)
                W->fr_log[W->fr_log_n] = (cyc_fr_wr_t){ .dev = (uint8_t)h, .unit = unit, .reg = (uint16_t)(reg + i),
                                                        .val = v, .boot = W->boot_no };
            W->fr_log_n++;
            *cyc_fr_reg(h, reg + i) = v;
            cyc_fr_wr_boot++;
            if (W->fr_cut_after_write && cyc_fr_wr_boot == W->fr_cut_after_write) cyc_power_cut();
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

void cyc_fs_attach(void)
{
    (void)fs_restore_owed;       /* only the real socket layer asks it */
    s_io = &f_io;
}
