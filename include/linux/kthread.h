/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_KTHREAD_H
#define _LINUX_KTHREAD_H
#include <linux/sched.h>
#include <linux/err.h>
#include <linux/cpumask.h>

struct task_struct *kthread_create_on_node(int (*threadfn)(void *), void *data,
                                          int node, const char *namefmt, ...)
    __attribute__((format(printf, 4, 5)));
#define kthread_create(fn, data, fmt, ...) \
    kthread_create_on_node(fn, data, -1, fmt, ##__VA_ARGS__)
#define kthread_run(fn, data, fmt, ...) ({ \
    struct task_struct *__t = kthread_create(fn, data, fmt, ##__VA_ARGS__); \
    if (!IS_ERR(__t)) wake_up_process(__t); \
    __t; \
})
struct task_struct *kthread_create_on_cpu(int (*threadfn)(void *), void *data,
                                         unsigned int cpu, const char *namefmt);
static inline struct task_struct *kthread_run_on_cpu(int (*threadfn)(void *), void *data,
                                                      unsigned int cpu, const char *namefmt)
{
    struct task_struct *t = kthread_create_on_cpu(threadfn, data, cpu, namefmt);
    if (!IS_ERR(t)) wake_up_process(t);
    return t;
}
int kthread_stop(struct task_struct *task);
bool kthread_should_stop(void);
void kthread_bind(struct task_struct *task, unsigned int cpu);
void kthread_bind_mask(struct task_struct *task, const struct cpumask *mask);
void *kthread_data(struct task_struct *task);

#include <linux/list.h>
#include <linux/timer.h>

struct kthread_work;
typedef void (*kthread_work_func_t)(struct kthread_work *);
enum { KTW_FREEZABLE = 1U << 0 };
struct kthread_worker {
    unsigned int flags;
    raw_spinlock_t lock;
    struct list_head work_list, delayed_work_list;
    struct task_struct *task;
    struct kthread_work *current_work;
};
struct kthread_work {
    struct list_head node;
    kthread_work_func_t func;
    struct kthread_worker *worker;
    int canceling;
};
struct kthread_delayed_work {
    struct kthread_work work;
    struct timer_list timer;
};
void kthread_delayed_work_timer_fn(struct timer_list *timer);
#define KTHREAD_WORK_INIT(w, fn) { .node = LIST_HEAD_INIT((w).node), .func = (fn) }
#define KTHREAD_DELAYED_WORK_INIT(dw, fn) { \
    .work = KTHREAD_WORK_INIT((dw).work, fn), \
    .timer = __TIMER_INITIALIZER(kthread_delayed_work_timer_fn, TIMER_IRQSAFE) }
#define DEFINE_KTHREAD_WORK(w, fn) struct kthread_work w = KTHREAD_WORK_INIT(w, fn)
#define DEFINE_KTHREAD_DELAYED_WORK(dw, fn) \
    struct kthread_delayed_work dw = KTHREAD_DELAYED_WORK_INIT(dw, fn)

void __kthread_init_worker(struct kthread_worker *worker, const char *name, struct lock_class_key *key);
#define kthread_init_worker(w) __kthread_init_worker(w, #w, NULL)
#define kthread_init_work(w, fn) do { \
    struct kthread_work *__work = (w); \
    *__work = (struct kthread_work)KTHREAD_WORK_INIT(*__work, fn); \
} while (0)
#define kthread_init_delayed_work(dw, fn) do { \
    kthread_init_work(&(dw)->work, fn); \
    timer_setup(&(dw)->timer, kthread_delayed_work_timer_fn, TIMER_IRQSAFE); \
} while (0)

/** @brief Run a FIFO of callbacks in one dedicated kernel thread. */
int kthread_worker_fn(void *data);
struct kthread_worker *kthread_create_worker(unsigned int flags, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
struct kthread_worker *kthread_create_worker_on_cpu(int cpu, unsigned int flags, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
bool kthread_queue_work(struct kthread_worker *worker, struct kthread_work *work);
bool kthread_queue_delayed_work(struct kthread_worker *worker, struct kthread_delayed_work *work,
                                unsigned long delay);
bool kthread_mod_delayed_work(struct kthread_worker *worker, struct kthread_delayed_work *work,
                              unsigned long delay);
bool kthread_cancel_work_sync(struct kthread_work *work);
bool kthread_cancel_delayed_work_sync(struct kthread_delayed_work *work);
void kthread_flush_work(struct kthread_work *work);
void kthread_flush_worker(struct kthread_worker *worker);
void kthread_destroy_worker(struct kthread_worker *worker);
#endif
