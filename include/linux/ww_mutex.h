/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_WW_MUTEX_H
#define _LINUX_WW_MUTEX_H
#include <linux/atomic.h>
#include <linux/mutex.h>
#include <linux/sched.h>

struct ww_class {
    atomic_long_t stamp;
    const char *acquire_name, *mutex_name;
    unsigned int is_wait_die;
};
struct ww_acquire_ctx {
    struct task_struct *task;
    unsigned long stamp;
    unsigned int acquired;
    unsigned short wounded, is_wait_die;
    unsigned int done_acquire;
    struct ww_class *ww_class;
    struct ww_mutex *contending_lock;
};
struct ww_mutex {
    struct mutex base;
    struct ww_acquire_ctx *ctx;
    struct ww_class *ww_class;
};

#define __WW_CLASS_INITIALIZER(name, wd) { .stamp = ATOMIC_LONG_INIT(0), \
    .acquire_name = #name "_acquire", .mutex_name = #name "_mutex", .is_wait_die = (wd) }
#define DEFINE_WD_CLASS(name) struct ww_class name = __WW_CLASS_INITIALIZER(name, 1)
#define DEFINE_WW_CLASS(name) struct ww_class name = __WW_CLASS_INITIALIZER(name, 0)

static inline void ww_mutex_init(struct ww_mutex *lock, struct ww_class *class)
{
    mutex_init(&lock->base);
    lock->ctx = NULL;
    lock->ww_class = class;
}
static inline void ww_acquire_init(struct ww_acquire_ctx *ctx, struct ww_class *class)
{
    *ctx = (struct ww_acquire_ctx){
        .task = sched_current_task(), .stamp = atomic_long_inc_return(&class->stamp),
        .is_wait_die = class->is_wait_die, .ww_class = class,
    };
}
static inline void ww_acquire_done(struct ww_acquire_ctx *ctx) { ctx->done_acquire = 1; }
static inline void ww_acquire_fini(struct ww_acquire_ctx *ctx) { ctx->task = NULL; }
int ww_mutex_lock(struct ww_mutex *lock, struct ww_acquire_ctx *ctx);
int ww_mutex_lock_interruptible(struct ww_mutex *lock, struct ww_acquire_ctx *ctx);
int ww_mutex_trylock(struct ww_mutex *lock, struct ww_acquire_ctx *ctx);
void ww_mutex_unlock(struct ww_mutex *lock);
static inline void ww_mutex_lock_slow(struct ww_mutex *lock, struct ww_acquire_ctx *ctx)
{
    (void)ww_mutex_lock(lock, ctx);
}
static inline int ww_mutex_lock_slow_interruptible(struct ww_mutex *lock, struct ww_acquire_ctx *ctx)
{
    return ww_mutex_lock_interruptible(lock, ctx);
}
static inline void ww_mutex_destroy(struct ww_mutex *lock) { mutex_destroy(&lock->base); }
static inline bool ww_mutex_is_locked(struct ww_mutex *lock) { return mutex_is_locked(&lock->base); }
#endif
