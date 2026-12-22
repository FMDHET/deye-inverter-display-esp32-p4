#include "harness.h"
#include "fakes.h"

/* The quarter-hour record is what the page draws as "what really happened".
 * A slot filed under the wrong time, a record that does not survive a
 * restart or a ring that loses its place after a wrap would quietly draw a
 * wrong past -- so flash is faked in RAM here, NOR rules included. */
#include "fake_side_flash.h"      /* the second record's area (em_side.c) */
#define EM_HIST_HOST_TEST
#include "em_hist.c"
#include "em_byd_order.h"

#define FLASH_MAX (64 * 1024)
static uint8_t f_flash[FLASH_MAX];
static eh_io_t s_ff_io;
static int     f_erases, f_reads;
static esp_err_t ff_read(size_t o, void *b, size_t l)
{
    if (o + l > s_ff_io.size) return ESP_ERR_INVALID_SIZE;
    f_reads++;
    memcpy(b, f_flash + o, l); return ESP_OK;
}
static esp_err_t ff_write(size_t o, const void *b, size_t l)
{
    if (o + l > s_ff_io.size) return ESP_ERR_INVALID_SIZE;
    const uint8_t *p = b;
    for (size_t i = 0; i < l; i++) f_flash[o + i] &= p[i];     /* NOR: bits only clear */
    return ESP_OK;
}
static esp_err_t ff_erase(size_t o, size_t l)
{
    if (o % EH_SECTOR || l % EH_SECTOR || o + l > s_ff_io.size) return ESP_ERR_INVALID_ARG;
    memset(f_flash + o, 0xFF, l); f_erases++; return ESP_OK;
}
static eh_io_t s_ff_io = { ff_read, ff_write, ff_erase, FLASH_MAX };

/* A blank flash of `size` bytes and a module that has never run. */
static void fresh(size_t size)
{
    memset(f_flash, 0xFF, sizeof(f_flash));
    s_ff_io.size = size;
    s_eh_io = &s_ff_io;
    f_erases = 0;
    s_cur = 0;
    s_pend_t = 0;
    em_hist_set_order(EH_SRC_UNKNOWN, EH_CONF_UNKNOWN);
    em_hist_set_byd_order(EH_BSRC_UNKNOWN, EH_CONF_UNKNOWN, EH_BKIND_NONE);
    side_fresh(4, 2);
    CHECK(em_hist_init() == ESP_OK);
}

/* A restart: RAM state gone (the running slot and the sample that waited for
 * its next tick), flash kept. */
static void reboot(void)
{
    s_cur = 0;
    s_pend_t = 0;
    CHECK(em_hist_init() == ESP_OK);
}

#define T0 1793487600LL          /* 2026-11-01 00:00 CET, a quarter hour */

static eh_sample_t smp(float soc, float grid, uint8_t act, bool acting)
{
    eh_sample_t s = { .deye_soc = soc, .byd_soc = 50.0f, .deye_bat_w = -1000.0f, .grid_w = grid,
                      .pv_w = 2000.0f, .house_w = 600.0f, .price_ct = 21.37f, .act = act,
                      .mode = 2, .acting = acting, .paused = false };
    return s;
}

/* Every 10 s through slot k with constant values. */
static void fill_slot(int k, float soc, float grid, uint8_t act, bool acting)
{
    for (int s = 0; s < 90; s++) {
        eh_sample_t x = smp(soc, grid, act, acting);
        em_hist_tick(T0 + (int64_t)k * 900 + s * 10, &x);
    }
}

static void test_a_slot_is_written_when_it_ends(void)
{
    fresh(FLASH_MAX);
    fill_slot(0, 40.0f, 500.0f, 2, true);
    CHECK_I(em_hist_count(NULL), 0);                 /* still running        */
    fill_slot(1, 45.0f, -200.0f, 0, false);
    CHECK_I(em_hist_count(NULL), 1);
    eh_slot_t h[3];
    CHECK_I(em_hist_range(T0, 3, h), 1);
    CHECK(h[0].valid);
    CHECK(!h[1].valid);                              /* slot 1 not closed yet */
    CHECK(!h[2].valid);
    CHECK_F(h[0].deye_soc, 40.0, 0.05);
    CHECK_F(h[0].grid_w, 500.0, 0.5);
    CHECK_F(h[0].price_ct, 21.37, 0.005);
    CHECK_I(h[0].act, 2);
    CHECK(h[0].flags & EH_F_ACTING);
    CHECK_I(h[0].mode, 2);
}

static void test_soc_is_the_last_value_powers_the_mean(void)
{
    fresh(FLASH_MAX);
    for (int s = 0; s < 90; s++) {
        eh_sample_t x = smp(30.0f + s * 0.1f, s < 45 ? 0.0f : 1000.0f, 1, false);
        em_hist_tick(T0 + s * 10, &x);
    }
    em_hist_tick(T0 + 900, NULL);                    /* the next slot begins */
    eh_slot_t h;
    CHECK_I(em_hist_range(T0, 1, &h), 1);
    CHECK_F(h.deye_soc, 38.9, 0.05);
    CHECK_F(h.grid_w, 500.0, 0.5);
    CHECK_I(h.act, 1);
    CHECK(!(h.flags & EH_F_ACTING));
}

static void test_majority_action_and_unknown_values(void)
{
    fresh(FLASH_MAX);
    for (int s = 0; s < 90; s++) {
        eh_sample_t x = smp(NAN, NAN, s < 30 ? 0 : 2, s >= 60);
        x.byd_soc = NAN;
        em_hist_tick(T0 + s * 10, &x);
    }
    em_hist_tick(T0 + 900, NULL);
    eh_slot_t h;
    CHECK_I(em_hist_range(T0, 1, &h), 1);
    CHECK_I(h.act, 2);                               /* 60 of 90 ticks       */
    CHECK(!(h.flags & EH_F_ACTING));                 /* 30 of 90: not most   */
    CHECK(isnan(h.deye_soc));
    CHECK(isnan(h.byd_soc));
    CHECK(isnan(h.grid_w));
    CHECK_F(h.house_w, 600.0, 0.5);
}

static void test_no_plan_is_none(void)
{
    fresh(FLASH_MAX);
    fill_slot(0, 50.0f, 0.0f, EH_ACT_NONE, false);
    em_hist_tick(T0 + 900, NULL);
    eh_slot_t h;
    CHECK_I(em_hist_range(T0, 1, &h), 1);
    CHECK_I(h.act, EH_ACT_NONE);
}

static void test_a_restart_keeps_the_past(void)
{
    fresh(FLASH_MAX);
    for (int k = 0; k < 10; k++) fill_slot(k, (float)k, 0.0f, 0, false);
    CHECK_I(em_hist_count(NULL), 9);
    reboot();
    CHECK_I(em_hist_count(NULL), 9);
    /* The display was off for slot 10 and part of 11. */
    for (int s = 30; s < 90; s++) { eh_sample_t x = smp(77.0f, 0, 0, false); em_hist_tick(T0 + 11 * 900 + s * 10, &x); }
    fill_slot(12, 12.0f, 0.0f, 0, false);
    eh_slot_t h[13];
    CHECK_I(em_hist_range(T0, 13, h), 10);
    for (int k = 0; k < 9; k++) CHECK_F(h[k].deye_soc, k, 0.05);
    CHECK(h[8].valid);
    CHECK(!h[9].valid);                              /* lost in the restart  */
    CHECK(!h[10].valid);                             /* display off          */
    CHECK_F(h[11].deye_soc, 77.0, 0.05);
    CHECK(!h[12].valid);
    int64_t oldest;
    em_hist_count(&oldest);
    CHECK_I(oldest, T0);
}

static void test_the_ring(void)
{
    /* Three sectors: 384 records. 1000 slots wrap it twice. */
    fresh(3 * EH_SECTOR);
    for (int k = 0; k < 1000; k++) fill_slot(k, (float)(k % 100), 0.0f, 0, false);
    int n = em_hist_count(NULL);
    CHECK(n >= 2 * EH_PER_SECTOR && n <= 3 * EH_PER_SECTOR);
    eh_slot_t h[96];
    CHECK_I(em_hist_range(T0 + 903LL * 900, 96, h), 96);      /* slots 903..998 */
    for (int i = 0; i < 96; i++) CHECK_F(h[i].deye_soc, (903 + i) % 100, 0.05);
    CHECK_I(em_hist_range(T0, 96, h), 0);                     /* long gone   */
    int64_t oldest;
    em_hist_count(&oldest);
    CHECK_I(oldest, T0 + (int64_t)(999 - n) * 900);
    /* After a restart the ring continues where it was. */
    reboot();
    CHECK_I(em_hist_count(NULL), n);
    fill_slot(1000, 1.0f, 0.0f, 0, false);
    fill_slot(1001, 2.0f, 0.0f, 0, false);
    /* 998 from before, 999 was running at the restart, 1000 is new. */
    CHECK_I(em_hist_range(T0 + 998LL * 900, 3, h), 2);
    CHECK_F(h[0].deye_soc, 98.0, 0.05);
    CHECK(!h[1].valid);
    CHECK_F(h[2].deye_soc, 1.0, 0.05);
}

