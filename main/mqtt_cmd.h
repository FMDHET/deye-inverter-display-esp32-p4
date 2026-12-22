#pragma once

/* The decisions of mqtt_fwd.c that need no broker to be tested: which
 * retained command may act, when the price curve has to go out again, what a
 * "publish now" request means, and how a result text is made safe for JSON.
 * Pure functions on plain values -- test/test_mqtt_cmd.c runs them on the
 * host. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------- retained commands ---------------------------
 * A RETAINED command is not someone pressing a button now: the broker replays
 * it at every (re)subscribe -- after each WiFi drop, each broker restart. So
 * it says nothing about what is wanted NOW, and whatever was ordered on the
 * web page, the display or by the plan since is newer than it.
 *
 * That holds for a stop as much as for a start: a replayed "Aus" used to end
 * a forced mode the web page or the plan had started in the meantime. And it
 * holds for the settings: a replayed mode or number would put the broker's
 * old value over a change made locally since. Hence one rule for all command
 * topics -- retained is ignored -- with the single exception the classic Deye
 * select has always had (below). A stop that is meant is sent anew, not
 * retained, and acts. */

typedef enum {
    MQTT_CMD_TRACE = 0,     /* <base>/mbtrace/set                          */
    MQTT_CMD_DEYE_MODE,     /* <base>/deye/mode/set  (classic select)      */
    MQTT_CMD_DEYE_POWER,    /* <base>/deye/power/set (classic number)      */
    MQTT_CMD_EM,            /* <base>/em/<key>/set: timed orders (byd_force,
                             * deye_force and their parameters), the locks,
                             * mode, settings, refresh                     */
} mqtt_cmd_kind_t;

/* May this command act? `stops_own_mode` is only looked at for the classic
 * Deye select: the payload is "Normal" and the order in force is the forced
 * mode that select itself started (mqtt_cmd_stops_own) -- never one from the
 * display, the web page, the energy manager or MQTT's own timed orders. */
static inline bool mqtt_cmd_may_act(mqtt_cmd_kind_t kind, bool retained, bool stops_own_mode)
{
    if (!retained) return true;
    return kind == MQTT_CMD_DEYE_MODE && stops_own_mode;
}

/* The exception, bound to an order NUMBER. "A forced mode with source MQTT is
 * in force" used to be the test -- but the timed orders under em/.../set carry
 * the same source (DEYE_SRC_MQTT), so a replayed "Normal" of the classic
 * select ended a timed session it had nothing to do with. The source cannot
 * tell two MQTT orders apart; the number can.
 *
 * The classic select keeps the number deye_ctrl gave the forced mode it
 * started (`own_seq`, 0 = none on record). A retained "Normal" is its stop
 * only when that very order is still the one in force (`cur_seq`) and still
 * a forced mode. Any order placed since -- by the display, the web page, the
 * plan, MQTT's timed order, the time limit -- has another number: the
 * exception is void, and stays void (numbers only grow; a restart forgets
 * own_seq together with the order). */
static inline bool mqtt_cmd_stops_own(bool payload_is_normal, uint32_t own_seq, uint32_t cur_seq, bool cur_forced)
{
    return payload_is_normal && own_seq != 0 && cur_seq == own_seq && cur_forced;
}

/* ---------------------------- price curve ------------------------------
 * The curve is a large retained message, so it is sent only when needed:
 * never sent on this connection, or the CONTENT changed. The content has its
 * own revision number (price_feed_rev()): the two fetch timestamps alone miss
 * a merge that adds tomorrow from a second source under an unchanged stamp.
 * The stamps are still compared -- they are part of the message.
 *
 * A send is booked only when the client took the message (msg id >= 0);
 * otherwise it stays due. After a new connection, broker or base topic the
 * mark is reset, so everything goes out once in full whatever was sent to
 * the old place. */

typedef struct {
    bool     sent;          /* on this connection / to this topic          */
    uint32_t rev;
    int64_t  fetched, fc_fetched;
} mqtt_curve_mark_t;

