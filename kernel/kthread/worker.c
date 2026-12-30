/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/compiler.h>
#include <linux/completion.h>
#include <linux/export.h>
#include <linux/kthread.h>
#include <linux/slab.h>
#include <linux/sprintf.h>
#include <reliefnt/kthread.h>

void __kthread_init_worker(struct kthread_worker *worker, const char *name, struct lock_class_key *key)
{
    (void)name;
    (void)key;
    *worker = (struct kthread_worker){0};
    raw_spin_lock_init(&worker->lock);
    INIT_LIST_HEAD(&worker->work_list);
    INIT_LIST_HEAD(&worker->delayed_work_list);
}
EXPORT_SYMBOL_GPL(__kthread_init_worker);

/** @copydoc kthread_worker_fn */
int kthread_worker_fn(void *data)
{
    struct kthread_worker *worker = data;
    unsigned long flags;
    raw_spin_lock_irqsave(&worker->lock, flags);
    worker->task = sched_current_task();
    for (;;) {
        worker->current_work = NULL;
        if (kthread_should_stop()) break;
        struct kthread_work *work = list_first_entry_or_null(&worker->work_list,
                                                               struct kthread_work, node);
        if (work) {
            list_del_init(&work->node);
            worker->current_work = work;
        }
        raw_spin_unlock_irqrestore(&worker->lock, flags);
        /* Completion may have freed work by the time the callback returns. */
        if (work) work->func(work);
        else kthread_sleep_until(UINT64_MAX);
        raw_spin_lock_irqsave(&worker->lock, flags);
    }
    worker->task = NULL;
    raw_spin_unlock_irqrestore(&worker->lock, flags);
    return 0;
}
EXPORT_SYMBOL_GPL(kthread_worker_fn);

static struct kthread_worker *create_worker(int cpu, unsigned int flags, const char *fmt, va_list args)
{
    if (cpu >= 0 && (unsigned int)cpu >= nr_cpu_ids) return ERR_PTR(-EINVAL);
    struct kthread_worker *worker = kzalloc(sizeof(*worker), GFP_KERNEL);
    if (!worker) return ERR_PTR(-ENOMEM);
    kthread_init_worker(worker);
    worker->flags = flags;
    char name[TASK_COMM_LEN];
    vsnprintf(name, sizeof(name), fmt, args);
    struct task_struct *task = kthread_create(kthread_worker_fn, worker, "%s", name);
    if (IS_ERR(task)) {
        kfree(worker);
        return ERR_CAST(task);
    }
    if (cpu >= 0) kthread_bind(task, cpu);
    worker->task = task;
    wake_up_process(task);
    return worker;
}

struct kthread_worker *kthread_create_worker(unsigned int flags, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    struct kthread_worker *worker = create_worker(-1, flags, fmt, args);
    va_end(args);
    return worker;
}
EXPORT_SYMBOL_GPL(kthread_create_worker);

struct kthread_worker *kthread_create_worker_on_cpu(int cpu, unsigned int flags, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    struct kthread_worker *worker = create_worker(cpu, flags, fmt, args);
    va_end(args);
    return worker;
}
EXPORT_SYMBOL_GPL(kthread_create_worker_on_cpu);

static void make_runnable(struct kthread_worker *worker, struct kthread_work *work,
                          struct list_head *after)
{
    work->worker = worker;
    list_add(&work->node, after);
    if (worker->task && !worker->current_work) wake_up_process(worker->task);
}

static bool enqueue(struct kthread_worker *worker, struct kthread_work *work,
                    struct timer_list *timer, unsigned long delay)
{
    if (work->canceling || !list_empty(&work->node)) return false;
    if (!delay) make_runnable(worker, work, worker->work_list.prev);
    else {
        work->worker = worker;
        list_add_tail(&work->node, &worker->delayed_work_list);
        mod_timer(timer, jiffies + delay);
    }
    return true;
}

bool kthread_queue_work(struct kthread_worker *worker, struct kthread_work *work)
{
    unsigned long flags;
    raw_spin_lock_irqsave(&worker->lock, flags);
    bool queued = enqueue(worker, work, NULL, 0);
    raw_spin_unlock_irqrestore(&worker->lock, flags);
    return queued;
}
EXPORT_SYMBOL_GPL(kthread_queue_work);

void kthread_delayed_work_timer_fn(struct timer_list *timer)
{
    struct kthread_delayed_work *delayed = from_timer(delayed, timer, timer);
    struct kthread_work *work = &delayed->work;
    struct kthread_worker *worker = work->worker;
    unsigned long flags;
    raw_spin_lock_irqsave(&worker->lock, flags);
    if (!work->canceling && !list_empty(&work->node)) {
        list_del_init(&work->node);
        make_runnable(worker, work, worker->work_list.prev);
    }
    raw_spin_unlock_irqrestore(&worker->lock, flags);
}
EXPORT_SYMBOL_GPL(kthread_delayed_work_timer_fn);

