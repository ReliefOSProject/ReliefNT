/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_WORKQUEUE_TYPES_H
#define _LINUX_WORKQUEUE_TYPES_H
#include <linux/atomic.h>
#include <linux/list.h>

struct work_struct;
typedef void (*work_func_t)(struct work_struct *work);

/** @brief An asynchronous callback, embedded in the object that owns it. */
struct work_struct {
    atomic_long_t data;
    struct list_head entry;
    work_func_t func;
};
#endif
