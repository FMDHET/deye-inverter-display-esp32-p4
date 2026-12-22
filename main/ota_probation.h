#pragma once

/* The decisions around a freshly installed image, without the IDF around
 * them, so they run in the host tests (test/test_ota_probation.c). ota.c
 * collects the facts and carries out what these functions say.
 *
 * A new image boots PENDING_VERIFY. Confirmed, it stays; unconfirmed, the
 * bootloader returns to the previous firmware at the next restart -- the
 * operator's automatic way back. Two places can confirm:
 *
 *  - the probation timer (ota_prob_decide), and
 *  - a further upload, because esp_ota_begin() refuses to write while the
 *    running image is unconfirmed (ota_upload_decide).
 *
 * The second one used to confirm unconditionally as soon as the header of the
 * next image looked right -- before a byte of it was stored, and regardless of
 * a start failure already on record. An upload that then broke off left a
 * firmware confirmed that had just failed its own start check, and the way
 * back was gone without anyone having decided that.
 */

#include <stdbool.h>
#include <stdint.h>

#define OTA_CONFIRM_MIN_S    60    /* earliest confirmation, when reachable     */
#define OTA_CONFIRM_MAX_S   600    /* the router may be off: decide regardless  */
#define OTA_EM_ROUND_MAX_S  120    /* older than this = the loop stands still   */

typedef struct {
    bool    pending;          /* the running image is PENDING_VERIFY            */
    int64_t up_s;             /* uptime                                         */
    bool    reachable;        /* STA has an address, or the fallback AP is up   */
    bool    start_fail;       /* a local start failure is on record             */
    bool    em_created;       /* the energy manager task exists                 */
    bool    em_round;         /* ... and has completed one whole local round    */
    int     em_round_age_s;   /* ... this long ago                              */
} ota_prob_in_t;

/* The energy manager, as the start check sees it. MISSING used to pass as
 * "not stuck": with WiFi init failed it is never started at all, and the
 * automatic undo at the Fronius hangs on it. */
typedef enum { OTA_EM_OK = 0, OTA_EM_STUCK, OTA_EM_MISSING } ota_em_t;

static inline ota_em_t ota_prob_em(const ota_prob_in_t *in)
{
    if (!in->em_created) return OTA_EM_MISSING;
    return (in->em_round && in->em_round_age_s < OTA_EM_ROUND_MAX_S) ? OTA_EM_OK : OTA_EM_STUCK;
}

typedef enum {
    OTA_PROB_NONE = 0,   /* nothing on probation                                */
    OTA_PROB_WAIT,       /* not yet                                             */
    OTA_PROB_CONFIRM,    /* local start ok: confirm now                         */
    OTA_PROB_FAIL,       /* local start failed: never confirm this boot         */
} ota_prob_t;

/* One tick of the probation timer.
 *
 * "Reachable" only decides WHEN: a router that is off delays the decision to
 * OTA_CONFIRM_MAX_S and then a good image is confirmed all the same. WHETHER
 * is decided by local facts alone -- and a WiFi initialisation that failed is
 * one of those (app_main puts it on record as a start failure), unlike a
 * router that merely does not answer. */
static inline ota_prob_t ota_prob_decide(const ota_prob_in_t *in)
{
    if (!in->pending) return OTA_PROB_NONE;
    bool due = (in->reachable && in->up_s >= OTA_CONFIRM_MIN_S) || in->up_s >= OTA_CONFIRM_MAX_S;
    if (!due) return OTA_PROB_WAIT;

    ota_em_t em = ota_prob_em(in);
    /* Created, but not once round its loop: its first round may sit behind a
     * slow start; it gets until the deadline, then it counts as stuck. */
    if (em == OTA_EM_STUCK && !in->start_fail && in->up_s < OTA_CONFIRM_MAX_S) return OTA_PROB_WAIT;
    if (!in->start_fail && em == OTA_EM_OK) return OTA_PROB_CONFIRM;
    return OTA_PROB_FAIL;
}

typedef enum {
    OTA_UPL_GO = 0,         /* running image already confirmed: just write       */
    OTA_UPL_CONFIRM_GO,     /* on probation, local start is fine: confirm, write */
    OTA_UPL_REFUSE_WAIT,    /* on probation, start check not through yet         */
    OTA_UPL_REFUSE_FAILED,  /* on probation WITH a start failure: not this way   */
    OTA_UPL_REPAIR_GO,      /* explicit repair: confirm although unproven; the
                             * automatic return is given up, knowingly           */
} ota_upl_t;

/* A further upload arrives (its header already checked). `repair` is the
 * separately named action (POST /ota/repair), never the ordinary update.
 *
 * The ordinary update confirms the running image only when the start check
 * would confirm it anyway apart from the waiting time -- the request itself
 * is the proof of being reachable. With a start failure on record, or an
 * energy manager that never started or stands still, it confirms nothing:
 * the image stays unconfirmed, the upload is refused before a byte is
 * written, and the previous firmware still returns at the next restart. */
static inline ota_upl_t ota_upload_decide(const ota_prob_in_t *in, bool repair)
{
    if (!in->pending) return OTA_UPL_GO;
    if (repair)       return OTA_UPL_REPAIR_GO;
    ota_em_t em = ota_prob_em(in);
    if (in->start_fail || em == OTA_EM_MISSING) return OTA_UPL_REFUSE_FAILED;
    if (em == OTA_EM_STUCK)
        return in->up_s >= OTA_CONFIRM_MAX_S ? OTA_UPL_REFUSE_FAILED : OTA_UPL_REFUSE_WAIT;
    return OTA_UPL_CONFIRM_GO;
}

/* What the probation timer does after it tried to confirm. A confirmation
 * that failed (flash write of the OTA data) is NOT a confirmation: the timer
 * keeps running and tries again; it only stops once the image really is
 * confirmed. Returns true = keep the timer. */
static inline bool ota_confirm_retry(bool confirm_ok) { return !confirm_ok; }

/* Arming the timer failed (no memory for it). The old answer was to confirm
 * on the spot -- "better confirmed than reverted" -- which made a start that
 * could not even create a timer count as a good one. Now it is a local start
 * failure like any other: unconfirmed, on record, visible in GET /ota.
 * Returns the name to put on record, NULL when the timer is running. */
static inline const char *ota_arm_failure(bool created, bool started)
{
    if (!created) return "ota_confirm_timer";
    if (!started) return "ota_confirm_timer_start";
    return NULL;
}
