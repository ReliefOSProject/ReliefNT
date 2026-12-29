/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_SWAIT_H
#define RELIEFNT_LINUX_SWAIT_H
#include <linux/list.h>
#include <linux/spinlock.h>

struct swait_queue_head {
    spinlock_t lock;
    struct list_head task_list;
};
#define __SWAIT_QUEUE_HEAD_INITIALIZER(name) { \
    .lock = __SPIN_LOCK_UNLOCKED((name).lock), \
    .task_list = LIST_HEAD_INIT((name).task_list) }
#define DECLARE_SWAIT_QUEUE_HEAD(name) \
    struct swait_queue_head name = __SWAIT_QUEUE_HEAD_INITIALIZER(name)
static inline void init_swait_queue_head(struct swait_queue_head *head)
{
    spin_lock_init(&head->lock);
    INIT_LIST_HEAD(&head->task_list);
}
#endif
