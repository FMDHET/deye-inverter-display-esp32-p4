/* The real energy_mgr.c for the cycle suite, with one round of its task
 * exported: the suite's scheduler calls it every ten seconds or when the
 * task was woken. */
#include "cyc_pre.h"
#include "energy_mgr.c"

void cyc_em_task_init(void)
{
    load_profile_init();
    em_hist_init();
    bat_cost_init();
    bat_lock_init();
}

void cyc_em_round(void) { em_round(); }
