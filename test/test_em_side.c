#include "harness.h"
#include "fakes.h"

/* The area next to the quarter-hour record (em_side.h): what the main record
 * has no room for, and the day results. It must find a record by its time
 * after a restart and after the ring went round, prefer the later writing,
 * and never hand out a record a power loss cut short. */
#include "fake_side_flash.h"

#define T0 1793487600LL

typedef struct { int n; int64_t t[600]; uint8_t pver[600]; uint8_t first[600]; } seen_t;
static seen_t g;
static void see(int64_t t, uint8_t pver, const uint8_t *p, void *ctx)
{
    seen_t *s = ctx;
    if (s->n < 600) { s->t[s->n] = t; s->pver[s->n] = pver; s->first[s->n] = p[0]; s->n++; }
}
static int each(int ring, int64_t t0, int64_t t1) { memset(&g, 0, sizeof(g)); return em_side_each(ring, t0, t1, see, &g); }

static void test_the_real_area(void)
{
    /* What the device gets: as many quarter hours as the main record keeps,
     * and well over 400 days of results, in 1.125 MB behind "emhist". */
    CHECK_I(ES_SLOT_SIZE / 32, 32768);
    CHECK_I(ES_DAY_SIZE / 128, 1024);
    CHECK_I(ES_DAY_SIZE / 128 - ES_SECTOR / 128, 992);       /* after the wrap */
    CHECK_I(ES_OFFSET, 0xC00000);
    CHECK(ES_OFFSET + ES_SIZE <= 0x1000000);                 /* the 16 MB chip */
}

static void test_put_and_find(void)
{
    side_fresh(2, 2);
    CHECK(em_side_init() == ESP_OK);
    uint8_t a[16] = { 7 }, b[16] = { 9 };
    CHECK(em_side_put(ES_RING_SLOT, T0, 1, a, sizeof(a)) == ESP_OK);
    CHECK(em_side_put(ES_RING_SLOT, T0 + 900, 1, b, sizeof(b)) == ESP_OK);
    CHECK_I(em_side_count(ES_RING_SLOT, NULL), 2);
    CHECK_I(em_side_count(ES_RING_DAY, NULL), 0);
    CHECK_I(each(ES_RING_SLOT, T0, T0 + 1800), 2);
    CHECK_I(g.t[0], T0 + 900);                               /* newest first */
    CHECK_I(g.first[0], 9);
    CHECK_I(each(ES_RING_SLOT, T0 + 900, T0 + 1800), 1);
    CHECK_I(each(ES_RING_SLOT, T0 + 1800, T0 + 3600), 0);
    CHECK_I(each(ES_RING_DAY, 0, INT64_MAX), 0);             /* the rings are apart */
    /* too long for the record, no ring, no time */
    uint8_t big[ES_DAY_PAYLOAD + 1] = { 0 };
    CHECK(em_side_put(ES_RING_SLOT, T0, 1, big, 17) == ESP_ERR_INVALID_SIZE);
    CHECK(em_side_put(ES_RING_DAY, T0, 1, big, sizeof(big)) == ESP_ERR_INVALID_SIZE);
    CHECK(em_side_put(5, T0, 1, a, 1) == ESP_ERR_INVALID_ARG);
    CHECK(em_side_put(ES_RING_SLOT, 0, 1, a, 1) == ESP_ERR_INVALID_ARG);
}

