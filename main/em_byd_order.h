#pragma once

/* What to write into the quarter-hour record as "the BYD order in force":
 * who asked, for what, and whether the Fronius confirmed it -- derived from
 * the storage module's status and from what the energy manager itself asks
 * for. A pure header (no state, no I/O) so the rule can be tested alone.
 *
 * In this order, the first that applies:
 *   1. our settings sit in an inverter that is no longer the storage device,
 *      or have to be taken back and nobody wants them: SYSTEM, pending -- or
 *      failed when the last attempt failed;
 *   2. a forced charge / discharge is requested: its source; confirmed once
 *      it is in force (read back), failed when the module reports an error
 *      instead, pending otherwise;
 *   3. a discharge block is wanted or in force: the energy manager's (plan
 *      or threshold, `em_block`) before the operator's lock; confirmed when
 *      the block is read back;
 *   4. nothing: NONE.
 * No storage device at all: not recorded (all 0).
 *
 * "Confirmed" means the registers read back as ordered -- not that energy
 * flowed; the powers in the record tell that. */

#include "em_hist.h"
#include "fronius_storage.h"

/* em_block: EH_BSRC_PLAN or EH_BSRC_THRESHOLD while the energy manager asks
 * for the discharge block for that reason, 0 while it does not. */
static inline void em_byd_order(const fronius_storage_status_t *fs, uint8_t em_block,
                                uint8_t *src, uint8_t *conf, uint8_t *kind)
{
    *src = EH_BSRC_UNKNOWN; *conf = EH_CONF_UNKNOWN; *kind = EH_BKIND_NONE;
    bool wanted = fs->force != FRONIUS_FORCE_OFF || em_block || fs->lock_req;
    if (!fs->addr && !fs->readable && !fs->owed && !fs->dev_pending && !wanted) return;
    if (fs->dev_pending || (fs->restore_needed && !wanted)) {
        *src  = EH_BSRC_SYSTEM;
        *conf = fs->restore_failed ? EH_CONF_FAILED : EH_CONF_PENDING;
        return;
    }
    if (fs->force != FRONIUS_FORCE_OFF) {
        static const uint8_t SRC[] = {
            [FRONIUS_SRC_UNKNOWN] = EH_BSRC_OTHER,       [FRONIUS_SRC_PLAN] = EH_BSRC_PLAN,
            [FRONIUS_SRC_THRESHOLD] = EH_BSRC_THRESHOLD, [FRONIUS_SRC_WEB] = EH_BSRC_WEB,
            [FRONIUS_SRC_MQTT] = EH_BSRC_MQTT,           [FRONIUS_SRC_DISPLAY] = EH_BSRC_DISPLAY,
        };
        *src  = fs->force_src < sizeof(SRC) ? SRC[fs->force_src] : EH_BSRC_OTHER;
        *kind = fs->force == FRONIUS_FORCE_CHARGE ? EH_BKIND_CHARGE : EH_BKIND_DISCHARGE;
        /* FAILED only for the order now being tried: a leftover error from the
         * previous order must not mark a new, still pending one (F14). */
        *conf = fs->forcing ? EH_CONF_OK
              : (fs->err[0] && fs->force_try_seq == fs->force_seq) ? EH_CONF_FAILED
                                                                   : EH_CONF_PENDING;
        return;
    }
    if (em_block || fs->lock_req || fs->blocked) {
        /* Blocked with nobody asking: the release is still on its way. */
        *src  = em_block ? em_block : fs->lock_req ? EH_BSRC_LOCK : EH_BSRC_SYSTEM;
        *kind = EH_BKIND_BLOCK;
        if (*src == EH_BSRC_SYSTEM) *conf = EH_CONF_PENDING;
        else *conf = fs->blocked ? EH_CONF_OK : fs->err[0] ? EH_CONF_FAILED : EH_CONF_PENDING;
        return;
    }
    *src = EH_BSRC_NONE;
}
