/* SPDX-License-Identifier: Apache-2.0 */
#include <stdlib.h>
#include <reliefnt/sched.h>

/* VFS graph fixtures operate on explicit roots outside a scheduler task. */
struct task_struct *sched_current_task(void)
{
    return NULL;
}

int sched_task_fs_join_namespace(struct task_struct *task, struct mnt_namespace *ns)
{
    (void)task;
    (void)ns;
    abort();
}
