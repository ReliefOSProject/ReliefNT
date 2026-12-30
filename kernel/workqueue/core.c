/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/workqueue.h>
#include <asm/processor.h>
#include <linux/module.h>
#include <linux/wait.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/sprintf.h>
#include <linux/errno.h>
#include <reliefnt/kthread.h>
#include <reliefnt/lock.h>
#include "internal.h"

/* A pending item's data word names a pool and a flush color. The low byte
 * belongs to workqueue flags, so each pool starts on a 256-byte boundary. */
struct pool_workqueue {
    struct workqueue_struct *wq;
    int cpu;
    unsigned int nr_active;
} __attribute__((aligned(1 << WORK_STRUCT_PWQ_SHIFT)));

struct workqueue_struct {
    char name[64];
    unsigned int flags, max_active, work_color;
    unsigned int nr_in_flight[WORK_NR_COLORS];
    struct mutex flush_mutex;
    struct pool_workqueue *pwq;
    bool draining, destroying;
};

/* Everything used after the callback starts lives on its worker's stack.
 * In particular, a callback may free its containing object. */
struct worker {
    struct list_head entry;
    struct work_struct *current_work;
    work_func_t current_func;
    struct pool_workqueue *current_pwq;
    struct module *owner;
    struct kthread *thread;
    unsigned int cpu, color;
};

struct wq_barrier {
    struct list_head entry;
    struct work_struct *work;
    struct worker *worker;
    bool done;
};

static DEFINE_RAW_SPINLOCK(pool_lock);
static LIST_HEAD(worklist);
static LIST_HEAD(delayed_list);
static LIST_HEAD(workers);
static LIST_HEAD(barriers);
static DECLARE_WAIT_QUEUE_HEAD(work_done);

#define SYSTEM_WQ(symbol, label, attrs) \
    static struct pool_workqueue symbol##_pools[NR_CPUS + 1]; \
    static struct workqueue_struct symbol##_queue = { .name = label, .flags = (attrs), \
        .max_active = WQ_DFL_ACTIVE, .pwq = symbol##_pools }; \
    struct workqueue_struct *symbol = &symbol##_queue; \
    EXPORT_SYMBOL(symbol)

SYSTEM_WQ(system_wq, "events", 0);
SYSTEM_WQ(system_highpri_wq, "events_highpri", WQ_HIGHPRI);
SYSTEM_WQ(system_long_wq, "events_long", 0);
SYSTEM_WQ(system_unbound_wq, "events_unbound", WQ_UNBOUND);
SYSTEM_WQ(system_freezable_wq, "events_freezable", WQ_FREEZABLE);
SYSTEM_WQ(system_power_efficient_wq, "events_power_efficient", WQ_POWER_EFFICIENT);
SYSTEM_WQ(system_freezable_power_efficient_wq, "events_freezable_power_efficient",
          WQ_FREEZABLE | WQ_POWER_EFFICIENT);

static void init_pwqs(struct workqueue_struct *wq)
{
    mutex_init(&wq->flush_mutex);
    unsigned int first = wq->flags & WQ_UNBOUND ? WORK_CPU_UNBOUND : 0;
    for (unsigned int cpu = first; cpu <= WORK_CPU_UNBOUND; ++cpu) {
        struct pool_workqueue *pwq = &wq->pwq[cpu - first];
        pwq->wq = wq;
        pwq->cpu = cpu;
    }
}

/** @brief Accept work queued during initcalls, before kworkers can run. */
void workqueue_init_early(void)
{
    init_pwqs(system_wq);
    init_pwqs(system_highpri_wq);
    init_pwqs(system_long_wq);
    init_pwqs(system_unbound_wq);
    init_pwqs(system_freezable_wq);
    init_pwqs(system_power_efficient_wq);
    init_pwqs(system_freezable_power_efficient_wq);
}

static unsigned int wq_max_active(int n)
{
    if (n <= 0) return WQ_DFL_ACTIVE;
    return n > WQ_MAX_ACTIVE ? WQ_MAX_ACTIVE : n;
}