static void test_a_restart_and_the_later_writing(void)
{
    side_fresh(2, 2);
    CHECK(em_side_init() == ESP_OK);
    uint8_t a[4] = { 1 }, b[4] = { 2 };
    CHECK(em_side_put(ES_RING_DAY, T0, 1, a, sizeof(a)) == ESP_OK);
    CHECK(em_side_put(ES_RING_DAY, T0, 3, b, sizeof(b)) == ESP_OK);   /* same day again, another version */
    CHECK(em_side_init() == ESP_OK);                         /* restart */
    int64_t oldest = 0;
    CHECK_I(em_side_count(ES_RING_DAY, &oldest), 2);
    CHECK_I(oldest, T0);
    CHECK_I(each(ES_RING_DAY, T0, T0 + 1), 2);
    CHECK_I(g.first[0], 2);                                  /* the later one first */
    CHECK_I(g.pver[0], 3);                                   /* the reader decides what it knows */
    CHECK_I(g.pver[1], 1);
    uint8_t c[4] = { 3 };
    CHECK(em_side_put(ES_RING_DAY, T0 + 86400, 1, c, sizeof(c)) == ESP_OK);   /* goes on behind them */
    CHECK_I(each(ES_RING_DAY, 0, INT64_MAX), 3);
    CHECK_I(g.first[0], 3);
}

static void test_the_ring_goes_round(void)
{
    side_fresh(2, 2);                                        /* 256 quarter hours */
    CHECK(em_side_init() == ESP_OK);
    for (int k = 0; k < 300; k++) {
        uint8_t p[1] = { (uint8_t)k };
        CHECK(em_side_put(ES_RING_SLOT, T0 + (int64_t)k * 900, 1, p, 1) == ESP_OK);
    }
    /* 300 written: the first sector was wiped for 256..299, which dropped 0..127 */
    int64_t oldest = 0;
    CHECK_I(em_side_count(ES_RING_SLOT, &oldest), 172);
    CHECK_I(oldest, T0 + 128 * 900);
    CHECK_I(sf_erases, 3);
    CHECK_I(each(ES_RING_SLOT, T0, T0 + 128 * 900), 0);
    CHECK_I(each(ES_RING_SLOT, T0 + 128 * 900, T0 + 300 * 900), 172);
    CHECK_I(g.t[0], T0 + 299 * 900);
    CHECK(em_side_init() == ESP_OK);                         /* and after a restart */
    CHECK_I(em_side_count(ES_RING_SLOT, &oldest), 172);
    uint8_t p[1] = { 77 };
    CHECK(em_side_put(ES_RING_SLOT, T0 + 300 * 900, 1, p, 1) == ESP_OK);
    CHECK_I(each(ES_RING_SLOT, T0 + 299 * 900, T0 + 301 * 900), 2);
    CHECK_I(g.first[0], 77);
}

static void test_a_torn_record(void)
{
    side_fresh(2, 2);
    CHECK(em_side_init() == ESP_OK);
    uint8_t p[1] = { 1 };
    CHECK(em_side_put(ES_RING_SLOT, T0, 1, p, 1) == ESP_OK);
    /* power lost in the middle of the next write: half a record */
    memset(sf_flash + 32, 0x00, 10);
    CHECK(em_side_init() == ESP_OK);
    CHECK_I(em_side_count(ES_RING_SLOT, NULL), 1);
    p[0] = 2;
    CHECK(em_side_put(ES_RING_SLOT, T0 + 900, 1, p, 1) == ESP_OK);   /* stepped over */
    CHECK_I(each(ES_RING_SLOT, T0, T0 + 1800), 2);
    CHECK_I(g.first[0], 2);
    /* a flipped bit in a stored record: gone, not wrong */
    sf_flash[12] ^= 0x01;
    CHECK_I(each(ES_RING_SLOT, T0, T0 + 1800), 1);
}

static void test_without_the_area(void)
{
    side_gone();
    CHECK(em_side_init() != ESP_OK);
    uint8_t p[1] = { 1 };
    CHECK(em_side_put(ES_RING_SLOT, T0, 1, p, 1) == ESP_ERR_INVALID_STATE);
    CHECK_I(each(ES_RING_SLOT, 0, INT64_MAX), 0);
    CHECK_I(em_side_count(ES_RING_SLOT, NULL), 0);
}

int main(void)
{
    RUN(test_the_real_area);
    RUN(test_put_and_find);
    RUN(test_a_restart_and_the_later_writing);
    RUN(test_the_ring_goes_round);
    RUN(test_a_torn_record);
    RUN(test_without_the_area);
    return t_report("em_side");
}
