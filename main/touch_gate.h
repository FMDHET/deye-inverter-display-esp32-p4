#pragma once

/* The virtual finger of the web mirror (GET /touch), without LVGL and HTTP
 * around it, so it runs in the host tests (test/test_touch_gate.c).
 *
 * Down, moves and up arrive as separate HTTP requests. Nothing guarantees
 * their order or that the last one arrives at all:
 *  - the up is lost when the connection breaks -> the finger stayed down on
 *    the device for good, on whatever it was dragging;
 *  - a move that was still in flight arrives after the up -> it pressed the
 *    finger down again, with nobody left to lift it;
 *  - the up of a short tap overtakes its own down.
 *
 * So the page numbers every contact (c, one per finger-down) and every event
 * within it (n, counting up), and holds a deliberately long press alive with a
 * repeated move. Here:
 *  - an event of a contact that has already been released is discarded;
 *  - within a contact an older n never overrides a newer one;
 *  - an up whose down has not arrived yet still makes one tap;
 *  - a contact that goes silent is released by the device itself.
 *
 * Requests WITHOUT c (scripts, the UI test: down, then up) keep working as
 * before; an unnumbered down that never gets its up is released after a
 * longer silence instead of never.
 *
 * Not reentrant: the caller holds its lock around every call.
 */

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define TOUCH_GATE_KEEPALIVE_MS   400   /* the page repeats a held position this often   */
#define TOUCH_GATE_SILENCE_MS    2500   /* numbered contact: released after this silence  */
#define TOUCH_GATE_LEGACY_MS    15000   /* unnumbered press: released after this silence  */
#define TOUCH_GATE_CLOSED_MAX       8   /* released contacts remembered                   */

typedef struct {
    int      x, y;
    bool     pressed;          /* reported to LVGL as pressed                       */
    bool     release_pending;  /* up arrived; one more PRESSED sample, then release */
    bool     numbered;         /* the held contact came with a contact id           */
    uint32_t cid;              /* ... this one                                      */
    uint32_t seq;              /* highest n seen in it                              */
    int64_t  last_ms;          /* last accepted event of the held contact           */
    uint32_t closed[TOUCH_GATE_CLOSED_MAX];   /* contacts already released (ring)   */
    uint8_t  closed_n, closed_w;
    uint32_t auto_releases;    /* contacts the device had to release itself         */
    uint32_t dropped;          /* events discarded as late                          */
} touch_gate_t;

typedef enum {
    TOUCH_EV_OK = 0,       /* taken                                        */
    TOUCH_EV_LATE,         /* belongs to a released contact, or is older than
                            * what is already known of the current one     */
} touch_ev_t;

static inline bool touch_gate_is_closed(const touch_gate_t *g, uint32_t cid)
{
    for (int i = 0; i < g->closed_n; i++) if (g->closed[i] == cid) return true;
    return false;
}

static inline void touch_gate_close(touch_gate_t *g, uint32_t cid)
{
    if (touch_gate_is_closed(g, cid)) return;
    g->closed[g->closed_w] = cid;
    g->closed_w = (uint8_t)((g->closed_w + 1) % TOUCH_GATE_CLOSED_MAX);
    if (g->closed_n < TOUCH_GATE_CLOSED_MAX) g->closed_n++;
}

/* One /touch request. has_c = the request carried a contact id (c > 0);
 * n is its event number within the contact (0 when absent). */
static inline touch_ev_t touch_gate_event(touch_gate_t *g, int x, int y, bool down,
                                          bool has_c, uint32_t c, uint32_t n, int64_t now_ms)
{
    if (!has_c) {
        /* Unnumbered, as it always was: the last request wins. Whatever
         * numbered contact was held is over -- someone else took the pointer. */
        if (g->numbered && g->pressed) touch_gate_close(g, g->cid);
        g->numbered = false;
        g->x = x; g->y = y;
        g->last_ms = now_ms;
        if (down) { g->pressed = true; g->release_pending = false; }
        else      g->release_pending = true;   /* keep pressed until sampled once */
        return TOUCH_EV_OK;
    }

    if (touch_gate_is_closed(g, c)) { g->dropped++; return TOUCH_EV_LATE; }

    bool current = g->numbered && g->pressed && !g->release_pending && g->cid == c;
    if (!current) {
        /* First sight of this contact. It replaces whatever was held: the
         * page sends one contact at a time, so the old one has ended even if
         * its up never made it here. */
        if (g->numbered && g->pressed && g->cid != c) touch_gate_close(g, g->cid);
        g->numbered = true;
        g->cid = c;
        g->seq = n;
        g->x = x; g->y = y;
        g->last_ms = now_ms;
        g->pressed = true;
        if (down) {
            g->release_pending = false;
        } else {
            /* The up came first (its down is still in flight or lost): one
             * tap at this point, and the contact is over -- the late down is
             * then discarded instead of pressing with nobody to lift it. */
            g->release_pending = true;
            touch_gate_close(g, c);
        }
        return TOUCH_EV_OK;
    }

    if (!down) {                                /* the up always ends the contact */
        g->x = x; g->y = y;
        g->release_pending = true;
        touch_gate_close(g, c);
        return TOUCH_EV_OK;
    }
    if (n <= g->seq) { g->dropped++; return TOUCH_EV_LATE; }   /* overtaken move */
    g->seq = n;
    g->x = x; g->y = y;
    g->last_ms = now_ms;                        /* also the keep-alive of a held finger */
    return TOUCH_EV_OK;
}

/* One poll of the input device (LVGL, every ~30 ms). Returns what to report
 * and steps the release latch: a press is reported at least once before its
 * release, so a tap that came and went between two polls is not lost. */
static inline bool touch_gate_sample(touch_gate_t *g, int64_t now_ms, int *x, int *y)
{
    if (g->pressed && !g->release_pending) {
        int64_t limit = g->numbered ? TOUCH_GATE_SILENCE_MS : TOUCH_GATE_LEGACY_MS;
        if (now_ms - g->last_ms > limit) {
            /* Nobody is holding this any more (connection gone, page closed,
             * script died): lift it ourselves. This sample still says
             * pressed, the next one released -- an ordinary release for LVGL. */
            g->release_pending = true;
            g->auto_releases++;
            if (g->numbered) touch_gate_close(g, g->cid);
        }
    }
    bool pressed = g->pressed;
    if (x) *x = g->x;
    if (y) *y = g->y;
    if (g->pressed && g->release_pending) {
        g->pressed = false;
        g->release_pending = false;
    }
    return pressed;
}
