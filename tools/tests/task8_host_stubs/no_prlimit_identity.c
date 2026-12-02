/* SPDX-License-Identifier: Apache-2.0 */
/* Fixtures without PID object ownership must never acquire or release one. */
#include <reliefnt/pidfd.h>
#include <reliefnt/sched.h>
#include <stdlib.h>

/** @copydoc sched_task_identity_put */
__attribute__((weak)) void sched_task_identity_put(struct task_identity *identity)
{
    if (identity) abort();
}

/** @copydoc sched_task_identity_retain */
__attribute__((weak)) int sched_task_identity_retain(struct task_identity *identity)
{
    (void)identity;
    abort();
}

/** @copydoc task_pidfd_install */
__attribute__((weak)) int task_pidfd_install(struct task *caller,
                                             struct task_identity *identity,
                                             uint32_t flags)
{
    (void)caller;
    (void)identity;
    (void)flags;
    abort();
}