/** @brief Allocate a queue with separate flush accounting and concurrency limits. */
struct workqueue_struct *alloc_workqueue(const char *fmt, unsigned int flags, int max_active, ...)
{
    if (!fmt || (flags & WQ_BH)) return NULL;
    size_t n = flags & WQ_UNBOUND ? 1 : NR_CPUS + 1;
    struct workqueue_struct *wq = kzalloc(sizeof(*wq) + WORK_STRUCT_FLAG_MASK +
                                         n * sizeof(struct pool_workqueue), GFP_KERNEL);
    if (!wq) return NULL;
    wq->flags = flags;
    wq->max_active = wq_max_active(max_active);
    wq->pwq = (void *)(((unsigned long)(wq + 1) + WORK_STRUCT_FLAG_MASK) & WORK_STRUCT_WQ_DATA_MASK);
    va_list args;
    va_start(args, max_active);
    vsnprintf(wq->name, sizeof(wq->name), fmt, args);
    va_end(args);
    init_pwqs(wq);
    return wq;
}
EXPORT_SYMBOL_GPL(alloc_workqueue);

static struct pool_workqueue *get_work_pwq(const struct work_struct *work)
{
    unsigned long data = atomic_long_read(&work->data);
    return data & WORK_STRUCT_PWQ ? (void *)(data & WORK_STRUCT_WQ_DATA_MASK) : NULL;
}

static unsigned int work_color(const struct work_struct *work)
{
    return (atomic_long_read(&work->data) >> WORK_STRUCT_COLOR_SHIFT) & (WORK_NR_COLORS - 1);
}

static struct worker *find_worker_executing_work(const struct work_struct *work)
{
    struct worker *worker;
    list_for_each_entry(worker, &workers, entry)
        if (worker->current_work == work && worker->current_func == work->func)
            return worker;
    return NULL;
}

static struct worker *current_worker(void)
{
    struct kthread *thread = kthread_current();
    struct worker *worker;
    list_for_each_entry(worker, &workers, entry)
        if (thread ? worker->thread == thread :
            (!worker->thread && worker->cpu == smp_current_cpu())) return worker;
    return NULL;
}

struct work_struct *current_work(void)
{
    unsigned long flags;
    raw_spin_lock_irqsave(&pool_lock, flags);
    struct worker *worker = current_worker();
    struct work_struct *work = worker ? worker->current_work : NULL;
    raw_spin_unlock_irqrestore(&pool_lock, flags);
    return work;
}
EXPORT_SYMBOL(current_work);

static struct module *work_owner(struct work_struct *work)
{
    return __module_text_address((unsigned long)work->func);
}

static bool work_admit(struct workqueue_struct *wq, struct work_struct *work)
{
    unsigned long data = atomic_long_read(&work->data);
    if ((data & (WORK_STRUCT_PENDING | WORK_OFFQ_DISABLE_MASK)) || wq->destroying) return false;
    if (wq->draining) {
        struct worker *worker = current_worker();
        if (!worker || worker->current_pwq->wq != wq) return false;
    }
    return module_execution_get(work_owner(work));
}

static int __queue_work(int cpu, struct workqueue_struct *wq, struct work_struct *work)
{
    struct pool_workqueue *pwq;
    if (wq->flags & WQ_UNBOUND) {
        pwq = wq->pwq;
    } else {
        if (cpu == WORK_CPU_UNBOUND) cpu = smp_current_cpu();
        pwq = &wq->pwq[cpu];
    }
    unsigned int color = wq->work_color;
    wq->nr_in_flight[color]++;
    atomic_long_set(&work->data, (unsigned long)pwq | WORK_STRUCT_PWQ | WORK_STRUCT_PENDING |
                    (color << WORK_STRUCT_COLOR_SHIFT));
    list_add_tail(&work->entry, &worklist);
    return pwq->cpu;
}

/** @brief Queue a single generation, including one successor from a running callback. */
bool queue_work_on(int cpu, struct workqueue_struct *wq, struct work_struct *work)
{
    if (!wq || !work || !work->func || (unsigned int)cpu > WORK_CPU_UNBOUND) return false;
    unsigned long flags;
    raw_spin_lock_irqsave(&pool_lock, flags);
    bool queued = work_admit(wq, work);
    if (queued) cpu = __queue_work(cpu, wq, work);
    raw_spin_unlock_irqrestore(&pool_lock, flags);
    if (queued) wake_up_worker(cpu);
    return queued;
}
EXPORT_SYMBOL(queue_work_on);

