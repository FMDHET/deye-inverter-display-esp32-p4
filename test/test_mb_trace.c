#include "harness.h"

/* Modbus-TCP trace (mb_trace.c): ring, per-device stats, filter, JSON. */
#include <string.h>
#include "../main/mb_trace.c"

static mbt_rec_t rd(uint8_t dev, uint32_t up, uint16_t ms, uint8_t res)
{
    mbt_rec_t r = { .dev = dev, .kind = MBT_READ, .res = res, .up_ms = up, .dur_ms = ms,
                    .unit = 1, .fc = 4, .addr = 52, .count = 2, .tid = 7 };
    return r;
}

static void test_ring_and_gap(void)
{
    mbt_reset_all();
    mbt_rec_t a = rd(0, 1000, 40, MBT_OK), b = rd(0, 1800, 35, MBT_OK);
    mbt_record(&a); mbt_record(&b);
    CHECK_I(a.seq, 1); CHECK_I(b.seq, 2);
    CHECK_I(a.gap_ms, 0); CHECK_I(b.gap_ms, 800);
    mbt_rec_t out[4]; uint32_t lost = 9;
    CHECK_I(mbt_since(0, out, 4, &lost), 2);
    CHECK_I(lost, 0);
    CHECK_I(out[1].gap_ms, 800);
    CHECK_I(mbt_since(2, out, 4, &lost), 0);
}

static void test_overflow_reports_lost(void)
{
    mbt_reset_all();
    for (uint32_t i = 0; i < MBT_RING + 10; i++) { mbt_rec_t r = rd(1, 100 + i, 5, MBT_OK); mbt_record(&r); }
    mbt_rec_t out[4]; uint32_t lost = 0;
    int n = mbt_since(0, out, 4, &lost);
    CHECK_I(n, 4);
    CHECK_I(lost, 10);
    CHECK_I(out[0].seq, 11);
    CHECK_I(mbt_last_seq(), MBT_RING + 10);
}

static void test_stats(void)
{
    mbt_reset_all();
    mbt_rec_t r;
    r = rd(0, 1000, 40, MBT_OK);       mbt_record(&r);
    r = rd(0, 1800, 2001, MBT_TIMEOUT); mbt_record(&r);
    r = rd(0, 6800, 120, MBT_EXCEPTION); r.exc = 0x0B; mbt_record(&r);
    r = rd(0, 7600, 600, MBT_OK);      mbt_record(&r);
    mbt_rec_t c = { .dev = 0, .kind = MBT_CONNECT, .res = MBT_NO_SOCKET, .up_ms = 3900, .err = 23 };
    mbt_record(&c);
    mbt_stats_t s;
    CHECK(mbt_stats(0, true, false, 8000, &s));
    CHECK_I(s.req, 4); CHECK_I(s.ok, 2); CHECK_I(s.timeout, 1); CHECK_I(s.exc, 1);
    CHECK_I(s.slow, 1); CHECK_I(s.last_exc, 0x0B);
    CHECK_I(s.conn_fail, 1); CHECK_I(s.no_socket, 1);
    CHECK_I(s.fail_run_max, 2); CHECK_I(s.fail_run, 0);
    CHECK_I(s.lat_min, 40); CHECK_I(s.lat_max, 600);
    CHECK_I(s.hist[0], 1); CHECK_I(s.hist[2], 1); CHECK_I(s.hist[4], 1);   /* 40, exc 120, 600 */
    CHECK_I(s.gap_ok_max, 8200 - 1040);       /* good answer at 1040, next at 8200 */
    CHECK_I(s.gap_req_max, 5000);

    /* Window reset: window starts again, since-boot keeps counting. */
    CHECK(mbt_stats(0, true, true, 8000, &s));
    CHECK(mbt_stats(0, true, false, 8000, &s));
    CHECK_I(s.req, 0);
    CHECK(mbt_stats(0, false, false, 8000, &s));
    CHECK_I(s.req, 4);
    CHECK(!mbt_stats(8, true, false, 0, &s));
}

static void test_filter(void)
{
    mbt_rec_t ok = rd(0, 1, 30, MBT_OK), slow = rd(0, 1, 700, MBT_OK), to = rd(0, 1, 2000, MBT_TIMEOUT);
    mbt_rec_t con = { .dev = 0, .kind = MBT_CONNECT, .res = MBT_OK };
    CHECK(!mbt_wanted(&ok, MBT_LVL_OFF, 0xFF));
    CHECK(!mbt_wanted(&ok, MBT_LVL_ERRORS, 0xFF));
    CHECK(mbt_wanted(&slow, MBT_LVL_ERRORS, 0xFF));
    CHECK(mbt_wanted(&to, MBT_LVL_ERRORS, 0xFF));
    CHECK(mbt_wanted(&con, MBT_LVL_ERRORS, 0xFF));
    CHECK(mbt_wanted(&ok, MBT_LVL_ALL, 0x01));
    CHECK(!mbt_wanted(&ok, MBT_LVL_ALL, 0x02));       /* other device only */
    CHECK_I(mbt_level_parse("errors"), MBT_LVL_ERRORS);
    CHECK_I(mbt_level_parse("2"), MBT_LVL_ALL);
    CHECK_I(mbt_level_parse("loud"), -1);
    CHECK_I(mbt_mask_parse("0"), 0x01);
    CHECK_I(mbt_mask_parse("0,4"), 0x11);
    CHECK_I(mbt_mask_parse("*"), 0xFF);
    CHECK_I(mbt_mask_parse("8"), -1);
    CHECK_I(mbt_mask_parse("0,"), -1);
    CHECK_I(mbt_mask_parse("04"), -1);
    CHECK_I(mbt_mask_parse(""), -1);
}

static void test_json(void)
{
    mbt_rec_t r = rd(0, 1234, 2003, MBT_TIMEOUT);
    r.seq = 5; r.gap_ms = 801; r.err = 11;
    char b[512];
    int n = mbt_rec_json(&r, "Eltako", "192.168.176.50", b, sizeof(b));
    CHECK(n > 0);
    CHECK(strcmp(b, "{\"seq\":5,\"t\":null,\"up\":1234,\"dev\":0,\"name\":\"Eltako\","
                    "\"ip\":\"192.168.176.50\",\"ev\":\"read\",\"res\":\"timeout\",\"ms\":2003,"
                    "\"u\":1,\"fc\":4,\"a\":52,\"n\":2,\"tid\":7,\"gap\":801,\"err\":11}") == 0);
    r.res = MBT_EXCEPTION; r.exc = 0x0B; r.err = 0;
    mbt_rec_json(&r, NULL, NULL, b, sizeof(b));
    CHECK(strstr(b, "\"exc\":11,\"exc_txt\":\"gateway target failed to respond\"") != NULL);
    CHECK_I(mbt_rec_json(&r, "Eltako", NULL, b, 40), -1);       /* too small: refused */

    mbt_stats_t s = {0};
    s.start_up_ms = 0; s.last_ok_up = 0;
    n = mbt_stats_json(0, &s, 60000, "Eltako", "\"rssi\":-61", b, sizeof(b));
    CHECK(n > 0);
    CHECK(strstr(b, "\"win_s\":60") != NULL);
    CHECK(strstr(b, "\"gap_ok_max\":60000") != NULL);          /* still running */
    CHECK(strstr(b, ",\"rssi\":-61}") != NULL);
}

int main(void)
{
    RUN(test_ring_and_gap);
    RUN(test_overflow_reports_lost);
    RUN(test_stats);
    RUN(test_filter);
    RUN(test_json);
    return t_report("mb_trace");
}
