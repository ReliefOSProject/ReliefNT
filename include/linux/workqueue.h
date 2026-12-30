/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_WORKQUEUE_H
#define _LINUX_WORKQUEUE_H

#include <linux/atomic.h>
#include <linux/container_of.h>
#include <linux/cpumask.h>
#include <linux/list.h>
#include <linux/timer.h>
#include <linux/workqueue_types.h>

enum {
    WORK_STRUCT_PENDING_BIT, WORK_STRUCT_INACTIVE_BIT,
    WORK_STRUCT_PWQ_BIT, WORK_STRUCT_LINKED_BIT,
    WORK_STRUCT_FLAG_BITS,
    WORK_STRUCT_COLOR_SHIFT = WORK_STRUCT_FLAG_BITS,
    WORK_STRUCT_COLOR_BITS = 4,
    WORK_NR_COLORS = 1 << WORK_STRUCT_COLOR_BITS,
    WORK_STRUCT_PWQ_SHIFT = WORK_STRUCT_COLOR_SHIFT + WORK_STRUCT_COLOR_BITS,
    WORK_STRUCT_PENDING = 1 << WORK_STRUCT_PENDING_BIT,
    WORK_STRUCT_INACTIVE = 1 << WORK_STRUCT_INACTIVE_BIT,
    WORK_STRUCT_PWQ = 1 << WORK_STRUCT_PWQ_BIT,
    WORK_STRUCT_LINKED = 1 << WORK_STRUCT_LINKED_BIT,
    WORK_CPU_UNBOUND = NR_CPUS,
    WORK_BUSY_PENDING = 1, WORK_BUSY_RUNNING = 2,
};
#define WORK_STRUCT_FLAG_MASK ((1UL << WORK_STRUCT_PWQ_SHIFT) - 1)
#define WORK_STRUCT_WQ_DATA_MASK (~WORK_STRUCT_FLAG_MASK)
#define WORK_OFFQ_DISABLE_SHIFT (WORK_STRUCT_FLAG_BITS + 1)
#define WORK_OFFQ_DISABLE_BITS 16
#define WORK_OFFQ_POOL_SHIFT (WORK_OFFQ_DISABLE_SHIFT + WORK_OFFQ_DISABLE_BITS)
#define WORK_OFFQ_POOL_NONE 0x7fffffffUL
#define WORK_STRUCT_NO_POOL (WORK_OFFQ_POOL_NONE << WORK_OFFQ_POOL_SHIFT)
#define WORK_OFFQ_DISABLE_MASK (0xffffUL << WORK_OFFQ_DISABLE_SHIFT)
#define WORK_DATA_INIT() ATOMIC_LONG_INIT(WORK_STRUCT_NO_POOL)

struct workqueue_struct;
struct delayed_work {
    struct work_struct work;
    struct timer_list timer;
    struct workqueue_struct *wq;
    int cpu;
};

enum {
    WQ_BH = 1 << 0, WQ_UNBOUND = 1 << 1, WQ_FREEZABLE = 1 << 2,
    WQ_MEM_RECLAIM = 1 << 3, WQ_HIGHPRI = 1 << 4, WQ_CPU_INTENSIVE = 1 << 5,
    WQ_SYSFS = 1 << 6, WQ_POWER_EFFICIENT = 1 << 7,
    __WQ_ORDERED = 1 << 17,
    WQ_MAX_ACTIVE = 512, WQ_DFL_ACTIVE = WQ_MAX_ACTIVE / 2,
};
extern struct workqueue_struct *system_wq, *system_highpri_wq, *system_long_wq;
extern struct workqueue_struct *system_unbound_wq, *system_freezable_wq;
extern struct workqueue_struct *system_power_efficient_wq, *system_freezable_power_efficient_wq;

void delayed_work_timer_fn(struct timer_list *timer);
#define __WORK_INITIALIZER(name, fn) { \
    .data = WORK_DATA_INIT(), .entry = LIST_HEAD_INIT((name).entry), .func = (fn) }
#define __DELAYED_WORK_INITIALIZER(name, fn, fl) { \
    .work = __WORK_INITIALIZER((name).work, fn), \
    .timer = __TIMER_INITIALIZER(delayed_work_timer_fn, (fl) | TIMER_IRQSAFE) }
#define DECLARE_WORK(name, fn) struct work_struct name = __WORK_INITIALIZER(name, fn)
#define DECLARE_DELAYED_WORK(name, fn) \
    struct delayed_work name = __DELAYED_WORK_INITIALIZER(name, fn, 0)
#define DECLARE_DEFERRABLE_WORK(name, fn) \
    struct delayed_work name = __DELAYED_WORK_INITIALIZER(name, fn, TIMER_DEFERRABLE)
