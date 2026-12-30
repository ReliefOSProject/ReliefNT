/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/ww_mutex.h>
#include <linux/export.h>
#include <linux/errno.h>
#include <asm/current.h>

/* An aligned task pointer leaves the bottom bit available to interlock
 * uncontended unlocks with arrivals on the wait list. */
#define MUTEX_FLAG_WAITERS 1L

struct mutex_waiter {
    struct list_head list;
    struct task_struct *task;
    struct ww_acquire_ctx *ww_ctx;
    wait_queue_entry_t wait;
    bool granted;
};

/* WW transactions can wound a waiter on another lock. Protect their cross-lock
 * links before taking wait_lock. Ordinary mutexes need only the local lock. */
static DEFINE_RAW_SPINLOCK(ww_graph_lock);

void __mutex_init(struct mutex *lock, const char *name, struct lock_class_key *key)
{
    (void)name;
    (void)key;
    atomic_long_set(&lock->owner, 0);
    raw_spin_lock_init(&lock->wait_lock);
    INIT_LIST_HEAD(&lock->wait_list);
}
EXPORT_SYMBOL(__mutex_init);

bool mutex_is_locked(struct mutex *lock)
{
    return (atomic_long_read(&lock->owner) & ~MUTEX_FLAG_WAITERS) != 0;
}
EXPORT_SYMBOL(mutex_is_locked);