static int __queue_delayed_work(int cpu, struct workqueue_struct *wq, struct delayed_work *dw,
                                unsigned long delay)
{
    if (!delay) return __queue_work(cpu, wq, &dw->work);
    dw->wq = wq;
    dw->cpu = cpu;
    atomic_long_set(&dw->work.data, WORK_STRUCT_NO_POOL | WORK_STRUCT_PENDING);
    list_add_tail(&dw->work.entry, &delayed_list);
    dw->timer.expires = jiffies + delay;
    add_timer(&dw->timer);
    return -1;
}

bool queue_delayed_work_on(int cpu, struct workqueue_struct *wq, struct delayed_work *dw,
                           unsigned long delay)
{
    if (!wq || !dw || !dw->work.func || (unsigned int)cpu > WORK_CPU_UNBOUND) return false;
    unsigned long flags;
    raw_spin_lock_irqsave(&pool_lock, flags);
    bool queued = work_admit(wq, &dw->work);
    if (queued) cpu = __queue_delayed_work(cpu, wq, dw, delay);
    raw_spin_unlock_irqrestore(&pool_lock, flags);
    if (queued && cpu >= 0) wake_up_worker(cpu);
    return queued;
}
EXPORT_SYMBOL(queue_delayed_work_on);

/** @brief Hand a delayed generation directly from its timer to the worker pool. */
void delayed_work_timer_fn(struct timer_list *timer)
{
    struct delayed_work *dw = from_timer(dw, timer, timer);
    unsigned long flags;
    raw_spin_lock_irqsave(&pool_lock, flags);
    list_del_init(&dw->work.entry);
    int cpu = __queue_work(dw->cpu, dw->wq, &dw->work);
    raw_spin_unlock_irqrestore(&pool_lock, flags);
    wake_up_worker(cpu);
}
EXPORT_SYMBOL(delayed_work_timer_fn);

static void end_barriers(struct work_struct *work, struct worker *worker)
{
    struct wq_barrier *barrier, *next;
    list_for_each_entry_safe(barrier, next, &barriers, entry) {
        if (barrier->work != work || barrier->worker != worker) continue;
        list_del_init(&barrier->entry);
        __atomic_store_n(&barrier->done, true, __ATOMIC_RELEASE);
    }
}

static void start_work(struct worker *worker, struct work_struct *work)
{
    struct pool_workqueue *pwq = get_work_pwq(work);
    worker->current_work = work;
    worker->current_func = work->func;
    worker->current_pwq = pwq;
    worker->owner = work_owner(work);
    worker->thread = kthread_current();
    worker->cpu = smp_current_cpu();
    worker->color = work_color(work);
    ++pwq->nr_active;
    list_add(&worker->entry, &workers);
    struct wq_barrier *barrier;
    list_for_each_entry(barrier, &barriers, entry)
        if (barrier->work == work && !barrier->worker) barrier->worker = worker;
    list_del_init(&work->entry);
    atomic_long_set(&work->data, WORK_STRUCT_NO_POOL);
}

static int next_worker_cpu(struct pool_workqueue *finished, struct work_struct *work)
{
    struct work_struct *item;
    list_for_each_entry(item, &worklist, entry) {
        struct pool_workqueue *pwq = get_work_pwq(item);
        if ((pwq == finished || work == item) && pwq->nr_active < pwq->wq->max_active)
            return pwq->cpu;
    }
    return -1;
}

static void run_work(struct worker *worker)
{
    struct pool_workqueue *pwq = worker->current_pwq;
    struct workqueue_struct *wq = pwq->wq;
    struct kernel_execution_suspend_token saved = {0};
    bool may_block = wq != system_wq;
    bool held = kernel_execution_is_outermost();
    unsigned long irq = 0;
    if (!may_block && !held) kernel_execution_lock_irqsave(&irq);
    if (may_block && held && kernel_execution_suspend_irqrestore(&saved)) __builtin_trap();
    worker->current_func(worker->current_work);
    if (saved.active && kernel_execution_resume_irqsave(&saved)) __builtin_trap();
    if (!may_block && !held) kernel_execution_unlock_irqrestore(irq);

    unsigned long flags;
    raw_spin_lock_irqsave(&pool_lock, flags);
    module_execution_put(worker->owner);
    list_del(&worker->entry);
    --pwq->nr_active;
    --wq->nr_in_flight[worker->color];
    end_barriers(worker->current_work, worker);
    int cpu = next_worker_cpu(pwq, worker->current_work);
    raw_spin_unlock_irqrestore(&pool_lock, flags);
    wake_up_all(&work_done);
    if (cpu >= 0) wake_up_worker(cpu);
}