static void test_a_torn_record_is_stepped_over(void)
{
    fresh(FLASH_MAX);
    for (int k = 0; k < 4; k++) fill_slot(k, 10.0f, 0.0f, 0, false);   /* 3 written */
    /* Power cut halfway through writing the fourth record. */
    memset(f_flash + 3 * EH_REC_SIZE, 0x00, EH_REC_SIZE / 2);
    reboot();
    CHECK_I(em_hist_count(NULL), 3);
    fill_slot(4, 44.0f, 0.0f, 0, false);
    fill_slot(5, 55.0f, 0.0f, 0, false);
    CHECK_I(em_hist_count(NULL), 4);
    eh_slot_t h[5];
    CHECK_I(em_hist_range(T0, 5, h), 4);
    CHECK_F(h[4].deye_soc, 44.0, 0.05);
    CHECK(!h[3].valid);
    reboot();
    CHECK_I(em_hist_count(NULL), 4);
}

static void test_without_flash(void)
{
    s_eh_io = NULL;
    s_eh_newest = -1;
    s_cur = 0;
    CHECK(em_hist_init() != ESP_OK);
    fill_slot(0, 10.0f, 0.0f, 0, false);
    fill_slot(1, 10.0f, 0.0f, 0, false);             /* the write fails quietly */
    eh_slot_t h[2];
    CHECK_I(em_hist_range(T0, 2, h), 0);
    CHECK(!h[0].valid);
}

static void test_range_rounds_and_clamps(void)
{
    fresh(FLASH_MAX);
    for (int k = 0; k < 5; k++) fill_slot(k, (float)k, 0.0f, 0, false);
    eh_slot_t h[2];
    CHECK_I(em_hist_range(T0 + 2 * 900 + 400, 2, h), 2);     /* rounds down to slot 2 */
    CHECK_F(h[0].deye_soc, 2.0, 0.05);
    CHECK_F(h[1].deye_soc, 3.0, 0.05);
    CHECK_I(em_hist_range(T0, 0, h), 0);
}

/* Finding 3.4 of the review: the read used to walk back from the newest
 * record and gave up after 2 x n + 128 of them -- one quarter hour from the
 * day before yesterday was in flash and never found. */
static void test_one_old_quarter_hour(void)
{
    fresh(FLASH_MAX);                                /* 16 sectors, 2048 records */
    for (int k = 0; k < 900; k++) fill_slot(k, (float)(k % 100), (float)k, 0, false);
    CHECK_I(em_hist_count(NULL), 899);
    eh_slot_t one;
    int k2 = 898 - 192;                              /* two days before the newest */
    f_reads = 0;
    CHECK_I(em_hist_range(T0 + (int64_t)k2 * 900, 1, &one), 1);
    CHECK(one.valid);
    CHECK_F(one.deye_soc, k2 % 100, 0.05);
    CHECK_F(one.grid_w, k2, 0.5);
    CHECK(f_reads <= 2);                             /* the sector it is in, no walk */
    /* A whole day one week back. */
    static eh_slot_t day[96];
    int k7 = 898 - 672 - 95;
    f_reads = 0;
    CHECK_I(em_hist_range(T0 + (int64_t)k7 * 900, 96, day), 96);
    for (int i = 0; i < 96; i++) CHECK_F(day[i].grid_w, k7 + i, 0.5);
    CHECK(f_reads <= 2);                             /* 96 records span two sectors at most */
    /* The very first one, and the same after a restart (index rebuilt by the scan). */
    CHECK_I(em_hist_range(T0, 1, &one), 1);
    CHECK_F(one.grid_w, 0.0, 0.5);
    reboot();
    CHECK_I(em_hist_range(T0 + (int64_t)k2 * 900, 1, &one), 1);
    CHECK_F(one.grid_w, k2, 0.5);
    /* Before the first and after the last record: nothing, and no read. */
    f_reads = 0;
    CHECK_I(em_hist_range(T0 - 96 * 900, 96, day), 0);
    CHECK_I(em_hist_range(T0 + 2000LL * 900, 96, day), 0);
    CHECK_I(f_reads, 0);
}

static void test_old_values_across_gaps(void)
{
    fresh(FLASH_MAX);
    /* Three days; the display was off for slots 100..299 (more than a sector's
     * worth of time) and for single slots now and then. */
    for (int k = 0; k < 600; k++) {
        if ((k >= 100 && k < 300) || k % 37 == 5) continue;
        fill_slot(k, (float)(k % 100), (float)k, 0, false);
    }
    em_hist_tick(T0 + 600LL * 900, NULL);            /* closes 599 */
    eh_slot_t one;
    CHECK_I(em_hist_range(T0 + 99LL * 900, 1, &one), 1);
    CHECK_F(one.grid_w, 99.0, 0.5);
    CHECK_I(em_hist_range(T0 + 150LL * 900, 1, &one), 0);     /* in the gap */
    CHECK(!one.valid);
    CHECK_I(em_hist_range(T0 + 300LL * 900, 1, &one), 1);
    CHECK_F(one.grid_w, 300.0, 0.5);
    CHECK_I(em_hist_range(T0 + 42LL * 900, 1, &one), 0);      /* 42 % 37 == 5 */
    /* A range across the gap: only what was recorded, each at its place. */
    static eh_slot_t h[320];
    int want = 0;
    for (int k = 0; k < 320; k++) want += !((k >= 100 && k < 300) || k % 37 == 5);
    CHECK_I(em_hist_range(T0, 320, h), want);
    for (int k = 0; k < 320; k++) {
        bool rec = !((k >= 100 && k < 300) || k % 37 == 5);
        CHECK(h[k].valid == rec);
        if (rec && h[k].valid) CHECK_F(h[k].grid_w, k, 0.5);
    }
}

static void test_a_slot_written_twice_keeps_the_later_one(void)
{
    fresh(FLASH_MAX);
    for (int k = 0; k < 300; k++) fill_slot(k, 10.0f, (float)k, 0, false);
    /* The clock jumps back two days' worth and the slots 100..139 run again,
     * then time goes on where it was. */
    for (int k = 100; k < 140; k++) fill_slot(k, 20.0f, (float)(k + 5000), 0, false);
    for (int k = 300; k < 500; k++) fill_slot(k, 10.0f, (float)k, 0, false);
    eh_slot_t one;
    CHECK_I(em_hist_range(T0 + 120LL * 900, 1, &one), 1);
    CHECK_F(one.grid_w, 5120.0, 0.5);                /* the second writing */
    CHECK_I(em_hist_range(T0 + 99LL * 900, 1, &one), 1);
    CHECK_F(one.grid_w, 99.0, 0.5);
    static eh_slot_t h[60];
    CHECK_I(em_hist_range(T0 + 90LL * 900, 60, h), 60);
    for (int i = 0; i < 60; i++) {
        int k = 90 + i;
        CHECK_F(h[i].grid_w, (k >= 100 && k < 140) ? k + 5000 : k, 0.5);
    }
    reboot();
    CHECK_I(em_hist_range(T0 + 139LL * 900, 1, &one), 1);
    CHECK_F(one.grid_w, 5139.0, 0.5);
}

static void test_old_values_after_the_ring_wrapped(void)
{
    /* Four sectors, 512 records; 1300 slots go round two and a half times,
     * so the oldest records lie around the physical end of the area. */
    fresh(4 * EH_SECTOR);
    for (int k = 0; k < 1300; k++) fill_slot(k, (float)(k % 100), (float)k, 0, false);
    int n = em_hist_count(NULL);
    int64_t oldest;
    em_hist_count(&oldest);
    int ko = (int)((oldest - T0) / 900);
    CHECK_I(ko, 1299 - n);
    eh_slot_t one;
    /* The oldest record still there, physically right behind the newest. */
    CHECK_I(em_hist_range(oldest, 1, &one), 1);
    CHECK_F(one.grid_w, ko, 0.5);
    CHECK_I(em_hist_range(oldest - 900, 1, &one), 0);         /* wiped with its sector */
    /* A range that lies across the physical end of the area. */
    static eh_slot_t h[200];
    int base = -1;
    for (int k = ko; k < 1298 - 200; k++) {
        /* slot k sits at physical index k % 512 as long as nothing was skipped */
        if (k % 512 == 512 - 100) { base = k; break; }
    }
    CHECK(base >= 0);
    CHECK_I(em_hist_range(T0 + (int64_t)base * 900, 200, h), 200);
    for (int i = 0; i < 200; i++) CHECK_F(h[i].grid_w, base + i, 0.5);
    /* Half in the past that is gone, half still there. */
    CHECK_I(em_hist_range(oldest - 50 * 900, 100, h), 50);
    CHECK(!h[49].valid);
    CHECK_F(h[50].grid_w, ko, 0.5);
    reboot();
    CHECK_I(em_hist_range(oldest, 1, &one), 1);
    CHECK_F(one.grid_w, ko, 0.5);
    /* Writing on wipes the oldest sector; its index entry must go with it. */
    for (int k = 1300; k < 1300 + EH_PER_SECTOR + 2; k++) fill_slot(k, 1.0f, (float)k, 0, false);
    CHECK_I(em_hist_range(oldest, 1, &one), 0);
    em_hist_count(&oldest);
    CHECK_I(em_hist_range(oldest, 1, &one), 1);
    CHECK_F(one.grid_w, (oldest - T0) / 900, 0.5);
}

