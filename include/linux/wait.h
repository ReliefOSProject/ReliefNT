/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_WAIT_H
#define RELIEFNT_LINUX_WAIT_H
#include <linux/list.h>
#include <linux/spinlock.h>
#include <linux/sched/signal.h>
#include <uapi/linux/wait.h>

typedef struct wait_queue_entry wait_queue_entry_t;
typedef int (*wait_queue_func_t)(struct wait_queue_entry *, unsigned int, int, void *);
#define WQ_FLAG_EXCLUSIVE 0x01
#define WQ_FLAG_WOKEN     0x02
#define WQ_FLAG_CUSTOM    0x04
#define WQ_FLAG_DONE      0x08
#define WQ_FLAG_PRIORITY  0x10

struct wait_queue_entry {
    unsigned int flags;
    void *private;
    wait_queue_func_t func;
    struct list_head entry;
    struct kthread *thread;
    unsigned int mode;
    bool notified;
};
typedef struct wait_queue_head {
    spinlock_t lock;
    struct list_head head;
} wait_queue_head_t;

#define __WAIT_QUEUE_HEAD_INITIALIZER(name) { \
    .lock = __SPIN_LOCK_UNLOCKED((name).lock), .head = LIST_HEAD_INIT((name).head) }
#define DECLARE_WAIT_QUEUE_HEAD(name) wait_queue_head_t name = __WAIT_QUEUE_HEAD_INITIALIZER(name)
#define DECLARE_WAIT_QUEUE_HEAD_ONSTACK(name) DECLARE_WAIT_QUEUE_HEAD(name)
#define DECLARE_WAITQUEUE(name, task) wait_queue_entry_t name = { \
    .private = (task), .func = default_wake_function, .entry = LIST_HEAD_INIT((name).entry) }
#define DEFINE_WAIT_FUNC(name, fn) wait_queue_entry_t name = { \
    .private = sched_current_task(), .func = (fn), .entry = LIST_HEAD_INIT((name).entry) }
#define DEFINE_WAIT(name) DEFINE_WAIT_FUNC(name, autoremove_wake_function)

static inline void init_waitqueue_head(wait_queue_head_t *head)
{
    spin_lock_init(&head->lock);
    INIT_LIST_HEAD(&head->head);
}
static inline void init_waitqueue_func_entry(wait_queue_entry_t *entry, wait_queue_func_t func)
{
    *entry = (wait_queue_entry_t){ .func = func };
    INIT_LIST_HEAD(&entry->entry);
}
int default_wake_function(wait_queue_entry_t *entry, unsigned int mode, int sync, void *key);
int autoremove_wake_function(wait_queue_entry_t *entry, unsigned int mode, int sync, void *key);
static inline void init_waitqueue_entry(wait_queue_entry_t *entry, struct task_struct *task)
{
    init_waitqueue_func_entry(entry, default_wake_function);
    entry->private = task;
}
static inline int waitqueue_active(wait_queue_head_t *head)
{
    return __atomic_load_n(&head->head.next, __ATOMIC_ACQUIRE) != &head->head;
}
static inline int wq_has_sleeper(wait_queue_head_t *head)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return waitqueue_active(head);
}
void init_wait_entry(wait_queue_entry_t *entry, int flags);
void add_wait_queue(wait_queue_head_t *head, wait_queue_entry_t *entry);
void add_wait_queue_exclusive(wait_queue_head_t *head, wait_queue_entry_t *entry);
void add_wait_queue_priority(wait_queue_head_t *head, wait_queue_entry_t *entry);
void remove_wait_queue(wait_queue_head_t *head, wait_queue_entry_t *entry);
void prepare_to_wait(wait_queue_head_t *head, wait_queue_entry_t *entry, int state);
void prepare_to_wait_exclusive(wait_queue_head_t *head, wait_queue_entry_t *entry, int state);
long prepare_to_wait_event(wait_queue_head_t *head, wait_queue_entry_t *entry, int state);
void finish_wait(wait_queue_head_t *head, wait_queue_entry_t *entry);
int __wake_up(wait_queue_head_t *head, unsigned int mode, int nr, void *key);
long __wait_event_schedule(wait_queue_entry_t *entry, long timeout);

#define wake_up(q) __wake_up((q), TASK_NORMAL, 1, NULL)
#define wake_up_nr(q, n) __wake_up((q), TASK_NORMAL, (n), NULL)
#define wake_up_all(q) __wake_up((q), TASK_NORMAL, 0, NULL)
#define wake_up_interruptible(q) __wake_up((q), TASK_INTERRUPTIBLE, 1, NULL)
#define wake_up_interruptible_nr(q, n) __wake_up((q), TASK_INTERRUPTIBLE, (n), NULL)
#define wake_up_interruptible_all(q) __wake_up((q), TASK_INTERRUPTIBLE, 0, NULL)
#define wake_up_poll(q, events) __wake_up((q), TASK_NORMAL, 1, (void *)(uintptr_t)(events))
#define wake_up_interruptible_poll(q, events) \
    __wake_up((q), TASK_INTERRUPTIBLE, 1, (void *)(uintptr_t)(events))

/* Publish the waiter before the decisive condition read. A true condition
 * wins both signal and timeout races, including an initial zero timeout. */
#define __relief_wait_event(q, condition, state, exclusive, timeout) ({ \
    long __left = (timeout); \
    if (condition) { \
        if (!__left) __left = 1; \
    } else if (__left > 0) { \
        wait_queue_entry_t __waiter; \
        init_wait_entry(&__waiter, (exclusive) ? WQ_FLAG_EXCLUSIVE : 0); \
        for (;;) { \
            long __intr = prepare_to_wait_event(&(q), &__waiter, (state)); \
            if (condition) { if (!__left) __left = 1; break; } \
            if (!__left) break; \
            if (__intr) { __left = __intr; break; } \
            __left = __wait_event_schedule(&__waiter, __left); \
            if (__left < 0) break; \
        } \
        finish_wait(&(q), &__waiter); \
    } \
    __left; \
})
#define wait_event_timeout(q, cond, ticks) \
    __relief_wait_event(q, cond, TASK_UNINTERRUPTIBLE, 0, ticks)
#define wait_event_interruptible_timeout(q, cond, ticks) \
    __relief_wait_event(q, cond, TASK_INTERRUPTIBLE, 0, ticks)
#define wait_event_killable_timeout(q, cond, ticks) \
    __relief_wait_event(q, cond, TASK_KILLABLE, 0, ticks)
#define __relief_wait_forever(q, cond, state, exclusive) ({ \
    long __rc = __relief_wait_event(q, cond, state, exclusive, MAX_SCHEDULE_TIMEOUT); \
    (int)(__rc < 0 ? __rc : 0); \
})
#define wait_event(q, cond) do { \
    if (__relief_wait_forever(q, cond, TASK_UNINTERRUPTIBLE, 0)) __builtin_trap(); \
} while (0)
#define wait_event_interruptible(q, cond) __relief_wait_forever(q, cond, TASK_INTERRUPTIBLE, 0)
#define wait_event_killable(q, cond) __relief_wait_forever(q, cond, TASK_KILLABLE, 0)
#define wait_event_interruptible_exclusive(q, cond) \
    __relief_wait_forever(q, cond, TASK_INTERRUPTIBLE, 1)
#endif
