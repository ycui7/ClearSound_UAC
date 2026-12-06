/* Tile[0] dual-core L/R EQ worker tasks — two logical cores on tile[0]. */
#include <xs1.h>
#include "xua_defs.h"
#include "csd_eq_t0.h"

#if PCM_DSP_EN
static void csd_eq_t0_worker(unsigned ch)
{
    set_thread_fast_mode_on();
    timer t;
    unsigned deadline = 0u;
    while (1) {
        csd_eq_t0_poll_config(ch);
        if (!csd_eq_t0_step(ch)) {
            unsigned wait = csd_eq_t0_is_engaged() ? 20u : 100u;
            t :> deadline;
            select { case t when timerafter(deadline + wait) :> void: break; }
        }
    }
}

void csd_eq_t0_task_l(void) { csd_eq_t0_worker(0u); }
void csd_eq_t0_task_r(void) { csd_eq_t0_worker(1u); }
#endif
