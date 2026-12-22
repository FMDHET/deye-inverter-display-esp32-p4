#include "harness.h"

/* The web mirror's virtual finger. Every case here is a way a request can go
 * missing or arrive late between a browser and the device -- none of which
 * can be produced on purpose with a real phone and a real access point. */
#include "touch_gate.h"

static touch_gate_t g;
static int64_t      now;

static void fresh(void) { memset(&g, 0, sizeof(g)); now = 100000; }

/* One LVGL poll, 30 ms later. */
static bool poll(void)
{
    now += 30;
    return touch_gate_sample(&g, now, NULL, NULL);
}
static bool poll_xy(int *x, int *y)
{
    now += 30;
    return touch_gate_sample(&g, now, x, y);
}
/* Polls for `ms`; returns whether the finger is still down at the end. */
static bool run_ms(int ms)
{
    bool p = false;
    for (int t = 0; t < ms; t += 30) p = poll();
    return p;
}
static touch_ev_t ev(int x, int y, bool down, uint32_t c, uint32_t n)
{
    return touch_gate_event(&g, x, y, down, true, c, n, now);
}
static void legacy(int x, int y, bool down)
{
    touch_gate_event(&g, x, y, down, false, 0, 0, now);
}

/* ------------------- unnumbered requests (scripts) --------------------- */

static void test_a_script_tap_without_new_fields_still_works(void)
{
    fresh();
    legacy(120, 200, true);
    int x = 0, y = 0;
    CHECK(poll_xy(&x, &y));
    CHECK_I(x, 120);
    CHECK_I(y, 200);
    CHECK(poll());
    legacy(120, 200, false);
    CHECK(poll());                       /* one more pressed sample ... */
    CHECK(!poll());                      /* ... then released */
    CHECK(!poll());

    /* Down and up between two polls: the tap must not be lost. */
    legacy(10, 10, true);
    legacy(10, 10, false);
    CHECK(poll());
    CHECK(!poll());
    CHECK_I(g.auto_releases, 0);
}

static void test_a_script_drag_and_a_script_that_dies(void)
{
    fresh();
    legacy(100, 100, true);
    for (int i = 0; i < 20; i++) {       /* a slow drag: 20 moves, 500 ms apart */
        CHECK(run_ms(500));
        legacy(100 + 10 * i, 100, true);
    }
    CHECK(poll());
    /* ... and then the script is killed before its up. */
    CHECK(run_ms(TOUCH_GATE_LEGACY_MS - 200));
    CHECK(!run_ms(600));                 /* released by the device */
    CHECK_I(g.auto_releases, 1);
}

/* ------------------------- the mirror page ----------------------------- */

static void test_a_numbered_tap(void)
{
    fresh();
    CHECK_I(ev(50, 60, true, 7, 0), TOUCH_EV_OK);
    CHECK(poll());
    CHECK_I(ev(50, 60, false, 7, 1), TOUCH_EV_OK);
    CHECK(poll());
    CHECK(!poll());
}

/* The finding, part one: a move that was in flight arrives after the up. */
static void test_a_late_move_after_release_is_discarded(void)
{
    fresh();
    ev(50, 60, true, 7, 0);
    poll();
    ev(60, 60, true, 7, 1);
    ev(80, 60, false, 7, 3);             /* up */
    CHECK_I(ev(70, 60, true, 7, 2), TOUCH_EV_LATE);   /* the straggler */
    CHECK(poll());
    CHECK(!poll());
    CHECK_I(ev(75, 60, true, 7, 2), TOUCH_EV_LATE);   /* and again, later */
    CHECK(!run_ms(5000));                /* nothing pressed, ever */
    CHECK_I(g.dropped, 2);
}

static void test_moves_out_of_order_within_a_contact(void)
{
    fresh();
    ev(10, 10, true, 3, 0);
    CHECK_I(ev(30, 10, true, 3, 2), TOUCH_EV_OK);
    CHECK_I(ev(20, 10, true, 3, 1), TOUCH_EV_LATE);   /* overtaken */
    int x = 0, y = 0;
    CHECK(poll_xy(&x, &y));
    CHECK_I(x, 30);

    /* A move that arrives before its own down opens the contact; the down
     * (n = 0) is then the older one. */
    fresh();
    CHECK_I(ev(40, 40, true, 9, 1), TOUCH_EV_OK);
    CHECK_I(ev(35, 40, true, 9, 0), TOUCH_EV_LATE);
    CHECK(poll_xy(&x, &y));
    CHECK_I(x, 40);
}

/* A quick tap whose up overtakes its down: one tap, and the late down must
 * not leave the finger pressed with nobody to lift it. */
