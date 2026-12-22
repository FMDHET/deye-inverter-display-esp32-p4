#include "harness.h"

/* When is a freshly installed firmware confirmed -- and when must it NOT be,
 * so that the previous one still returns at the next restart. Pure decisions
 * (ota_probation.h); ota.c only collects the facts and carries them out. */
#include "ota_probation.h"

/* A healthy new image a little after its start. */
static ota_prob_in_t healthy(int64_t up_s)
{
    ota_prob_in_t in = { .pending = true, .up_s = up_s, .reachable = true,
                         .start_fail = false, .em_created = true, .em_round = true,
                         .em_round_age_s = 3 };
    return in;
}

/* ----------------------------- the timer ------------------------------- */

static void test_a_healthy_image_is_confirmed_after_a_minute(void)
{
    ota_prob_in_t in = healthy(30);
    CHECK_I(ota_prob_decide(&in), OTA_PROB_WAIT);
    in.up_s = 60;
    CHECK_I(ota_prob_decide(&in), OTA_PROB_CONFIRM);

    in.pending = false;                               /* USB-flashed / confirmed */
    CHECK_I(ota_prob_decide(&in), OTA_PROB_NONE);
}

/* The three ways of being offline, which used to end the same way. */
static void test_router_off_init_failed_and_no_worker_differ(void)
{
    /* 1. Router off: radio and everything local came up. Waits for the
     *    deadline, then the good image is confirmed all the same. */
    ota_prob_in_t off = healthy(300);
    off.reachable = false;
    CHECK_I(ota_prob_decide(&off), OTA_PROB_WAIT);
    off.up_s = 599;
    CHECK_I(ota_prob_decide(&off), OTA_PROB_WAIT);
    off.up_s = 600;
    CHECK_I(ota_prob_decide(&off), OTA_PROB_CONFIRM);

    /* 2. wifi_mgr_init() failed: app_main puts "wifi_init" on record, and the
     *    energy manager is never started in that branch. Not confirmable,
     *    however long it runs. */
    ota_prob_in_t init = { .pending = true, .up_s = 600, .reachable = false,
                           .start_fail = true, .em_created = false };
    CHECK_I(ota_prob_decide(&init), OTA_PROB_FAIL);
    init.up_s = 36000;
    CHECK_I(ota_prob_decide(&init), OTA_PROB_FAIL);
    /* ... and even without the record, an energy manager that was never
     * started is a failed start on its own (it used to pass as "not stuck"). */
    init.start_fail = false;
    CHECK_I(ota_prob_em(&init), OTA_EM_MISSING);
    CHECK_I(ota_prob_decide(&init), OTA_PROB_FAIL);

    /* 3. Worker task not created: the radio may be up and the device even
     *    reachable, but "wifi_worker" is on record -> failed, at once. */
    ota_prob_in_t wk = healthy(60);
    wk.start_fail = true;
    CHECK_I(ota_prob_decide(&wk), OTA_PROB_FAIL);
}

static void test_a_standing_energy_manager_fails_at_the_deadline(void)
{
    ota_prob_in_t in = healthy(120);
    in.em_round = false;                              /* created, never round */
    CHECK_I(ota_prob_em(&in), OTA_EM_STUCK);
    CHECK_I(ota_prob_decide(&in), OTA_PROB_WAIT);     /* may still be starting */
    in.up_s = 600;
    CHECK_I(ota_prob_decide(&in), OTA_PROB_FAIL);

    in = healthy(120);
    in.em_round_age_s = 500;                          /* went round, then stopped */
    CHECK_I(ota_prob_decide(&in), OTA_PROB_WAIT);
    in.em_round_age_s = 119;
    CHECK_I(ota_prob_decide(&in), OTA_PROB_CONFIRM);
}

/* A failed confirmation is not a confirmation, and a timer that cannot be
 * armed is not a reason to confirm. */
static void test_failed_confirm_and_missing_timer(void)
{
    CHECK(ota_confirm_retry(false));                  /* keep ticking, try again */
    CHECK(!ota_confirm_retry(true));                  /* done: stop */

    CHECK(ota_arm_failure(true, true) == NULL);
    CHECK(strcmp(ota_arm_failure(false, false), "ota_confirm_timer") == 0);
    CHECK(strcmp(ota_arm_failure(true, false), "ota_confirm_timer_start") == 0);

    /* With that name on record the image can no longer be confirmed by
     * anything but the explicit repair. */
    ota_prob_in_t in = healthy(700);
    in.start_fail = true;
    CHECK_I(ota_prob_decide(&in), OTA_PROB_FAIL);
    CHECK_I(ota_upload_decide(&in, false), OTA_UPL_REFUSE_FAILED);
}

/* --------------------------- a further upload -------------------------- */

/* The finding: local start failure on record, a second upload with a correct
 * header begins and then breaks off. The decision falls before the first byte
 * is written, so "breaks off" needs no simulation: the running image must
 * not have been confirmed by the attempt at all. */
static void test_a_second_upload_does_not_confirm_a_failed_start(void)
{
    ota_prob_in_t in = healthy(20);
    in.start_fail = true;
    CHECK_I(ota_upload_decide(&in, false), OTA_UPL_REFUSE_FAILED);
    in.up_s = 4000;                                   /* nor later */
    CHECK_I(ota_upload_decide(&in, false), OTA_UPL_REFUSE_FAILED);
    /* The timer keeps saying the same -> still unconfirmed -> the previous
     * firmware returns at the next restart. */
    CHECK_I(ota_prob_decide(&in), OTA_PROB_FAIL);

    /* Energy manager never started (WiFi init failed, then the fallback AP
     * of an earlier boot...): same. */
    ota_prob_in_t noem = healthy(20);
    noem.em_created = noem.em_round = false;
    CHECK_I(ota_upload_decide(&noem, false), OTA_UPL_REFUSE_FAILED);
}

static void test_the_repair_is_a_separate_explicit_action(void)
{
    ota_prob_in_t in = healthy(20);
    in.start_fail = true;
    CHECK_I(ota_upload_decide(&in, true), OTA_UPL_REPAIR_GO);
    /* On a confirmed image "repair" is just an upload: nothing to give up. */
    in.pending = false;
    CHECK_I(ota_upload_decide(&in, true), OTA_UPL_GO);
    CHECK_I(ota_upload_decide(&in, false), OTA_UPL_GO);
}

static void test_an_ordinary_second_update_still_works(void)
{
    /* Healthy image, second update 20 s after the restart: the request is the
     * proof of being reachable, the local start is in order -> as before. */
    ota_prob_in_t in = healthy(20);
    CHECK_I(ota_upload_decide(&in, false), OTA_UPL_CONFIRM_GO);

    /* Energy manager not round yet (first seconds): wait, do not confirm an
     * image nobody has seen working. Nothing is written, nothing is lost. */
    in.em_round = false;
    CHECK_I(ota_upload_decide(&in, false), OTA_UPL_REFUSE_WAIT);
    in.up_s = 600;                                    /* still not: that is a failure */
    CHECK_I(ota_upload_decide(&in, false), OTA_UPL_REFUSE_FAILED);
}

int main(void)
{
    RUN(test_a_healthy_image_is_confirmed_after_a_minute);
    RUN(test_router_off_init_failed_and_no_worker_differ);
    RUN(test_a_standing_energy_manager_fails_at_the_deadline);
    RUN(test_failed_confirm_and_missing_timer);
    RUN(test_a_second_upload_does_not_confirm_a_failed_start);
    RUN(test_the_repair_is_a_separate_explicit_action);
    RUN(test_an_ordinary_second_update_still_works);
    return t_report("ota_probation");
}