/** @brief Claim one runnable job from this CPU's pools or an unbound queue. */
bool process_one_work(unsigned int cpu)
{
    struct worker worker;
    struct work_struct *item, *chosen = NULL;
    unsigned long flags;
    raw_spin_lock_irqsave(&pool_lock, flags);
    list_for_each_entry(item, &worklist, entry) {
        struct pool_workqueue *pwq = get_work_pwq(item);
        if (pwq->cpu != WORK_CPU_UNBOUND && pwq->cpu != (int)cpu) continue;
        if (pwq->nr_active >= pwq->wq->max_active || find_worker_executing_work(item)) continue;
        if (!chosen) chosen = item;
        if (pwq->wq->flags & WQ_HIGHPRI) {
            chosen = item;
            break;
        }
    }
    if (chosen) start_work(&worker, chosen);
    raw_spin_unlock_irqrestore(&pool_lock, flags);
    if (!chosen) return false;
    run_work(&worker);
    return true;
}

/* A timer already executing on a different CPU must finish transferring
 * ownership before a caller may reuse the embedded timer or release dw. */
static int grab_pending(struct work_struct *work)
{
    if (!work_pending(work)) return 0;
    struct pool_workqueue *pwq = get_work_pwq(work);
    if (pwq) {
        --pwq->wq->nr_in_flight[work_color(work)];
        end_barriers(work, NULL);
    } else if (try_to_del_timer_sync(&to_delayed_work(work)->timer) < 0) {
        return -EAGAIN;
    }
    list_del_init(&work->entry);
    atomic_long_set(&work->data, WORK_STRUCT_NO_POOL);
    module_execution_put(work_owner(work));
    return 1;
}

static int try_to_grab_pending(struct work_struct *work, unsigned long *flags)
{
    for (;;) {
        raw_spin_lock_irqsave(&pool_lock, *flags);
        int rc = grab_pending(work);
        if (rc >= 0) return rc;
        raw_spin_unlock_irqrestore(&pool_lock, *flags);
        cpu_relax();
    }
}

/** @brief Reprogram a timer or move a queued callback back to its timer. */
bool mod_delayed_work_on(int cpu, struct workqueue_struct *wq, struct delayed_work *dw,
                         unsigned long delay)
{
    if (!wq || !dw || !dw->work.func || (unsigned int)cpu > WORK_CPU_UNBOUND) return false;
    unsigned long flags;
    int pending = try_to_grab_pending(&dw->work, &flags);
    bool queued = work_admit(wq, &dw->work);
    if (queued) cpu = __queue_delayed_work(cpu, wq, dw, delay);
    raw_spin_unlock_irqrestore(&pool_lock, flags);
    if (pending) wake_up_all(&work_done);
    if (queued && cpu >= 0) wake_up_worker(cpu);
    return pending;
}
EXPORT_SYMBOL_GPL(mod_delayed_work_on);

unsigned int work_busy(struct work_struct *work)
{
    unsigned long flags;
    raw_spin_lock_irqsave(&pool_lock, flags);
    unsigned int busy = work_pending(work) ? WORK_BUSY_PENDING : 0;
    if (find_worker_executing_work(work)) busy |= WORK_BUSY_RUNNING;
    raw_spin_unlock_irqrestore(&pool_lock, flags);
    return busy;
}
EXPORT_SYMBOL_GPL(work_busy);

static bool insert_wq_barrier(struct wq_barrier *barrier, struct work_struct *work)
{
    struct worker *running = find_worker_executing_work(work);
    if (running && running == current_worker()) return false;
    bool queued = get_work_pwq(work) != NULL;
    if (!running && !queued) return false;
    barrier->work = work;
    barrier->worker = queued ? NULL : running;
    barrier->done = false;
    list_add_tail(&barrier->entry, &barriers);
    return true;
}

/* Wait for the generation observed on entry. An independent requeue after
 * the callback started must not prolong this wait. A nested flush may run
 * pending work itself when the only available worker is its caller. */
static void wait_barrier(struct wq_barrier *barrier)
{
    wait_event(work_done, __atomic_load_n(&barrier->done, __ATOMIC_ACQUIRE));
}