/* Review 2.7: how long the meters were really read goes into the record. */
static void test_coverage_is_the_measured_time(void)
{
    fresh(FLASH_MAX);
    fill_slot(0, 40.0f, 500.0f, 2, true);            /* every 10 s: all of it */
    /* slot 1: one lone 8 kW reading in a silent quarter hour */
    eh_sample_t x = smp(40.0f, 8000.0f, 0, false);
    em_hist_tick(T0 + 900 + 400, &x);
    /* slot 2: five minutes of readings, then the meters fall silent (the
     * ticks go on, grid unknown) */
    for (int s = 0; s < 90; s++) {
        x = smp(40.0f, s < 30 ? 1000.0f : NAN, 0, false);
        em_hist_tick(T0 + 2 * 900 + s * 10, &x);
    }
    /* slot 3: the task stalls for four minutes in the middle */
    for (int s = 0; s < 90; s++) {
        if (s >= 30 && s < 54) continue;
        x = smp(40.0f, 1000.0f, 0, false);
        em_hist_tick(T0 + 3 * 900 + s * 10, &x);
    }
    em_hist_tick(T0 + 4 * 900, NULL);
    eh_slot_t h[4];
    CHECK_I(em_hist_range(T0, 4, h), 4);
    CHECK(h[0].cov_known);
    CHECK_I(h[0].cov_s, 900);
    CHECK(h[1].cov_known);
    CHECK_F(h[1].grid_w, 8000.0, 0.5);               /* the mean is still 8 kW ... */
    CHECK(h[1].cov_s <= 15);                         /* ... of ten seconds         */
    CHECK(h[2].cov_known);
    CHECK_I(h[2].cov_s, 300);
    CHECK(h[3].cov_known);
    /* 30 + 36 ticks, the one after the stall counts a tick, not the stall */
    CHECK_I(h[3].cov_s, 660);
    CHECK_I(h[0].mode, 2);                           /* the mode is not disturbed  */
    CHECK_I(h[1].mode, 2);
}

/* Review 2.6: plan flag, source of the order and its confirmation apart. */
static void test_source_and_confirmation_are_recorded(void)
{
    fresh(FLASH_MAX);
    fill_slot(0, 40.0f, 0.0f, 2, true);              /* nobody told the record */
    em_hist_set_order(EH_SRC_PLAN, EH_CONF_FAILED);  /* plan active, order refused */
    fill_slot(1, 40.0f, 0.0f, 2, true);
    /* slot 2: threshold charge, pending for a third, then confirmed */
    for (int s = 0; s < 90; s++) {
        em_hist_set_order(EH_SRC_THRESHOLD, s < 30 ? EH_CONF_PENDING : EH_CONF_OK);
        eh_sample_t x = smp(40.0f, 0.0f, 0, false);
        em_hist_tick(T0 + 2 * 900 + s * 10, &x);
    }
    em_hist_set_order(200, 9);                       /* nonsense: unknown */
    fill_slot(3, 40.0f, 0.0f, 0, false);
    em_hist_tick(T0 + 4 * 900, NULL);
    reboot();
    eh_slot_t h[4];
    CHECK_I(em_hist_range(T0, 4, h), 4);
    CHECK_I(h[0].src, EH_SRC_UNKNOWN);
    CHECK_I(h[0].conf, EH_CONF_UNKNOWN);
    CHECK_I(h[1].src, EH_SRC_PLAN);
    CHECK_I(h[1].conf, EH_CONF_FAILED);
    CHECK_I(h[1].flags, EH_F_ACTING);                /* the two old flags only */
    CHECK_I(h[1].act, 2);
    CHECK_I(h[2].src, EH_SRC_THRESHOLD);
    CHECK_I(h[2].conf, EH_CONF_OK);
    CHECK_I(h[2].flags, 0);                          /* charging, plan not active */
    CHECK_I(h[3].src, EH_SRC_UNKNOWN);
    CHECK_I(h[3].conf, EH_CONF_UNKNOWN);
    CHECK_I(EH_SRC_OF_DEYE(0), EH_SRC_NONE);
}

/* Review E / 2.6: source and confirmation are counted as the pair they were
 * seen in. 40x "plan, failed", 30x "web, confirmed", 20x "MQTT, confirmed":
 * most ticks say "confirmed" and most say "plan" -- but "plan, confirmed"
 * never happened. */
static void test_source_and_confirmation_count_as_pairs(void)
{
    fresh(FLASH_MAX);
    for (int s = 0; s < 90; s++) {
        if (s < 40)      em_hist_set_order(EH_SRC_PLAN, EH_CONF_FAILED);
        else if (s < 70) em_hist_set_order(EH_SRC_WEB,  EH_CONF_OK);
        else             em_hist_set_order(EH_SRC_MQTT, EH_CONF_OK);
        eh_sample_t x = smp(40.0f, 0.0f, 2, true);
        em_hist_tick(T0 + s * 10, &x);
    }
    /* slot 1: a tie of 45 : 45 goes to the worse confirmation */
    for (int s = 0; s < 90; s++) {
        em_hist_set_order(s < 45 ? EH_SRC_WEB : EH_SRC_DISPLAY, s < 45 ? EH_CONF_OK : EH_CONF_PENDING);
        eh_sample_t x = smp(40.0f, 0.0f, 0, false);
        em_hist_tick(T0 + 900 + s * 10, &x);
    }
    /* slot 2: mostly unrecorded ticks, a few with an order: the order shows */
    for (int s = 0; s < 90; s++) {
        em_hist_set_order(s < 80 ? EH_SRC_UNKNOWN : EH_SRC_MQTT, s < 80 ? EH_CONF_UNKNOWN : EH_CONF_OK);
        eh_sample_t x = smp(40.0f, 0.0f, 0, false);
        em_hist_tick(T0 + 2 * 900 + s * 10, &x);
    }
    em_hist_tick(T0 + 3 * 900, NULL);
    reboot();
    eh_slot_t h[3];
    CHECK_I(em_hist_range(T0, 3, h), 3);
    CHECK_I(h[0].src, EH_SRC_PLAN);
    CHECK_I(h[0].conf, EH_CONF_FAILED);
    CHECK_I(h[1].src, EH_SRC_DISPLAY);
    CHECK_I(h[1].conf, EH_CONF_PENDING);
    CHECK_I(h[2].src, EH_SRC_MQTT);
    CHECK_I(h[2].conf, EH_CONF_OK);
}

/* A record written by firmware from before these fields: same bytes, the
 * spare bits zero. It must read as "not recorded", with its values intact. */
static void test_an_older_record_reads_as_not_recorded(void)
{
    fresh(FLASH_MAX);
    eh_rec_t r;
    memset(&r, 0, sizeof(r));
    r.t = (uint32_t)T0;
    r.deye_soc = 412; r.byd_soc = EH_U16_NONE;
    r.deye_bat_w = -1500; r.grid_w = 2500; r.pv_w = 0; r.house_w = 1000;
    r.price = 2137;
    r.act = 2; r.mode = 2; r.flags = EH_F_ACTING | EH_F_PAUSED;
    CHECK(eh_put_l(&r) == ESP_OK);
    reboot();
    eh_slot_t h;
    CHECK_I(em_hist_range(T0, 1, &h), 1);
    CHECK(h.valid);
    CHECK(!h.cov_known);
    CHECK_I(h.cov_s, 0);
    CHECK_I(h.src, EH_SRC_UNKNOWN);
    CHECK_I(h.conf, EH_CONF_UNKNOWN);
    CHECK_I(h.mode, 2);
    CHECK_I(h.flags, EH_F_ACTING | EH_F_PAUSED);
    CHECK_I(h.act, 2);
    CHECK_F(h.deye_soc, 41.2, 0.01);
    CHECK_F(h.grid_w, 2500.0, 0.5);
    CHECK_F(h.price_ct, 21.37, 0.005);
}

