/* The real deye_ctrl.c for the cycle suite, with its task's pass exported:
 * the suite's scheduler calls it when the task would wake. */
#include "cyc_pre.h"
#include "deye_ctrl.c"

void cyc_deye_tick(bool requested) { deye_ctrl_tick(requested); }