static bool __flush_work(struct work_struct *work, bool delayed)
{
    struct worker nested;
    struct wq_barrier barrier;
    unsigned long flags;
    for (;;) {
        raw_spin_lock_irqsave(&pool_lock, flags);
        if (!delayed || !work_pending(work) || get_work_pwq(work)) break;
        struct delayed_work *dw = to_delayed_work(work);
        if (try_to_del_timer_sync(&dw->timer) >= 0) {
            list_del_init(&work->entry);
            __queue_work(dw->cpu, dw->wq, work);
            break;
        }
        raw_spin_unlock_irqrestore(&pool_lock, flags);
        cpu_relax();
    }
    struct pool_workqueue *pwq = get_work_pwq(work);
    bool execute = pwq && !find_worker_executing_work(work) &&
                   pwq->nr_active < pwq->wq->max_active &&
                   (current_worker() || kernel_execution_is_outermost());
    bool wait = insert_wq_barrier(&barrier, work);
    if (execute) start_work(&nested, work);
    int cpu = pwq ? pwq->cpu : -1;
    raw_spin_unlock_irqrestore(&pool_lock, flags);
    if (execute) run_work(&nested);
    else if (cpu >= 0) wake_up_worker(cpu);
    if (wait) wait_barrier(&barrier);
    return wait;
}

bool flush_work(struct work_struct *work) { return __flush_work(work, false); }
EXPORT_SYMBOL_GPL(flush_work);
bool flush_delayed_work(struct delayed_work *dw) { return __flush_work(&dw->work, true); }
EXPORT_SYMBOL(flush_delayed_work);

/** @brief Drop one disable reference, reopening admission only on the last. */
bool enable_work(struct work_struct *work)
{
    unsigned long flags;
    raw_spin_lock_irqsave(&pool_lock, flags);
    unsigned long data = atomic_long_read(&work->data);
    bool disabled = !(data & WORK_STRUCT_PENDING) && (data & WORK_OFFQ_DISABLE_MASK);
    if (disabled) {
        data -= 1UL << WORK_OFFQ_DISABLE_SHIFT;
        atomic_long_set(&work->data, data);
    }
    raw_spin_unlock_irqrestore(&pool_lock, flags);
    return disabled && !(data & WORK_OFFQ_DISABLE_MASK);
}
EXPORT_SYMBOL_GPL(enable_work);
bool enable_delayed_work(struct delayed_work *dw) { return enable_work(&dw->work); }
EXPORT_SYMBOL_GPL(enable_delayed_work);

static bool cancel_work_common(struct work_struct *work, bool sync, bool disable)
{
    struct wq_barrier barrier;
    unsigned long flags;
    int pending = try_to_grab_pending(work, &flags);
    bool wait = sync && insert_wq_barrier(&barrier, work);
    unsigned long data = atomic_long_read(&work->data);
    bool close = (disable || wait) && (data & WORK_OFFQ_DISABLE_MASK) != WORK_OFFQ_DISABLE_MASK;
    if (close) atomic_long_set(&work->data, data + (1UL << WORK_OFFQ_DISABLE_SHIFT));
    raw_spin_unlock_irqrestore(&pool_lock, flags);
    if (pending) wake_up_all(&work_done);
    if (wait) wait_barrier(&barrier);
    if (close && !disable) enable_work(work);
    return pending;
}

bool cancel_work(struct work_struct *work) { return cancel_work_common(work, false, false); }
EXPORT_SYMBOL(cancel_work);
bool cancel_work_sync(struct work_struct *work) { return cancel_work_common(work, true, false); }
EXPORT_SYMBOL_GPL(cancel_work_sync);
bool cancel_delayed_work(struct delayed_work *dw) { return cancel_work(&dw->work); }
EXPORT_SYMBOL(cancel_delayed_work);
bool cancel_delayed_work_sync(struct delayed_work *dw) { return cancel_work_sync(&dw->work); }
EXPORT_SYMBOL(cancel_delayed_work_sync);
bool disable_work(struct work_struct *work) { return cancel_work_common(work, false, true); }
EXPORT_SYMBOL_GPL(disable_work);
bool disable_work_sync(struct work_struct *work) { return cancel_work_common(work, true, true); }
EXPORT_SYMBOL_GPL(disable_work_sync);
bool disable_delayed_work(struct delayed_work *dw) { return disable_work(&dw->work); }
EXPORT_SYMBOL_GPL(disable_delayed_work);
bool disable_delayed_work_sync(struct delayed_work *dw) { return disable_work_sync(&dw->work); }
EXPORT_SYMBOL_GPL(disable_delayed_work_sync);