/* ------------------- the second record (em_side.h) ---------------------- */

/* Review 2.7, its example: for 450 s everything is measured and the grid
 * delivers 2 kW; then PV drops out and the grid meter reports 4 kW for
 * another 450 s. The mean (3 kW) times the joint 450 s was 0.375 kWh -- a
 * figure that is true of nothing. Proven are 0.75 kWh of import over the
 * grid's own time and 0.25 kWh in the time everything was measured. */
static void test_each_quantity_has_its_own_measured_time(void)
{
    fresh(FLASH_MAX);
    for (int s = 0; s < 90; s++) {
        eh_sample_t x = smp(40.0f, s < 45 ? 2000.0f : 4000.0f, 0, false);
        x.pv_w = s < 45 ? 500.0f : NAN;
        x.house_w = 2500.0f;
        if (s >= 60) x.deye_bat_w = NAN;             /* the Deye falls silent later still */
        em_hist_tick(T0 + s * 10, &x);
    }
    em_hist_tick(T0 + 900, NULL);
    eh_slot_t h;
    CHECK_I(em_hist_range(T0, 1, &h), 1);
    CHECK(h.side);
    CHECK_F(h.grid_w, 3000.0, 0.5);                  /* the main record: as before */
    CHECK_I(h.cov_s, 450);
    CHECK_I(h.cov_q[EH_Q_GRID], 900);
    CHECK_I(h.cov_q[EH_Q_PV], 450);
    CHECK_I(h.cov_q[EH_Q_HOUSE], 900);
    CHECK_I(h.cov_q[EH_Q_BAT], 600);
    CHECK_F(h.imp_wh, 750.0, 0.5);                   /* the grid, all it measured   */
    CHECK_F(h.exp_wh, 0.0, 0.5);
    CHECK_F(h.jimp_wh, 250.0, 0.5);                  /* ... and with PV and house   */
    CHECK_F(h.jexp_wh, 0.0, 0.5);
    CHECK_F(h.def_wh, 250.0, 0.5);                   /* 2500 - 500 W for 450 s      */
    CHECK_F(h.sur_wh, 0.0, 0.5);
}

/* Review 2.7: half the quarter hour 2 kW from the grid, half of it 2 kW into
 * it. The mean is 0 W -- no cost, no revenue; the energy is 250 Wh each way. */
static void test_import_and_export_do_not_cancel(void)
{
    fresh(FLASH_MAX);
    for (int s = 0; s < 90; s++) {
        eh_sample_t x = smp(40.0f, s < 45 ? 2000.0f : -2000.0f, 0, false);
        x.pv_w = s < 45 ? 0.0f : 3000.0f;
        x.house_w = 1000.0f;
        em_hist_tick(T0 + s * 10, &x);
    }
    em_hist_tick(T0 + 900, NULL);
    reboot();
    eh_slot_t h;
    CHECK_I(em_hist_range(T0, 1, &h), 1);
    CHECK_F(h.grid_w, 0.0, 0.5);
    CHECK(h.side);
    CHECK_F(h.imp_wh, 250.0, 0.5);
    CHECK_F(h.exp_wh, 250.0, 0.5);
    CHECK_F(h.jimp_wh, 250.0, 0.5);
    CHECK_F(h.jexp_wh, 250.0, 0.5);
    CHECK_F(h.def_wh, 125.0, 0.5);                   /* 1 kW for 450 s              */
    CHECK_F(h.sur_wh, 250.0, 0.5);                   /* 2 kW for 450 s              */
    CHECK_I(h.cov_q[EH_Q_GRID], 900);
}

/* A quantity that was never measured has no energy, not 0 Wh. */
static void test_no_grid_is_no_energy(void)
{
    fresh(FLASH_MAX);
    for (int s = 0; s < 90; s++) {
        eh_sample_t x = smp(40.0f, NAN, 0, false);
        em_hist_tick(T0 + s * 10, &x);
    }
    em_hist_tick(T0 + 900, NULL);
    eh_slot_t h;
    CHECK_I(em_hist_range(T0, 1, &h), 1);
    CHECK(h.side);
    CHECK_I(h.cov_q[EH_Q_GRID], 0);
    CHECK_I(h.cov_q[EH_Q_PV], 900);
    CHECK(isnan(h.imp_wh) && isnan(h.exp_wh) && isnan(h.jimp_wh) && isnan(h.def_wh));
}

/* Review 2.6: the BYD order per quarter hour -- who, what, confirmed? --
 * counted as the triple it was seen in, like the Deye's pair. */
static void test_the_byd_order_is_recorded(void)
{
    fresh(FLASH_MAX);
    /* slot 0: 40 ticks "plan blocks, failed", 30 "web charges, confirmed",
     * 20 "MQTT charges, confirmed": the plan's failed block was seen most */
    for (int s = 0; s < 90; s++) {
        if (s < 40)      em_hist_set_byd_order(EH_BSRC_PLAN, EH_CONF_FAILED, EH_BKIND_BLOCK);
        else if (s < 70) em_hist_set_byd_order(EH_BSRC_WEB, EH_CONF_OK, EH_BKIND_CHARGE);
        else             em_hist_set_byd_order(EH_BSRC_MQTT, EH_CONF_OK, EH_BKIND_CHARGE);
        eh_sample_t x = smp(40.0f, 500.0f, 0, false);
        em_hist_tick(T0 + s * 10, &x);
    }
    /* slot 1: a forced discharge from the display, pending then confirmed */
    for (int s = 0; s < 90; s++) {
        em_hist_set_byd_order(EH_BSRC_DISPLAY, s < 10 ? EH_CONF_PENDING : EH_CONF_OK, EH_BKIND_DISCHARGE);
        eh_sample_t x = smp(40.0f, 500.0f, 0, false);
        em_hist_tick(T0 + 900 + s * 10, &x);
    }
    /* slot 2: nobody; slot 3: values out of range count as not recorded */
    em_hist_set_byd_order(EH_BSRC_NONE, EH_CONF_UNKNOWN, EH_BKIND_NONE);
    fill_slot(2, 40.0f, 500.0f, 0, false);
    em_hist_set_byd_order(99, 9, 9);
    fill_slot(3, 40.0f, 500.0f, 0, false);
    em_hist_tick(T0 + 4 * 900, NULL);
    reboot();
    eh_slot_t h[4];
    CHECK_I(em_hist_range(T0, 4, h), 4);
    CHECK_I(h[0].byd_src, EH_BSRC_PLAN);
    CHECK_I(h[0].byd_conf, EH_CONF_FAILED);
    CHECK_I(h[0].byd_kind, EH_BKIND_BLOCK);
    CHECK_I(h[1].byd_src, EH_BSRC_DISPLAY);
    CHECK_I(h[1].byd_conf, EH_CONF_OK);
    CHECK_I(h[1].byd_kind, EH_BKIND_DISCHARGE);
    CHECK_I(h[2].byd_src, EH_BSRC_NONE);
    CHECK_I(h[2].byd_kind, EH_BKIND_NONE);
    CHECK(h[3].side);
    CHECK_I(h[3].byd_src, EH_BSRC_UNKNOWN);
    /* the Deye's own fields are not touched by any of this */
    CHECK_I(h[0].src, EH_SRC_UNKNOWN);
    CHECK_I(h[0].mode, 2);
}

