/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _KERNEL_FUTEX_H
#define _KERNEL_FUTEX_H
#include "../locking/rtmutex_common.h"
#include <linux/refcount.h>
#include <linux/futex.h>
#include <linux/plist.h>
#include <linux/spinlock.h>
#include <linux/errno.h>
#include <linux/slab.h>

struct futex_hash_bucket {
    atomic_t waiters;
    spinlock_t lock;
    struct plist_head chain;
};

struct futex_pi_state {
    struct list_head list;
    struct rt_mutex_base pi_mutex;
    struct task_struct *owner;
    refcount_t refcount;
    union futex_key key;
};

struct futex_q {
    struct plist_node list;
    struct task_struct *task;
    spinlock_t *lock_ptr;
    union futex_key key;
    struct futex_pi_state *pi_state;
    struct rt_mutex_waiter *rt_waiter;
    union futex_key *requeue_pi_key;
    u32 bitset;
    atomic_t requeue_state;
};

static inline bool futex_match(const union futex_key *a, const union futex_key *b)
{
    return a->both.ptr == b->both.ptr && a->both.word == b->both.word &&
           a->both.offset == b->both.offset;
}

static inline u32 futex_task_tid(const struct task_struct *task)
{
    return task->pid_ns ? pid_namespace_task_nr(task, task->pid_ns) : task->pid;
}

static inline union futex_key futex_key_init(u64 domain, u64 address)
{
    return (union futex_key){ .both = {
        .ptr = domain, .word = address & ~4095UL, .offset = address & 4095U,
    } };
}

static inline void double_lock_hb(struct futex_hash_bucket *a, struct futex_hash_bucket *b)
{
    if (a == b) spin_lock(&a->lock);
    else if (a < b) { spin_lock(&a->lock); spin_lock(&b->lock); }
    else { spin_lock(&b->lock); spin_lock(&a->lock); }
}

static inline void double_unlock_hb(struct futex_hash_bucket *a, struct futex_hash_bucket *b)
{
    if (a == b) spin_unlock(&a->lock);
    else if (a < b) { spin_unlock(&b->lock); spin_unlock(&a->lock); }
    else { spin_unlock(&a->lock); spin_unlock(&b->lock); }
}

int futex_prepare_user(uint64_t address, uint64_t length, bool writing);
int get_futex_key(u32 __user *uaddr, unsigned int flags, union futex_key *key, bool write);
struct futex_hash_bucket *futex_hash(const union futex_key *key);
bool futex_queue_conflicts_locked(struct futex_hash_bucket *hb, const union futex_key *key, bool pi);
void futex_queue(struct futex_q *q, struct futex_hash_bucket *hb);
void __futex_unqueue(struct futex_q *q);
void futex_unqueue_pi(struct futex_q *q);
bool futex_wake_mark(struct futex_q *q, int result);
int futex_wake_locked(struct futex_hash_bucket *hb, const union futex_key *key, int nr, u32 bitset);
int futex_wake_key(const union futex_key *key, int nr, u32 bitset);
int futex_timeout_read(uint64_t address, uint32_t operation, struct task_futex_timeout *out);
uint64_t futex_timeout_left(const struct task_futex_timeout *timeout);
void futex_timeout_park(const struct task_futex_timeout *timeout, uint64_t left);
int64_t futex_wait_resume(struct task_struct *task);
int64_t futex_wait_multiple(struct task_struct *task, struct futex_q *queues,
                            struct futex_waitv *entries, unsigned int count,
                            const struct task_futex_timeout *timeout);
int64_t futex_pi_syscall(struct task_struct *task, uint64_t address, uint32_t operation, uint64_t timeout);
void futex_pi_robust_exit(struct task_struct *task, uint64_t address, uint32_t *word);
void exit_pi_state_list(struct task_struct *task);
int futex_requeue(const union futex_key *src, const union futex_key *dst, u32 __user *uaddr,
                  int wake, int requeue, const u32 *compare, u32 __user *pi_word);
int futex_proxy_trylock_atomic(struct futex_q *q, struct futex_hash_bucket *hb, u32 __user *word);
#endif