static bool color_drained(struct workqueue_struct *wq, unsigned int color)
{
    unsigned long flags;
    raw_spin_lock_irqsave(&pool_lock, flags);
    bool empty = !wq->nr_in_flight[color];
    raw_spin_unlock_irqrestore(&pool_lock, flags);
    return empty;
}

/** @brief Wait for work submitted before this flush, excluding pending timers. */
void __flush_workqueue(struct workqueue_struct *wq)
{
    unsigned long flags;
    mutex_lock(&wq->flush_mutex);
    raw_spin_lock_irqsave(&pool_lock, flags);
    unsigned int color = wq->work_color;
    wq->work_color = (color + 1) % WORK_NR_COLORS;
    raw_spin_unlock_irqrestore(&pool_lock, flags);
    while (!color_drained(wq, color)) {
        struct worker nested;
        bool execute = false;
        raw_spin_lock_irqsave(&pool_lock, flags);
        if (current_worker() || kernel_execution_is_outermost()) {
            struct work_struct *work;
            list_for_each_entry(work, &worklist, entry) {
                struct pool_workqueue *pwq = get_work_pwq(work);
                if (pwq->wq != wq || work_color(work) != color ||
                    pwq->nr_active >= wq->max_active || find_worker_executing_work(work)) continue;
                start_work(&nested, work);
                execute = true;
                break;
            }
        }
        raw_spin_unlock_irqrestore(&pool_lock, flags);
        if (execute) run_work(&nested);
        else wait_event(work_done, color_drained(wq, color));
    }
    mutex_unlock(&wq->flush_mutex);
}
EXPORT_SYMBOL_GPL(__flush_workqueue);

void drain_workqueue(struct workqueue_struct *wq)
{
    unsigned long flags;
    raw_spin_lock_irqsave(&pool_lock, flags);
    wq->draining = true;
    for (;;) {
        raw_spin_unlock_irqrestore(&pool_lock, flags);
        __flush_workqueue(wq);
        raw_spin_lock_irqsave(&pool_lock, flags);
        if (!wq->nr_in_flight[wq->work_color]) break;
    }
    wq->draining = false;
    raw_spin_unlock_irqrestore(&pool_lock, flags);
}
EXPORT_SYMBOL_GPL(drain_workqueue);

void workqueue_set_max_active(struct workqueue_struct *wq, int max_active)
{
    unsigned long flags;
    raw_spin_lock_irqsave(&pool_lock, flags);
    if (!(wq->flags & __WQ_ORDERED)) wq->max_active = wq_max_active(max_active);
    raw_spin_unlock_irqrestore(&pool_lock, flags);
    for (unsigned int i = 0; i < smp_cpu_count(); ++i) wake_up_worker(i);
}
EXPORT_SYMBOL_GPL(workqueue_set_max_active);

static bool remove_matching_work(struct list_head *list, struct module *owner,
                                 struct workqueue_struct *wq)
{
    struct work_struct *work;
    list_for_each_entry(work, list, entry) {
        if (owner && work_owner(work) != owner) continue;
        if (wq) {
            struct pool_workqueue *pwq = get_work_pwq(work);
            if ((pwq ? pwq->wq : to_delayed_work(work)->wq) != wq) continue;
        }
        grab_pending(work);
        return true;
    }
    return false;
}

static void cancel_matching_work(struct module *owner, struct workqueue_struct *wq)
{
    for (;;) {
        unsigned long flags;
        raw_spin_lock_irqsave(&pool_lock, flags);
        bool more = remove_matching_work(&delayed_list, owner, wq) ||
                    remove_matching_work(&worklist, owner, wq);
        raw_spin_unlock_irqrestore(&pool_lock, flags);
        if (!more) break;
        cpu_relax();
    }
    wake_up_all(&work_done);
}

void workqueue_cancel_module(struct module *owner)
{
    if (owner) cancel_matching_work(owner, NULL);
}

/** @brief Drain chained work and release owned pools after the final callback. */
void destroy_workqueue(struct workqueue_struct *wq)
{
    if (!wq) return;
    drain_workqueue(wq);
    unsigned long flags;
    raw_spin_lock_irqsave(&pool_lock, flags);
    wq->destroying = true;
    raw_spin_unlock_irqrestore(&pool_lock, flags);
    cancel_matching_work(NULL, wq);
    __flush_workqueue(wq);
    kfree(wq);
}
EXPORT_SYMBOL_GPL(destroy_workqueue);