/* What the energy manager derives from the storage status (em_byd_order.h). */
static void test_the_byd_order_from_the_storage_status(void)
{
    fronius_storage_status_t fs;
    uint8_t src, conf, kind;
#define ORD(blk) em_byd_order(&fs, blk, &src, &conf, &kind)
    memset(&fs, 0, sizeof(fs));                       /* no storage device at all */
    ORD(0);
    CHECK_I(src, EH_BSRC_UNKNOWN); CHECK_I(conf, EH_CONF_UNKNOWN); CHECK_I(kind, EH_BKIND_NONE);

    fs.addr = 40303; fs.ok = fs.readable = true;      /* a BYD, left alone */
    ORD(0);
    CHECK_I(src, EH_BSRC_NONE); CHECK_I(conf, EH_CONF_UNKNOWN); CHECK_I(kind, EH_BKIND_NONE);

    ORD(EH_BSRC_PLAN);                                /* the plan wants the block: not in force yet */
    CHECK_I(src, EH_BSRC_PLAN); CHECK_I(conf, EH_CONF_PENDING); CHECK_I(kind, EH_BKIND_BLOCK);
    strcpy(fs.err, "Schreiben fehlgeschlagen");
    ORD(EH_BSRC_PLAN);
    CHECK_I(conf, EH_CONF_FAILED);
    fs.err[0] = 0; fs.blocked = true; fs.own_active = true;
    ORD(EH_BSRC_THRESHOLD);
    CHECK_I(src, EH_BSRC_THRESHOLD); CHECK_I(conf, EH_CONF_OK);

    fs.lock_req = true;                               /* the operator's lock alone */
    ORD(0);
    CHECK_I(src, EH_BSRC_LOCK); CHECK_I(conf, EH_CONF_OK); CHECK_I(kind, EH_BKIND_BLOCK);
    fs.lock_req = false;                              /* nobody asks, still blocked: release on its way */
    ORD(0);
    CHECK_I(src, EH_BSRC_SYSTEM); CHECK_I(conf, EH_CONF_PENDING); CHECK_I(kind, EH_BKIND_BLOCK);

    fs.force = FRONIUS_FORCE_CHARGE; fs.force_src = FRONIUS_SRC_WEB;   /* a forced charge wins over the block */
    ORD(EH_BSRC_PLAN);
    CHECK_I(src, EH_BSRC_WEB); CHECK_I(conf, EH_CONF_PENDING); CHECK_I(kind, EH_BKIND_CHARGE);
    fs.forcing = true;
    ORD(EH_BSRC_PLAN);
    CHECK_I(conf, EH_CONF_OK);
    /* F14: a confirmed charge, then a discharge is asked for. Until the tick
     * has read THAT one back the module says forcing = false (the registers
     * still hold the charge) -- and the record says pending, not confirmed. */
    fs.force = FRONIUS_FORCE_DISCHARGE; fs.force_src = FRONIUS_SRC_MQTT; fs.forcing = false;
    ORD(0);
    CHECK_I(src, EH_BSRC_MQTT); CHECK_I(kind, EH_BKIND_DISCHARGE); CHECK_I(conf, EH_CONF_PENDING);
    /* A leftover error from the previous order does not fail the new one:
     * FAILED only once the tick has tried THIS order (force_try_seq). */
    fs.force_seq = 8; fs.force_try_seq = 7; strcpy(fs.err, "alter Fehler");
    ORD(0);
    CHECK_I(conf, EH_CONF_PENDING);
    fs.force_try_seq = 8;
    ORD(0);
    CHECK_I(conf, EH_CONF_FAILED);
    fs.err[0] = 0;
    fs.forcing = true;                                /* read back under its own number */
    ORD(0);
    CHECK_I(conf, EH_CONF_OK);
    fs.force_src = FRONIUS_SRC_UNKNOWN;
    ORD(0);
    CHECK_I(src, EH_BSRC_OTHER);
    fs.force_src = 77;
    ORD(0);
    CHECK_I(src, EH_BSRC_OTHER);

    /* ours has to be taken back and nobody wants it: due, then failed */
    memset(&fs, 0, sizeof(fs));
    fs.addr = 40303; fs.readable = true; fs.restore_needed = true;
    ORD(0);
    CHECK_I(src, EH_BSRC_SYSTEM); CHECK_I(conf, EH_CONF_PENDING); CHECK_I(kind, EH_BKIND_NONE);
    fs.restore_failed = true;
    ORD(0);
    CHECK_I(conf, EH_CONF_FAILED);
    /* the device was replaced: only the restore there counts, whatever is asked */
    fs.dev_pending = true; fs.restore_failed = false;
    ORD(EH_BSRC_PLAN);
    CHECK_I(src, EH_BSRC_SYSTEM); CHECK_I(conf, EH_CONF_PENDING);
#undef ORD
}

/* The rollback promise. The main record is byte for byte what it is without
 * the second record -- an older firmware reads the very same thing -- and a
 * slot that has only a main record (written by an older firmware, or before
 * this one) reads "not recorded" in every added field. */
static void test_the_main_record_does_not_change(void)
{
    static uint8_t with[2 * EH_REC_SIZE];
    fresh(FLASH_MAX);
    em_hist_set_byd_order(EH_BSRC_WEB, EH_CONF_OK, EH_BKIND_CHARGE);
    fill_slot(0, 40.0f, 500.0f, 2, true);
    fill_slot(1, 45.0f, -200.0f, 0, false);
    em_hist_tick(T0 + 2 * 900, NULL);
    memcpy(with, f_flash, sizeof(with));

    fresh(FLASH_MAX);
    side_gone();                                     /* no area: as on older firmware */
    reboot();
    em_hist_set_byd_order(EH_BSRC_WEB, EH_CONF_OK, EH_BKIND_CHARGE);
    fill_slot(0, 40.0f, 500.0f, 2, true);
    fill_slot(1, 45.0f, -200.0f, 0, false);
    em_hist_tick(T0 + 2 * 900, NULL);
    CHECK(memcmp(with, f_flash, sizeof(with)) == 0);
    for (size_t i = 2 * EH_REC_SIZE; i < 4 * EH_REC_SIZE; i++) CHECK(f_flash[i] == 0xFF);   /* nothing else in it */

    eh_slot_t h[2];
    CHECK_I(em_hist_range(T0, 2, h), 2);
    CHECK(h[0].valid && !h[0].side);
    CHECK_I(h[0].byd_src, EH_BSRC_UNKNOWN);
    CHECK_I(h[0].byd_conf, EH_CONF_UNKNOWN);
    CHECK_I(h[0].cov_q[EH_Q_GRID], 0);
    CHECK(isnan(h[0].imp_wh) && isnan(h[0].exp_wh) && isnan(h[0].jimp_wh) && isnan(h[0].sur_wh));
    CHECK_F(h[0].grid_w, 500.0, 0.5);                /* the measured values are there */
    CHECK(h[0].cov_known);
}

/* After going back and coming forward again: slots the older firmware wrote
 * have no second record; a second record alone (its main record lost) is
 * never shown; a second record of a version this firmware does not know is
 * left alone. */
static void test_slots_without_or_with_a_foreign_second_record(void)
{
    fresh(FLASH_MAX);
    fill_slot(0, 40.0f, 500.0f, 0, false);           /* this firmware           */
    em_hist_tick(T0 + 900, NULL);
    eh_rec_t r;                                      /* slot 1: an older firmware's record */
    memset(&r, 0, sizeof(r));
    r.t = (uint32_t)(T0 + 900); r.deye_soc = 400; r.byd_soc = EH_U16_NONE;
    r.grid_w = 700; r.pv_w = 0; r.house_w = 700; r.price = 2000; r.act = EH_ACT_NONE;
    CHECK(eh_put_l(&r) == ESP_OK);
    uint8_t p[16] = { 0xFF };                        /* slot 2: second record only */
    CHECK(em_side_put(ES_RING_SLOT, T0 + 2 * 900, EH_SIDE_PVER, p, sizeof(p)) == ESP_OK);
    s_cur = 0;
    fill_slot(3, 40.0f, 500.0f, 0, false);           /* slot 3: this firmware, then ... */
    em_hist_tick(T0 + 4 * 900, NULL);
    memset(p, 0x11, sizeof(p));                      /* ... a later writing in a newer layout */
    CHECK(em_side_put(ES_RING_SLOT, T0 + 3 * 900, EH_SIDE_PVER + 1, p, sizeof(p)) == ESP_OK);
    reboot();
    eh_slot_t h[4];
    CHECK_I(em_hist_range(T0, 4, h), 3);
    CHECK(h[0].valid && h[0].side);
    CHECK(h[1].valid && !h[1].side);
    CHECK_F(h[1].grid_w, 700.0, 0.5);
    CHECK(!h[2].valid && !h[2].side);
    CHECK(h[3].valid && h[3].side);                  /* the one this firmware can read */
    CHECK_F(h[3].imp_wh, 125.0, 0.5);
}

/* ----------------- the time a sample stands for (F09) -------------------- */

/* One quarter hour of a constant 3.6 kW from the grid, a tick every 10 s;
 * with `extra`, that many more rounds in the very second of the first, of a
 * middle and of the last tick. */
static void run_3k6(int extra, eh_slot_t *h)
{
    fresh(FLASH_MAX);
    for (int s = 0; s < 90; s++) {
        eh_sample_t x = smp(40.0f, 3600.0f, 2, true);
        x.pv_w = 0.0f; x.house_w = 3600.0f;
        em_hist_tick(T0 + s * 10, &x);
        if (s == 0 || s == 30 || s == 89)
            for (int i = 0; i < extra; i++) em_hist_tick(T0 + s * 10, &x);
    }
    em_hist_tick(T0 + 900, NULL);
    CHECK_I(em_hist_range(T0, 1, h), 1);
}

/* F09, the review's case. The manager is also woken on request; a second
 * round in the same second used to count as ten seconds more -- 10 Wh at
 * 3.6 kW, every time. The quarter hour with five extra rounds must be the
 * one without them, to the byte. */
