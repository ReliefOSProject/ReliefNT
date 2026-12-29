/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_WORKQUEUE_H
#define RELIEFNT_LINUX_WORKQUEUE_H
#include <linux/container_of.h>
#include <linux/module.h>
#include <reliefnt/workqueue.h>

struct work_struct;
typedef void (*work_func_t)(struct work_struct *work);
struct work_struct {
    struct kernel_work native;
    work_func_t func;
};
struct delayed_work { struct work_struct work; };
struct workqueue_struct;
extern struct workqueue_struct *system_wq;

void __linux_work_run(struct kernel_work *work, void *context);
#define __WORK_INITIALIZER(name, fn) { \
    .native = { .function = __linux_work_run, .owner = THIS_MODULE }, .func = (fn) }
#define DECLARE_WORK(name, fn) struct work_struct name = __WORK_INITIALIZER(name, fn)
#define DECLARE_DELAYED_WORK(name, fn) \
    struct delayed_work name = { .work = __WORK_INITIALIZER(name.work, fn) }
#define INIT_WORK(work, fn) do { \
    *(work) = (struct work_struct)__WORK_INITIALIZER(*(work), fn); \
} while (0)
#define INIT_DELAYED_WORK(dwork, fn) INIT_WORK(&(dwork)->work, fn)
static inline struct delayed_work *to_delayed_work(struct work_struct *work)
{
    return container_of(work, struct delayed_work, work);
}

bool queue_work(struct workqueue_struct *wq, struct work_struct *work);
bool queue_delayed_work(struct workqueue_struct *wq, struct delayed_work *work, unsigned long delay);
bool cancel_work(struct work_struct *work);
bool cancel_work_sync(struct work_struct *work);
bool flush_work(struct work_struct *work);
bool work_pending(const struct work_struct *work);

static inline bool schedule_work(struct work_struct *work)
{
    return queue_work(system_wq, work);
}
static inline bool schedule_delayed_work(struct delayed_work *work, unsigned long delay)
{
    return queue_delayed_work(system_wq, work, delay);
}
static inline bool delayed_work_pending(const struct delayed_work *work)
{
    return work_pending(&work->work);
}
static inline bool cancel_delayed_work(struct delayed_work *work)
{
    return cancel_work(&work->work);
}
static inline bool cancel_delayed_work_sync(struct delayed_work *work)
{
    return cancel_work_sync(&work->work);
}
static inline bool flush_delayed_work(struct delayed_work *work)
{
    return flush_work(&work->work);
}
#endif
