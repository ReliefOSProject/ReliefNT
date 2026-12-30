/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __LINUX_MUTEX_TYPES_H
#define __LINUX_MUTEX_TYPES_H
#include <linux/atomic.h>
#include <linux/spinlock_types_raw.h>
#include <linux/list.h>

/** @brief Sleeping exclusive lock with a task owner and ordered waiters. */
struct mutex {
    atomic_long_t owner;
    raw_spinlock_t wait_lock;
    struct list_head wait_list;
};
#endif