static void test_extra_rounds_in_the_same_second_add_no_energy(void)
{
    eh_slot_t a, b;
    static uint8_t main_a[EH_REC_SIZE], side_a[32];
    run_3k6(0, &a);
    memcpy(main_a, f_flash, sizeof(main_a));
    memcpy(side_a, sf_flash, sizeof(side_a));
    CHECK(a.side);
    CHECK_F(a.imp_wh, 900.0, 0.01);                  /* 3.6 kW for 900 s            */
    CHECK_F(a.jimp_wh, 900.0, 0.01);
    CHECK_F(a.def_wh, 900.0, 0.01);
    CHECK_F(a.exp_wh, 0.0, 0.01);
    CHECK_F(a.grid_w, 3600.0, 0.5);
    CHECK_I(a.cov_s, 900);
    run_3k6(5, &b);
    CHECK(b.side);
    CHECK_F(b.imp_wh, 900.0, 0.01);                  /* was 900 + 15 x 10 Wh        */
    CHECK_F(b.jimp_wh, 900.0, 0.01);
    CHECK_F(b.def_wh, 900.0, 0.01);
    CHECK_F(b.exp_wh, 0.0, 0.01);
    CHECK_F(b.grid_w, 3600.0, 0.5);
    CHECK_F(b.house_w, 3600.0, 0.5);
    CHECK_I(b.cov_s, 900);
    CHECK_I(b.cov_q[EH_Q_GRID], 900);
    CHECK_I(b.act, 2);
    CHECK(b.flags & EH_F_ACTING);
    CHECK(memcmp(main_a, f_flash, sizeof(main_a)) == 0);
    CHECK(memcmp(side_a, sf_flash, sizeof(side_a)) == 0);
}

/* Two rounds in one second are ONE sample: what the later one measured
 * replaces what the first one saw, a value it lacks stays. Either way no
 * time is added. */
static void test_the_same_second_is_one_sample(void)
{
    fresh(FLASH_MAX);
    for (int s = 0; s < 90; s++) {
        eh_sample_t x = smp(40.0f, 3600.0f, 0, false);
        em_hist_tick(T0 + s * 10, &x);
        if (s == 10) { x.grid_w = NAN; em_hist_tick(T0 + s * 10, &x); }        /* the meter was stale in the extra round */
        if (s == 20) { x.grid_w = 7200.0f; em_hist_tick(T0 + s * 10, &x); }    /* a newer reading */
    }
    em_hist_tick(T0 + 900, NULL);
    eh_slot_t h;
    CHECK_I(em_hist_range(T0, 1, &h), 1);
    CHECK_I(h.cov_q[EH_Q_GRID], 900);
    CHECK_I(h.cov_s, 900);
    CHECK_F(h.imp_wh, 910.0, 0.01);                  /* 890 s of 3.6 kW, 10 s of 7.2 kW */
}

/* The votes -- planned action, plan active, who ordered what -- count
 * seconds too. 440 s of "normal by hand" with twenty extra rounds, then
 * 460 s of "the plan charges": by ticks the first won 64 : 46. */
static void test_extra_rounds_do_not_shift_the_votes(void)
{
    fresh(FLASH_MAX);
    for (int s = 0; s < 90; s++) {
        bool first = s < 44;
        em_hist_set_order(first ? EH_SRC_WEB : EH_SRC_PLAN, EH_CONF_OK);
        em_hist_set_byd_order(first ? EH_BSRC_WEB : EH_BSRC_PLAN, EH_CONF_OK, first ? EH_BKIND_CHARGE : EH_BKIND_BLOCK);
        eh_sample_t x = smp(40.0f, 0.0f, first ? 0 : 2, !first);
        x.paused = first;
        em_hist_tick(T0 + s * 10, &x);
        if (s == 5) for (int i = 0; i < 20; i++) em_hist_tick(T0 + s * 10, &x);
    }
    em_hist_tick(T0 + 900, NULL);
    eh_slot_t h;
    CHECK_I(em_hist_range(T0, 1, &h), 1);
    CHECK_I(h.act, 2);
    CHECK_I(h.flags, EH_F_ACTING);                   /* not EH_F_PAUSED             */
    CHECK_I(h.src, EH_SRC_PLAN);
    CHECK_I(h.byd_src, EH_BSRC_PLAN);
    CHECK_I(h.byd_kind, EH_BKIND_BLOCK);
}

/* Ticks at uneven distances: for half the quarter hour one every 10 s with
 * 1 kW of PV, then one every 2 s with 3 kW. Every tick used to weigh the
 * same in the mean -- 2.67 kW instead of 2 kW, for PV, house and battery
 * alike. */
static void test_unequal_intervals_weigh_by_time(void)
{
    fresh(FLASH_MAX);
    for (int t = 0; t < 900; t += t < 450 ? 10 : 2) {
        bool lo = t < 450;
        eh_sample_t x = smp(40.0f, lo ? 1000.0f : 3000.0f, 0, false);
        x.pv_w = lo ? 1000.0f : 3000.0f;
        x.house_w = lo ? 2000.0f : 6000.0f;
        x.deye_bat_w = lo ? -500.0f : -1500.0f;
        em_hist_tick(T0 + t, &x);
    }
    em_hist_tick(T0 + 900, NULL);
    eh_slot_t h;
    CHECK_I(em_hist_range(T0, 1, &h), 1);
    CHECK_F(h.pv_w, 2000.0, 0.5);
    CHECK_F(h.house_w, 4000.0, 0.5);
    CHECK_F(h.grid_w, 2000.0, 0.5);
    CHECK_F(h.deye_bat_w, -1000.0, 0.5);
    CHECK_I(h.cov_s, 900);
    CHECK_I(h.cov_q[EH_Q_PV], 900);
    CHECK_F(h.imp_wh, 500.0, 0.01);                  /* 1 kW and 3 kW for 450 s each */
    CHECK_F(h.def_wh, 500.0, 0.01);                  /* house - PV: the same        */
}

/* How long a sample stands: until the next tick; ten seconds when that is
 * more than a minute away; not at all when the clock went back. */
static void test_a_sample_stands_until_the_next_tick(void)
{
    fresh(FLASH_MAX);
    eh_sample_t x = smp(40.0f, 1000.0f, 0, false);
    em_hist_tick(T0, &x);                            /* the first tick: nothing counted yet */
    CHECK_I(s_w, 0);
    x.grid_w = 2000.0f;
    em_hist_tick(T0 + 60, &x);                       /* 60 s of 1 kW                */
    CHECK_I(s_w, 60);
    x.grid_w = 3000.0f;
    em_hist_tick(T0 + 121, &x);                      /* 61 s later: a gap, 10 s of 2 kW */
    CHECK_I(s_w, 70);
    x.grid_w = 9000.0f;
    em_hist_tick(T0 + 130, &x);                      /* 9 s of 3 kW                 */
    CHECK_I(s_w, 79);
    CHECK_I(s_qcov[1], 79);
    CHECK_F(s_e_imp, 60 * 1000.0 + 10 * 2000.0 + 9 * 3000.0, 0.001);
    em_hist_tick(T0 + 100, &x);                      /* the clock went back: the 9 kW stood for nothing */
    CHECK_I(s_w, 79);
    CHECK_F(s_e_imp, 107000.0, 0.001);
    em_hist_tick(T0 + 110, &x);                      /* and on from there           */
    CHECK_I(s_w, 89);
    CHECK_F(s_e_imp, 107000.0 + 10 * 9000.0, 0.001);
    /* A restart: the sample that waited is gone with the running slot. */
    reboot();
    em_hist_tick(T0 + 120, &x);
    CHECK_I(s_w, 0);
    CHECK_I(em_hist_count(NULL), 0);
}

/* An interval across the quarter-hour boundary belongs to both. Ticks five
 * seconds before and five after it, 3.6 kW at the first and 7.2 kW at the
 * second: the five seconds before the boundary are the old quarter hour's,
 * the five after it the new one's -- at 3.6 kW, the value that stood. All
 * ten used to go to the new one, at 7.2 kW. */