bool kthread_queue_delayed_work(struct kthread_worker *worker, struct kthread_delayed_work *dwork,
                                unsigned long delay)
{
    unsigned long flags;
    raw_spin_lock_irqsave(&worker->lock, flags);
    bool queued = enqueue(worker, &dwork->work, &dwork->timer, delay);
    raw_spin_unlock_irqrestore(&worker->lock, flags);
    return queued;
}
EXPORT_SYMBOL_GPL(kthread_queue_delayed_work);

bool kthread_mod_delayed_work(struct kthread_worker *worker, struct kthread_delayed_work *dwork,
                              unsigned long delay)
{
    struct kthread_work *work = &dwork->work;
    unsigned long flags;
    raw_spin_lock_irqsave(&worker->lock, flags);
    bool pending = !list_empty(&work->node);
    if (!work->canceling) {
        if (pending) {
            ++work->canceling;
            list_del_init(&work->node);
            raw_spin_unlock_irqrestore(&worker->lock, flags);
            timer_delete_sync(&dwork->timer);
            raw_spin_lock_irqsave(&worker->lock, flags);
            --work->canceling;
        }
        enqueue(worker, work, &dwork->timer, delay);
    }
    raw_spin_unlock_irqrestore(&worker->lock, flags);
    return pending;
}
EXPORT_SYMBOL_GPL(kthread_mod_delayed_work);

struct flush_work {
    struct kthread_work work;
    struct completion done;
};

static void finish_flush(struct kthread_work *work)
{
    struct flush_work *flush = container_of(work, struct flush_work, work);
    complete(&flush->done);
}

/* Place a completion after the requested generation. Work queued later must
 * not indefinitely delay a flush even if a callback requeues itself. */
static void flush_until(struct kthread_worker *worker, struct kthread_work *target)
{
    struct flush_work barrier;
    kthread_init_work(&barrier.work, finish_flush);
    init_completion(&barrier.done);
    unsigned long flags;
    raw_spin_lock_irqsave(&worker->lock, flags);
    struct list_head *after = NULL;
    if (!target) after = worker->work_list.prev;
    else {
        if (target == worker->current_work) after = &worker->work_list;
        struct kthread_work *item;
        list_for_each_entry(item, &worker->work_list, node)
            if (item == target) { after = &item->node; break; }
    }
    if (after) make_runnable(worker, &barrier.work, after);
    raw_spin_unlock_irqrestore(&worker->lock, flags);
    if (after) wait_for_completion(&barrier.done);
}

void kthread_flush_worker(struct kthread_worker *worker)
{
    flush_until(worker, NULL);
}
EXPORT_SYMBOL_GPL(kthread_flush_worker);

void kthread_flush_work(struct kthread_work *work)
{
    struct kthread_worker *worker = READ_ONCE(work->worker);
    if (worker) flush_until(worker, work);
}
EXPORT_SYMBOL_GPL(kthread_flush_work);

static bool cancel_sync(struct kthread_work *work, struct timer_list *timer)
{
    struct kthread_worker *worker = READ_ONCE(work->worker);
    if (!worker) return false;
    unsigned long flags;
    raw_spin_lock_irqsave(&worker->lock, flags);
    ++work->canceling;
    bool pending = !list_empty(&work->node);
    if (pending) list_del_init(&work->node);
    bool running = worker->current_work == work;
    raw_spin_unlock_irqrestore(&worker->lock, flags);
    if (timer) timer_delete_sync(timer);
    if (running) flush_until(worker, work);
    raw_spin_lock_irqsave(&worker->lock, flags);
    --work->canceling;
    raw_spin_unlock_irqrestore(&worker->lock, flags);
    return pending;
}

bool kthread_cancel_work_sync(struct kthread_work *work)
{
    return cancel_sync(work, NULL);
}
EXPORT_SYMBOL_GPL(kthread_cancel_work_sync);

bool kthread_cancel_delayed_work_sync(struct kthread_delayed_work *work)
{
    return cancel_sync(&work->work, &work->timer);
}
EXPORT_SYMBOL_GPL(kthread_cancel_delayed_work_sync);

void kthread_destroy_worker(struct kthread_worker *worker)
{
    for (;;) {
        unsigned long flags;
        raw_spin_lock_irqsave(&worker->lock, flags);
        struct kthread_work *work = list_first_entry_or_null(&worker->delayed_work_list,
                                                               struct kthread_work, node);
        raw_spin_unlock_irqrestore(&worker->lock, flags);
        if (!work) break;
        kthread_cancel_delayed_work_sync(container_of(work, struct kthread_delayed_work, work));
    }
    kthread_flush_worker(worker);
    kthread_stop(worker->task);
    kfree(worker);
}
EXPORT_SYMBOL_GPL(kthread_destroy_worker);