static inline void mqtt_curve_reset(mqtt_curve_mark_t *m)
{
    m->sent = false;
}

static inline bool mqtt_curve_due(const mqtt_curve_mark_t *m, uint32_t rev,
                                  int64_t fetched, int64_t fc_fetched, int n)
{
    if (n <= 0) return false;                   /* nothing to send yet */
    return !m->sent || m->rev != rev || m->fetched != fetched || m->fc_fetched != fc_fetched;
}

static inline void mqtt_curve_book(mqtt_curve_mark_t *m, int msg_id, uint32_t rev,
                                   int64_t fetched, int64_t fc_fetched)
{
    if (msg_id < 0) return;                     /* not taken: still due */
    m->sent = true;
    m->rev = rev;
    m->fetched = fetched;
    m->fc_fetched = fc_fetched;
}

/* --------------------------- publish requests --------------------------
 * Only the mqtt task builds and publishes messages; the client's event
 * handler raises these bits and wakes it. */

#define MQTT_REQ_STATE      0x01u   /* <base>/state                          */
#define MQTT_REQ_EM         0x02u   /* <base>/energy (+ price curve if due)  */
#define MQTT_REQ_ENERGY     0x04u   /* meter and battery counters            */
#define MQTT_REQ_TRACE_CFG  0x08u   /* <base>/mbtrace/cfg                    */
#define MQTT_REQ_CONNECT    0x10u   /* new connection: discovery + everything */

/* What has to be published for a set of requests. A new connection means
 * everything, whatever else was asked. */
static inline uint32_t mqtt_req_expand(uint32_t req)
{
    if (req & MQTT_REQ_CONNECT)
        req |= MQTT_REQ_STATE | MQTT_REQ_EM | MQTT_REQ_ENERGY | MQTT_REQ_TRACE_CFG;
    return req;
}

/* ------------------------------ result text ----------------------------
 * The last command's result goes into the state JSON as a string. */

/* Copy a broker payload for use in such a text: printable ASCII only, no
 * quote, no backslash. A payload is cut at a fixed length and may be any
 * bytes at all -- half a UTF-8 character in the JSON would make Home
 * Assistant drop the whole state message. */
static inline void mqtt_cmd_ascii(char *dst, size_t cap, const char *src)
{
    size_t o = 0;
    if (!cap) return;
    for (; src && *src && o + 1 < cap; src++) {
        unsigned char c = (unsigned char)*src;
        if (c >= 0x20 && c < 0x7f && c != '"' && c != '\\') dst[o++] = (char)c;
    }
    dst[o] = '\0';
}

/* Make our own (UTF-8, German) text JSON-safe in place: drop quotes,
 * backslashes and control characters, and take back a multi-byte character
 * that a size-limited snprintf cut in the middle at the end. */
static inline void mqtt_cmd_json_text(char *s)
{
    size_t o = 0;
    for (size_t i = 0; s[i]; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c >= 0x20 && c != '"' && c != '\\') s[o++] = (char)c;
    }
    s[o] = '\0';
    /* Walk back over continuation bytes to the last lead byte and check that
     * it has all the bytes it announces. */
    size_t k = o;
    while (k > 0 && ((unsigned char)s[k - 1] & 0xC0) == 0x80) k--;
    if (k == 0) { if (o) s[0] = '\0'; return; }     /* continuation bytes only */
    unsigned char lead = (unsigned char)s[k - 1];
    size_t have = o - k, need;
    if      (lead < 0x80)           need = 0;
    else if ((lead & 0xE0) == 0xC0) need = 1;
    else if ((lead & 0xF0) == 0xE0) need = 2;
    else if ((lead & 0xF8) == 0xF0) need = 3;
    else { s[k - 1] = '\0'; return; }               /* not a lead byte at all */
    if (have < need)      s[k - 1] = '\0';          /* cut in the middle      */
    else if (have > need) s[k + need] = '\0';       /* stray continuation     */
}

#ifdef __cplusplus
}
#endif