static void test_an_interval_across_the_boundary_is_split(void)
{
    fresh(FLASH_MAX);
    eh_sample_t x = smp(40.0f, 3600.0f, 0, false);
    em_hist_tick(T0 + 885, &x);
    em_hist_tick(T0 + 895, &x);
    CHECK_I(s_w, 10);
    x.grid_w = 7200.0f;
    em_hist_tick(T0 + 905, &x);
    CHECK_I(s_cur, T0 + 900);
    CHECK_I(s_w, 5);                                 /* the part behind the boundary */
    em_hist_tick(T0 + 915, &x);
    em_hist_tick(T0 + 925, NULL);
    CHECK_I(s_w, 25);
    em_hist_tick(T0 + 1800, NULL);
    eh_slot_t h[2];
    CHECK_I(em_hist_range(T0, 2, h), 2);
    CHECK_F(h[0].imp_wh, 15.0, 0.01);                /* 15 s of 3.6 kW              */
    CHECK_F(h[0].grid_w, 3600.0, 0.5);
    CHECK_F(h[1].imp_wh, 45.0, 0.01);                /* 5 s of 3.6 kW, 20 s of 7.2 kW */
    CHECK_F(h[1].grid_w, 6480.0, 0.5);

    /* Ticks that never fall on a boundary, a different power in each quarter
     * hour: each still has its 900 seconds, and the energy of both sides. */
    fresh(FLASH_MAX);
    for (int t = 5; t < 2700; t += 10) {
        eh_sample_t y = smp(40.0f, 1000.0f * (float)(1 + t / 900), 0, false);
        em_hist_tick(T0 + t, &y);
    }
    em_hist_tick(T0 + 2700, NULL);
    eh_slot_t g[3];
    CHECK_I(em_hist_range(T0, 3, g), 3);
    CHECK_I(g[1].cov_s, 900);
    CHECK_I(g[1].cov_q[EH_Q_GRID], 900);
    CHECK_F(g[0].imp_wh, 895 * 1000.0 / 3600.0, 0.5);
    CHECK_F(g[1].imp_wh, (5 * 1000.0 + 895 * 2000.0) / 3600.0, 0.5);
    CHECK_F(g[2].imp_wh, (5 * 2000.0 + 895 * 3000.0) / 3600.0, 0.5);
    CHECK_F(g[1].grid_w, (5 * 1000.0 + 895 * 2000.0) / 900.0, 0.5);

    /* After a silence the sample before it counts its ten seconds -- the part
     * of them behind the boundary only when the next quarter hour is the one
     * that begins now. */
    fresh(FLASH_MAX);
    x.grid_w = 3600.0f;
    em_hist_tick(T0 + 885, &x);
    em_hist_tick(T0 + 895, &x);
    em_hist_tick(T0 + 900 + 400, &x);                /* 405 s later, in the next slot */
    CHECK_I(s_w, 5);
    em_hist_tick(T0 + 900 + 410, &x);
    em_hist_tick(T0 + 3 * 900 + 20, &x);             /* a whole quarter hour missing */
    CHECK_I(s_w, 0);
    CHECK_I(em_hist_range(T0, 2, h), 2);
    CHECK_F(h[0].imp_wh, 15.0, 0.01);
    CHECK_F(h[1].imp_wh, 25.0, 0.01);                /* 5 + 10 + 10 s of 3.6 kW     */
}

/* The clock is set back inside a quarter hour: 400 s were counted, then the
 * time from second 300 on runs again. A quarter hour still has 900 seconds
 * and never more energy than its power for that long. */
static void test_a_slot_never_holds_more_than_its_900_seconds(void)
{
    fresh(FLASH_MAX);
    eh_sample_t x = smp(40.0f, 3600.0f, 0, false);
    for (int t = 100; t <= 500; t += 10) em_hist_tick(T0 + t, &x);
    for (int t = 300; t < 900; t += 10)  em_hist_tick(T0 + t, &x);
    em_hist_tick(T0 + 900, NULL);
    eh_slot_t h;
    CHECK_I(em_hist_range(T0, 1, &h), 1);
    CHECK_I(h.cov_q[EH_Q_GRID], 900);
    CHECK_I(h.cov_s, 900);
    CHECK_F(h.imp_wh, 900.0, 0.01);                  /* 1000 s were seen            */
    CHECK_F(h.grid_w, 3600.0, 0.5);
}

/* --------------------- the price of a quarter hour (F11) ----------------- */

/* F11, the review's case as far as the record goes: 30 ct, then a quarter
 * hour nobody has a price for, then 10 ct. The middle one is stored without
 * a price -- not with the 30 ct of the sample that still stood when it
 * began, and not with anything carried over from before. (That every sample
 * comes with the price of ITS time is the energy manager's part.) */
static void test_a_quarter_hour_without_a_price_stays_unpriced(void)
{
    fresh(FLASH_MAX);
    for (int t = 5; t < 4 * 900; t += 10) {          /* ticks across the boundaries */
        eh_sample_t x = smp(40.0f, 1000.0f, 0, false);
        int k = t / 900;
        x.price_ct = k == 0 ? 30.0f : k == 1 ? NAN : k == 2 ? 10.0f : (t % 900 < 600 ? NAN : 12.0f);
        em_hist_tick(T0 + t, &x);
    }
    em_hist_tick(T0 + 4 * 900, NULL);
    reboot();
    eh_slot_t h[4];
    CHECK_I(em_hist_range(T0, 4, h), 4);
    CHECK_F(h[0].price_ct, 30.0, 0.005);
    CHECK(isnan(h[1].price_ct));
    CHECK_F(h[2].price_ct, 10.0, 0.005);
    CHECK_F(h[1].imp_wh, 250.0, 0.5);                /* measured all the same       */
    CHECK_I(h[1].cov_s, 900);
    /* a price that only arrives during the quarter hour is that quarter hour's */
    CHECK_F(h[3].price_ct, 12.0, 0.005);
}

/* ------------- the second record belongs to ONE main record (F12) -------- */

static esp_err_t sf_write_fails(size_t o, const void *b, size_t l) { (void)o; (void)b; (void)l; return ESP_FAIL; }

/* F12, the review's case. The same quarter hour is recorded twice -- first
 * with 2 kW of import, then, after the clock was set back, with 2 kW of
 * export -- and the second writing loses its second record (power cut
 * between the two writes, or the write failed). Both checksums are fine, and
 * the new main record used to be shown with the OLD second record: export in
 * the means, import in the energies. */
static void test_a_second_record_only_counts_with_its_own_main_record(void)
{
    fresh(FLASH_MAX);
    em_hist_set_byd_order(EH_BSRC_PLAN, EH_CONF_OK, EH_BKIND_BLOCK);
    fill_slot(0, 40.0f, 2000.0f, 0, false);
    em_hist_tick(T0 + 900, NULL);
    eh_slot_t h;
    CHECK_I(em_hist_range(T0, 1, &h), 1);
    CHECK(h.side);
    CHECK_F(h.imp_wh, 500.0, 0.5);
    CHECK_F(h.exp_wh, 0.0, 0.5);
    CHECK_I(h.byd_src, EH_BSRC_PLAN);

    sf_io.write = sf_write_fails;                    /* the second record does not make it */
    em_hist_set_byd_order(EH_BSRC_WEB, EH_CONF_OK, EH_BKIND_DISCHARGE);
    fill_slot(0, 40.0f, -2000.0f, 0, false);         /* the clock was set back: slot 0 again */
    em_hist_tick(T0 + 900, NULL);
    sf_io.write = sf_write;
    CHECK_I(em_hist_count(NULL), 2);                 /* both main records are in flash */
    CHECK_I(em_side_count(ES_RING_SLOT, NULL), 1);   /* ... and the first one's second record */
    for (int pass = 0; pass < 2; pass++) {
        CHECK_I(em_hist_range(T0, 1, &h), 1);
        CHECK_F(h.grid_w, -2000.0, 0.5);             /* the later writing            */
        CHECK(!h.side);                              /* its second record is missing */
        CHECK(isnan(h.imp_wh) && isnan(h.exp_wh) && isnan(h.jimp_wh) && isnan(h.sur_wh));
        CHECK_I(h.byd_src, EH_BSRC_UNKNOWN);
        CHECK_I(h.byd_kind, EH_BKIND_NONE);
        CHECK_I(h.cov_q[EH_Q_GRID], 0);
        CHECK(h.cov_known);                          /* what the main record itself holds is there */
        CHECK_I(h.cov_s, 900);
        reboot();                                    /* the same after a restart     */
    }
    /* A third writing that gets its second record through: that one is read. */
    fill_slot(0, 40.0f, -1000.0f, 0, false);
    em_hist_tick(T0 + 900, NULL);
    CHECK_I(em_hist_range(T0, 1, &h), 1);
    CHECK(h.side);
    CHECK_F(h.exp_wh, 250.0, 0.5);
    CHECK_F(h.imp_wh, 0.0, 0.5);
    CHECK_I(h.byd_src, EH_BSRC_WEB);
}

/* Second records written by build 439 (payload version 1) name no main
 * record. They are read as that build read them: by the slot time. */