int mutex_trylock(struct mutex *lock)
{
    long empty = 0;
    return __atomic_compare_exchange_n(&lock->owner.counter, &empty, (long)current, false,
                                       __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}
EXPORT_SYMBOL(mutex_trylock);

static void ww_grant(struct ww_mutex *ww, struct ww_acquire_ctx *ctx)
{
    if (!ww) return;
    ww->ctx = ctx;
    if (ctx) {
        ctx->contending_lock = NULL;
        ++ctx->acquired;
    }
}

static bool ww_younger(struct ww_acquire_ctx *a, struct ww_acquire_ctx *b)
{
    return (long)(a->stamp - b->stamp) > 0;
}

static void ww_wound(struct ww_acquire_ctx *ctx)
{
    ctx->wounded = 1;
    if (!ctx->contending_lock) return;
    struct mutex_waiter *w;
    list_for_each_entry(w, &ctx->contending_lock->base.wait_list, list) {
        if (w->ww_ctx != ctx) continue;
        default_wake_function(&w->wait, TASK_NORMAL, 0, NULL);
        break;
    }
}

static int ww_enqueue(struct ww_mutex *ww, struct mutex_waiter *waiter)
{
    struct ww_acquire_ctx *ctx = waiter->ww_ctx;
    struct ww_acquire_ctx *owner = ww->ctx;
    struct list_head *at = &ww->base.wait_list;
    struct mutex_waiter *pos;
    if (owner && ctx->acquired) {
        if (ctx->is_wait_die && ww_younger(ctx, owner)) return -EDEADLK;
        if (!ctx->is_wait_die && ww_younger(owner, ctx)) ww_wound(owner);
    }
    list_for_each_entry(pos, &ww->base.wait_list, list) {
        if (!pos->ww_ctx) continue;
        if (ww_younger(pos->ww_ctx, ctx)) {
            if (at == &ww->base.wait_list) at = &pos->list;
            if (ctx->is_wait_die && pos->ww_ctx->acquired) ww_wound(pos->ww_ctx);
        } else if (ctx->is_wait_die && ctx->acquired) {
            return -EDEADLK;
        }
    }
    ctx->contending_lock = ww;
    list_add_tail(&waiter->list, at);
    return 0;
}

static int __mutex_lock_common(struct mutex *lock, unsigned int state,
                               struct ww_mutex *ww, struct ww_acquire_ctx *ctx, bool try_only)
{
    if (!ww && mutex_trylock(lock)) return 0;
    struct mutex_waiter waiter = { .task = current, .ww_ctx = ctx };
    unsigned long flags;
    int ret = 0;
    init_wait_entry(&waiter.wait, WQ_FLAG_EXCLUSIVE);
    waiter.wait.mode = state;
    if (ww) {
        raw_spin_lock_irqsave(&ww_graph_lock, flags);
        raw_spin_lock(&lock->wait_lock);
    } else {
        raw_spin_lock_irqsave(&lock->wait_lock, flags);
    }
    if (ctx) {
        if (ctx->ww_class != ww->ww_class || ctx->done_acquire) ret = -EINVAL;
        else if (ww->ctx == ctx) ret = -EALREADY;
        else if (!ctx->acquired) ctx->wounded = 0;
        else if (ctx->wounded) ret = -EDEADLK;
        if (ret) goto out;
    }
    if (try_only) {
        if (mutex_trylock(lock)) ww_grant(ww, ctx);
        else ret = -EBUSY;
        goto out;
    }
    long owner = __atomic_fetch_or(&lock->owner.counter, MUTEX_FLAG_WAITERS, __ATOMIC_ACQUIRE);
    if (!owner) {
        atomic_long_set(&lock->owner, (long)waiter.task);
        ww_grant(ww, ctx);
        goto out;
    }
    if (ctx) {
        ret = ww_enqueue(ww, &waiter);
        if (ret) goto clear_waiters;
    } else {
        list_add_tail(&waiter.list, &lock->wait_list);
    }
    for (;;) {
        if (waiter.granted) {
            ret = 0;
            break;
        }
        if (ctx && ctx->wounded && ctx->acquired) ret = -EDEADLK;
        if (signal_pending_state(state, waiter.task)) ret = -EINTR;
        if (ret) {
            if (ctx) ctx->contending_lock = NULL;
            list_del(&waiter.list);
            break;
        }
        __atomic_store_n(&waiter.wait.notified, false, __ATOMIC_RELEASE);
        if (ww) {
            raw_spin_unlock(&lock->wait_lock);
            raw_spin_unlock_irqrestore(&ww_graph_lock, flags);
        } else {
            raw_spin_unlock_irqrestore(&lock->wait_lock, flags);
        }
        long slept = __wait_event_schedule(&waiter.wait, MAX_SCHEDULE_TIMEOUT);
        if (slept < 0) ret = slept;
        if (ww) {
            raw_spin_lock_irqsave(&ww_graph_lock, flags);
            raw_spin_lock(&lock->wait_lock);
        } else {
            raw_spin_lock_irqsave(&lock->wait_lock, flags);
        }
    }
clear_waiters:
    if (list_empty(&lock->wait_list))
        __atomic_fetch_and(&lock->owner.counter, ~MUTEX_FLAG_WAITERS, __ATOMIC_RELAXED);
out:
    if (ww) {
        raw_spin_unlock(&lock->wait_lock);
        raw_spin_unlock_irqrestore(&ww_graph_lock, flags);
    } else {
        raw_spin_unlock_irqrestore(&lock->wait_lock, flags);
    }
    return ret;
}

void mutex_lock(struct mutex *lock)
{
    if (__mutex_lock_common(lock, TASK_UNINTERRUPTIBLE, NULL, NULL, false)) __builtin_trap();
}
EXPORT_SYMBOL(mutex_lock);

void mutex_lock_io(struct mutex *lock)
{
    mutex_lock(lock);
}
EXPORT_SYMBOL(mutex_lock_io);

int mutex_lock_interruptible(struct mutex *lock)
{
    return __mutex_lock_common(lock, TASK_INTERRUPTIBLE, NULL, NULL, false);
}
EXPORT_SYMBOL(mutex_lock_interruptible);

int mutex_lock_killable(struct mutex *lock)
{
    return __mutex_lock_common(lock, TASK_KILLABLE, NULL, NULL, false);
}
EXPORT_SYMBOL(mutex_lock_killable);

static void __mutex_unlock_slowpath(struct mutex *lock, struct ww_mutex *ww)
{
    unsigned long flags;
    raw_spin_lock_irqsave(&lock->wait_lock, flags);
    struct mutex_waiter *w = list_first_entry_or_null(&lock->wait_list, struct mutex_waiter, list);
    long owner = 0;
    if (w) {
        list_del(&w->list);
        w->granted = true;
        ww_grant(ww, w->ww_ctx);
        owner = (long)w->task;
        if (!list_empty(&lock->wait_list)) owner |= MUTEX_FLAG_WAITERS;
    }
    __atomic_store_n(&lock->owner.counter, owner, __ATOMIC_RELEASE);
    if (w) default_wake_function(&w->wait, TASK_NORMAL, 0, NULL);
    raw_spin_unlock_irqrestore(&lock->wait_lock, flags);
}

void mutex_unlock(struct mutex *lock)
{
    long owner = (long)current;
    if (!__atomic_compare_exchange_n(&lock->owner.counter, &owner, 0, false,
                                     __ATOMIC_RELEASE, __ATOMIC_RELAXED))
        __mutex_unlock_slowpath(lock, NULL);
}
EXPORT_SYMBOL(mutex_unlock);

int atomic_dec_and_mutex_lock(atomic_t *cnt, struct mutex *lock)
{
    int old = atomic_read(cnt);
    while (old != 1) {
        int prev = atomic_cmpxchg(cnt, old, old - 1);
        if (prev == old) return 0;
        old = prev;
    }
    mutex_lock(lock);
    if (atomic_dec_and_test(cnt)) return 1;
    mutex_unlock(lock);
    return 0;
}
EXPORT_SYMBOL(atomic_dec_and_mutex_lock);

int ww_mutex_lock(struct ww_mutex *lock, struct ww_acquire_ctx *ctx)
{
    return __mutex_lock_common(&lock->base, TASK_UNINTERRUPTIBLE, lock, ctx, false);
}
EXPORT_SYMBOL(ww_mutex_lock);

int ww_mutex_lock_interruptible(struct ww_mutex *lock, struct ww_acquire_ctx *ctx)
{
    return __mutex_lock_common(&lock->base, TASK_INTERRUPTIBLE, lock, ctx, false);
}
EXPORT_SYMBOL(ww_mutex_lock_interruptible);

int ww_mutex_trylock(struct ww_mutex *lock, struct ww_acquire_ctx *ctx)
{
    return !__mutex_lock_common(&lock->base, TASK_UNINTERRUPTIBLE, lock, ctx, true);
}
EXPORT_SYMBOL(ww_mutex_trylock);

void ww_mutex_unlock(struct ww_mutex *lock)
{
    unsigned long flags;
    raw_spin_lock_irqsave(&ww_graph_lock, flags);
    if (lock->ctx) --lock->ctx->acquired;
    lock->ctx = NULL;
    __mutex_unlock_slowpath(&lock->base, lock);
    raw_spin_unlock_irqrestore(&ww_graph_lock, flags);
}
EXPORT_SYMBOL(ww_mutex_unlock);