static void test_the_up_overtakes_its_down(void)
{
    fresh();
    CHECK_I(ev(200, 100, false, 11, 1), TOUCH_EV_OK);
    CHECK_I(ev(200, 100, true, 11, 0), TOUCH_EV_LATE);
    int x = 0, y = 0;
    CHECK(poll_xy(&x, &y));              /* the tap is seen once */
    CHECK_I(x, 200);
    CHECK(!poll());
    CHECK(!run_ms(5000));
}

/* The finding, part two: the connection breaks while a slider is dragged. */
static void test_a_broken_connection_releases_the_finger(void)
{
    fresh();
    ev(100, 300, true, 21, 0);
    uint32_t n = 1;
    for (int i = 0; i < 10; i++) {       /* dragging: a move every 90 ms */
        CHECK(run_ms(90));
        ev(100 + 20 * i, 300, true, 21, n++);
    }
    /* Connection gone: no move, no keep-alive, no up. */
    CHECK(run_ms(TOUCH_GATE_SILENCE_MS - 200));
    CHECK(!run_ms(500));
    CHECK_I(g.auto_releases, 1);
    CHECK(!run_ms(60000));               /* and it stays up */

    /* The connection comes back and the browser delivers what it still had. */
    CHECK_I(ev(400, 300, true, 21, n++), TOUCH_EV_LATE);
    CHECK_I(ev(400, 300, false, 21, n++), TOUCH_EV_LATE);
    CHECK(!poll());

    /* A new touch works as usual. */
    CHECK_I(ev(10, 10, true, 22, 0), TOUCH_EV_OK);
    CHECK(poll());
    ev(10, 10, false, 22, 1);
    poll();
    CHECK(!poll());
}

/* A finger held on purpose: the page repeats the position, the device keeps
 * it down for as long as that keeps coming. */
static void test_a_deliberate_long_press_is_kept_alive(void)
{
    fresh();
    ev(300, 200, true, 31, 0);
    uint32_t n = 1;
    for (int t = 0; t < 30000; t += TOUCH_GATE_KEEPALIVE_MS) {
        CHECK(run_ms(TOUCH_GATE_KEEPALIVE_MS));
        ev(300, 200, true, 31, n++);     /* keep-alive: same place, next n */
    }
    CHECK(poll());
    CHECK_I(g.auto_releases, 0);
    ev(300, 200, false, 31, n++);
    poll();
    CHECK(!poll());

    /* One keep-alive lost on the way is not the end of the press. */
    fresh();
    ev(300, 200, true, 32, 0);
    CHECK(run_ms(3 * TOUCH_GATE_KEEPALIVE_MS));
    CHECK_I(ev(300, 200, true, 32, 4), TOUCH_EV_OK);
    CHECK(run_ms(TOUCH_GATE_KEEPALIVE_MS));
}

/* A new contact ends the one before it, whose up never arrived; and what
 * still trickles in for the old one changes nothing. */
static void test_a_new_contact_replaces_an_orphaned_one(void)
{
    fresh();
    ev(10, 10, true, 41, 0);
    poll();
    CHECK_I(ev(500, 400, true, 42, 0), TOUCH_EV_OK);
    int x = 0, y = 0;
    CHECK(poll_xy(&x, &y));
    CHECK_I(x, 500);
    CHECK_I(ev(20, 10, true, 41, 5), TOUCH_EV_LATE);
    CHECK_I(ev(20, 10, false, 41, 6), TOUCH_EV_LATE);
    CHECK(poll_xy(&x, &y));              /* 42 is still held, where it was */
    CHECK_I(x, 500);
    ev(500, 400, false, 42, 1);
    poll();
    CHECK(!poll());
}

static void test_script_and_page_mixed(void)
{
    fresh();
    ev(10, 10, true, 51, 0);             /* page holds ... */
    legacy(300, 300, true);              /* ... a script takes over */
    CHECK_I(ev(20, 10, true, 51, 1), TOUCH_EV_LATE);
    legacy(300, 300, false);
    CHECK(poll());
    CHECK(!poll());
}

int main(void)
{
    RUN(test_a_script_tap_without_new_fields_still_works);
    RUN(test_a_script_drag_and_a_script_that_dies);
    RUN(test_a_numbered_tap);
    RUN(test_a_late_move_after_release_is_discarded);
    RUN(test_moves_out_of_order_within_a_contact);
    RUN(test_the_up_overtakes_its_down);
    RUN(test_a_broken_connection_releases_the_finger);
    RUN(test_a_deliberate_long_press_is_kept_alive);
    RUN(test_a_new_contact_replaces_an_orphaned_one);
    RUN(test_script_and_page_mixed);
    return t_report("touch_gate");
}