static void test_a_version_1_second_record_is_still_read(void)
{
    fresh(FLASH_MAX);
    eh_rec_t r;
    memset(&r, 0, sizeof(r));
    r.t = (uint32_t)T0; r.deye_soc = 400; r.byd_soc = EH_U16_NONE;
    r.grid_w = 2000; r.pv_w = 0; r.house_w = 2000; r.price = 3000; r.act = EH_ACT_NONE;
    r.mode = (uint8_t)(2u | (31u << EH_COV_SH));     /* 450 s of joint time         */
    CHECK(eh_put_l(&r) == ESP_OK);
    eh_side_t p = { .byd = EH_BSRC_PLAN | EH_CONF_OK << 4 | EH_BKIND_BLOCK << 6,
                    .imp = 500, .exp = 0, .jimp = 250, .jexp = 0, .def = 250, .sur = EH_WH_NONE };
    uint32_t bits = 60u | 30u << 6 | 60u << 12 | 40u << 18;      /* grid, PV, house, battery */
    p.cov[0] = (uint8_t)bits; p.cov[1] = (uint8_t)(bits >> 8); p.cov[2] = (uint8_t)(bits >> 16);
    CHECK(em_side_put(ES_RING_SLOT, T0, EH_SIDE_PVER_V1, &p, sizeof(p)) == ESP_OK);
    reboot();
    eh_slot_t h;
    CHECK_I(em_hist_range(T0, 1, &h), 1);
    CHECK(h.side);
    CHECK_I(h.byd_src, EH_BSRC_PLAN);
    CHECK_I(h.byd_conf, EH_CONF_OK);
    CHECK_I(h.byd_kind, EH_BKIND_BLOCK);
    CHECK_I(h.cov_s, 450);
    CHECK_I(h.cov_q[EH_Q_GRID], 900);
    CHECK_I(h.cov_q[EH_Q_PV], 450);
    CHECK_I(h.cov_q[EH_Q_HOUSE], 900);
    CHECK_I(h.cov_q[EH_Q_BAT], 600);
    CHECK_F(h.imp_wh, 500.0, 0.01);
    CHECK_F(h.exp_wh, 0.0, 0.01);
    CHECK_F(h.jimp_wh, 250.0, 0.01);
    CHECK_F(h.def_wh, 250.0, 0.01);
    CHECK(isnan(h.sur_wh));
    /* What this firmware writes is version 2, with the main record's name. */
    fill_slot(1, 40.0f, 1000.0f, 0, false);
    em_hist_tick(T0 + 2 * 900, NULL);
    es_hdr_t sh;
    memcpy(&sh, sf_flash + 32, sizeof(sh));
    CHECK_I(sh.pver, EH_SIDE_PVER);
    CHECK_I(sh.t, T0 + 900);
    eh_side2_t p2;
    memcpy(&p2, sf_flash + 32 + sizeof(sh), sizeof(p2));
    CHECK_I(p2.id, 2);                               /* the second main record      */
}

/* The name is the low 16 bits of the main record's write order: it goes on
 * pairing across 65535 -> 65536, 0 included. */
static void test_the_name_survives_its_16_bits(void)
{
    fresh(FLASH_MAX);
    s_eh_seq = 65533;
    for (int k = 0; k < 4; k++) fill_slot(k, 40.0f, 1000.0f * (float)(k + 1), 0, false);
    em_hist_tick(T0 + 4 * 900, NULL);
    reboot();
    eh_slot_t h[4];
    CHECK_I(em_hist_range(T0, 4, h), 4);
    for (int k = 0; k < 4; k++) {
        CHECK(h[k].side);
        CHECK_F(h[k].imp_wh, 250.0 * (k + 1), 0.5);
    }
    CHECK_I(h[1].rec_id, 65535);
    CHECK_I(h[2].rec_id, 0);
    CHECK_I(h[3].rec_id, 1);
}

/* Version 2 packs the six energies into 13 bits each, with one unit for the
 * record: 1 Wh as before up to 8190 Wh in the quarter hour (32 kW), coarser
 * only above that. */
static void test_the_energies_keep_their_watt_hours(void)
{
    uint8_t e[10];
    const bool all[EH_E_N] = { true, true, true, true, true, true };
    double ws[EH_E_N] = { 3600.0 * 8190, 0.0, 3600.0 * 1, 3600.0 * 4095.4, 3600.0 * 0.4, 3600.0 * 0.6 };
    enc_energies(e, ws, all);
    CHECK_I(eh_bits_get(e, 0, 2), 0);                /* 1 Wh steps                  */
    CHECK_F(dec_energy(e, 0), 8190.0, 0.001);
    CHECK_F(dec_energy(e, 1), 0.0, 0.001);
    CHECK_F(dec_energy(e, 2), 1.0, 0.001);
    CHECK_F(dec_energy(e, 3), 4095.0, 0.001);
    CHECK_F(dec_energy(e, 4), 0.0, 0.001);
    CHECK_F(dec_energy(e, 5), 1.0, 0.001);
    /* 10 kWh in the quarter hour (40 kW): 2 Wh steps for this record */
    ws[0] = 3600.0 * 10000; ws[2] = 3600.0 * 6; ws[4] = 3600.0 * 3.4;
    enc_energies(e, ws, all);
    CHECK_I(eh_bits_get(e, 0, 2), 1);
    CHECK_F(dec_energy(e, 0), 10000.0, 0.001);
    CHECK_F(dec_energy(e, 2), 6.0, 0.001);
    CHECK_F(dec_energy(e, 4), 4.0, 0.001);
    CHECK_F(dec_energy(e, 3), 4096.0, 0.001);
    /* not measured is not 0 Wh, and nonsense neither wraps around nor reads
     * as "not measured" */
    const bool some[EH_E_N] = { true, true, false, false, false, false };
    ws[0] = 1e15; ws[1] = -5.0;
    enc_energies(e, ws, some);
    CHECK_I(eh_bits_get(e, 0, 2), 3);
    CHECK_F(dec_energy(e, 0), 8190.0 * 8, 0.001);
    CHECK_F(dec_energy(e, 1), 0.0, 0.001);
    CHECK(isnan(dec_energy(e, 2)) && isnan(dec_energy(e, 3)) && isnan(dec_energy(e, 4)) && isnan(dec_energy(e, 5)));

    /* End to end: 40 kW from the grid for the whole quarter hour. */
    fresh(FLASH_MAX);
    fill_slot(0, 40.0f, 40000.0f, 0, false);
    em_hist_tick(T0 + 900, NULL);
    eh_slot_t h;
    CHECK_I(em_hist_range(T0, 1, &h), 1);
    CHECK(h.side);
    CHECK_F(h.imp_wh, 10000.0, 0.01);
    CHECK_F(h.exp_wh, 0.0, 0.01);
    CHECK_F(h.sur_wh, 350.0, 1.0);                   /* PV 2 kW, house 600 W: 1.4 kW for 900 s */
}

int main(void)
{
    RUN(test_a_slot_is_written_when_it_ends);
    RUN(test_soc_is_the_last_value_powers_the_mean);
    RUN(test_majority_action_and_unknown_values);
    RUN(test_no_plan_is_none);
    RUN(test_a_restart_keeps_the_past);
    RUN(test_the_ring);
    RUN(test_a_torn_record_is_stepped_over);
    RUN(test_without_flash);
    RUN(test_range_rounds_and_clamps);
    RUN(test_one_old_quarter_hour);
    RUN(test_old_values_across_gaps);
    RUN(test_a_slot_written_twice_keeps_the_later_one);
    RUN(test_old_values_after_the_ring_wrapped);
    RUN(test_coverage_is_the_measured_time);
    RUN(test_source_and_confirmation_are_recorded);
    RUN(test_source_and_confirmation_count_as_pairs);
    RUN(test_an_older_record_reads_as_not_recorded);
    RUN(test_each_quantity_has_its_own_measured_time);
    RUN(test_import_and_export_do_not_cancel);
    RUN(test_no_grid_is_no_energy);
    RUN(test_the_byd_order_is_recorded);
    RUN(test_the_byd_order_from_the_storage_status);
    RUN(test_the_main_record_does_not_change);
    RUN(test_slots_without_or_with_a_foreign_second_record);
    RUN(test_extra_rounds_in_the_same_second_add_no_energy);
    RUN(test_the_same_second_is_one_sample);
    RUN(test_extra_rounds_do_not_shift_the_votes);
    RUN(test_unequal_intervals_weigh_by_time);
    RUN(test_a_sample_stands_until_the_next_tick);
    RUN(test_an_interval_across_the_boundary_is_split);
    RUN(test_a_slot_never_holds_more_than_its_900_seconds);
    RUN(test_a_quarter_hour_without_a_price_stays_unpriced);
    RUN(test_a_second_record_only_counts_with_its_own_main_record);
    RUN(test_a_version_1_second_record_is_still_read);
    RUN(test_the_name_survives_its_16_bits);
    RUN(test_the_energies_keep_their_watt_hours);
    return t_report("em_hist");
}
