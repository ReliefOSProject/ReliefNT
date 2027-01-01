/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_SUSPEND_H
#define _LINUX_SUSPEND_H

#include <linux/types.h>

struct mutex;
extern struct mutex system_transition_mutex;

#ifdef CONFIG_SUSPEND
/** @brief Test whether scheduling new userspace work is suspended. */
bool pm_system_userspace_frozen(void);
/** @brief Record a firmware or input wake event from task or IRQ context. */
void pm_system_wakeup(void);
#else
static inline bool pm_system_userspace_frozen(void) { return false; }
static inline void pm_system_wakeup(void) { }
#endif

#endif