#define INIT_WORK(work, fn) do { \
    struct work_struct *__w = (work); \
    atomic_long_set(&__w->data, WORK_STRUCT_NO_POOL); \
    INIT_LIST_HEAD(&__w->entry); \
    __w->func = (fn); \
} while (0)
#define INIT_WORK_ONSTACK(work, fn) INIT_WORK(work, fn)
#define __INIT_DELAYED_WORK(dwork, fn, fl) do { \
    struct delayed_work *__dw = (dwork); \
    INIT_WORK(&__dw->work, fn); \
    timer_setup(&__dw->timer, delayed_work_timer_fn, TIMER_IRQSAFE | (fl)); \
} while (0)
#define INIT_DELAYED_WORK(dwork, fn) __INIT_DELAYED_WORK(dwork, fn, 0)
#define INIT_DEFERRABLE_WORK(dwork, fn) __INIT_DELAYED_WORK(dwork, fn, TIMER_DEFERRABLE)
#define INIT_DELAYED_WORK_ONSTACK(dwork, fn) INIT_DELAYED_WORK(dwork, fn)
static inline void destroy_work_on_stack(struct work_struct *work) { (void)work; }
static inline void destroy_delayed_work_on_stack(struct delayed_work *dwork)
{
    destroy_timer_on_stack(&dwork->timer);
}
static inline struct delayed_work *to_delayed_work(struct work_struct *work)
{
    return container_of(work, struct delayed_work, work);
}
static inline bool work_pending(const struct work_struct *work)
{
    return atomic_long_read(&work->data) & WORK_STRUCT_PENDING;
}
static inline bool delayed_work_pending(const struct delayed_work *dw)
{
    return work_pending(&dw->work);
}

void workqueue_init_early(void);
void workqueue_init(void);
struct workqueue_struct *alloc_workqueue(const char *fmt, unsigned int flags, int max_active, ...)
    __attribute__((format(printf, 1, 4)));
#define alloc_ordered_workqueue(fmt, flags, ...) \
    alloc_workqueue(fmt, (flags) | WQ_UNBOUND | __WQ_ORDERED, 1, ##__VA_ARGS__)
#define create_singlethread_workqueue(name) alloc_ordered_workqueue("%s", WQ_MEM_RECLAIM, name)
#define create_workqueue(name) alloc_workqueue("%s", WQ_MEM_RECLAIM, 1, name)
void destroy_workqueue(struct workqueue_struct *wq);
void drain_workqueue(struct workqueue_struct *wq);
void __flush_workqueue(struct workqueue_struct *wq);
#define flush_workqueue(wq) __flush_workqueue(wq)
#define flush_scheduled_work() __flush_workqueue(system_wq)
void workqueue_set_max_active(struct workqueue_struct *wq, int max_active);
bool queue_work_on(int cpu, struct workqueue_struct *wq, struct work_struct *work);
bool queue_delayed_work_on(int cpu, struct workqueue_struct *wq, struct delayed_work *dw, unsigned long delay);
bool mod_delayed_work_on(int cpu, struct workqueue_struct *wq, struct delayed_work *dw, unsigned long delay);
bool cancel_work(struct work_struct *work);
bool cancel_work_sync(struct work_struct *work);
bool flush_work(struct work_struct *work);
unsigned int work_busy(struct work_struct *work);
struct work_struct *current_work(void);
bool cancel_delayed_work(struct delayed_work *work);
bool cancel_delayed_work_sync(struct delayed_work *work);
bool flush_delayed_work(struct delayed_work *work);
bool disable_work(struct work_struct *work);
bool disable_work_sync(struct work_struct *work);
bool enable_work(struct work_struct *work);
bool disable_delayed_work(struct delayed_work *work);
bool disable_delayed_work_sync(struct delayed_work *work);
bool enable_delayed_work(struct delayed_work *work);

static inline bool queue_work(struct workqueue_struct *wq, struct work_struct *work)
{
    return queue_work_on(WORK_CPU_UNBOUND, wq, work);
}
static inline bool queue_delayed_work(struct workqueue_struct *wq, struct delayed_work *dw, unsigned long delay)
{
    return queue_delayed_work_on(WORK_CPU_UNBOUND, wq, dw, delay);
}
static inline bool mod_delayed_work(struct workqueue_struct *wq, struct delayed_work *dw, unsigned long delay)
{
    return mod_delayed_work_on(WORK_CPU_UNBOUND, wq, dw, delay);
}
static inline bool schedule_work_on(int cpu, struct work_struct *work)
{
    return queue_work_on(cpu, system_wq, work);
}
static inline bool schedule_work(struct work_struct *work)
{
    return queue_work(system_wq, work);
}
static inline bool schedule_delayed_work_on(int cpu, struct delayed_work *dw, unsigned long delay)
{
    return queue_delayed_work_on(cpu, system_wq, dw, delay);
}
static inline bool schedule_delayed_work(struct delayed_work *dw, unsigned long delay)
{
    return queue_delayed_work(system_wq, dw, delay);
}
#endif
