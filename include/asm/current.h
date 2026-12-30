/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_ASM_CURRENT_H
#define RELIEFNT_ASM_CURRENT_H
#include <linux/sched.h>
static inline struct task_struct *get_current(void) { return sched_current_task() ?: &init_task; }
#define current get_current()
#endif
