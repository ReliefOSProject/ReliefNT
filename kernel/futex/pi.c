/* SPDX-License-Identifier: Apache-2.0 */
#include "futex.h"
#include "../sched/internal.h"
#include <reliefnt/mm.h>
#include <reliefnt/page_cache.h>
#include <reliefnt/usercopy.h>

extern void page_cache_note_write(uint64_t physical) __attribute__((weak));

static struct futex_pi_state *lookup_pi_state(struct futex_hash_bucket *hb,
                                              const union futex_key *key)
{
    struct futex_q *q;
    plist_for_each_entry(q, &hb->chain, list)
        if (futex_match(&q->key, key)) return q->pi_state;
    return NULL;
}

/* The bucket lock protects the state lifetime. The owner's pi_lock also
 * protects the list walked on exit, which can span unrelated buckets. */
static void pi_state_update_owner(struct futex_pi_state *ps, struct task_struct *task)
{
    if (ps->owner) {
        raw_spin_lock(&ps->owner->pi_lock);
        list_del_init(&ps->list);
        raw_spin_unlock(&ps->owner->pi_lock);
    }
    ps->owner = task;
    if (task) {
        raw_spin_lock(&task->pi_lock);
        list_add_tail(&ps->list, &task->pi_state_list);
        raw_spin_unlock(&task->pi_lock);
    }
}

static void put_pi_state(struct futex_pi_state *ps)
{
    if (!refcount_dec_and_test(&ps->refcount)) return;
    pi_state_update_owner(ps, NULL);
    rt_mutex_proxy_unlock(&ps->pi_mutex);
    if (!ps->key.both.ptr) mm_free_pages(ps->key.both.word, 1);
    kfree(ps);
}

void futex_unqueue_pi(struct futex_q *q)
{
    struct futex_pi_state *ps = q->pi_state;
    rt_mutex_cleanup_proxy_lock(&ps->pi_mutex, q->rt_waiter);
    q->pi_state = NULL;
    put_pi_state(ps);
}

static int attach_to_pi_owner(struct futex_hash_bucket *hb, const union futex_key *key,
                              struct futex_q *q, struct task_struct *owner)
{
    struct futex_pi_state *ps = lookup_pi_state(hb, key);
    if (ps) {
        if (ps->owner != owner) return -EINVAL;
        refcount_inc(&ps->refcount);
    } else {
        ps = kzalloc(sizeof(*ps), GFP_ATOMIC);
        if (!ps) return -ENOMEM;
        refcount_set(&ps->refcount, 1);
        ps->key = *key;
        if (!key->both.ptr) mm_retain_page(key->both.word);
        rt_mutex_init_proxy_locked(&ps->pi_mutex, owner);
        pi_state_update_owner(ps, owner);
    }
    int ret = rt_mutex_start_proxy_lock(&ps->pi_mutex, q->rt_waiter, q->task);
    if (ret) put_pi_state(ps);
    else q->pi_state = ps;
    return ret;
}

/* Return one for immediate ownership, zero for a queued proxy, or -errno. */
int futex_proxy_trylock_atomic(struct futex_q *q, struct futex_hash_bucket *hb, u32 __user *word)
{
    struct task_struct *task = q->task;
    union futex_key *key = q->requeue_pi_key ?: &q->key;
    if (futex_queue_conflicts_locked(hb, key, true)) return -EINVAL;
    u32 old = __atomic_load_n(word, __ATOMIC_SEQ_CST);
    for (;;) {
        u32 tid = old & FUTEX_TID_MASK;
        if (tid == futex_task_tid(task)) return -EDEADLK;
        if (!tid) {
            if (lookup_pi_state(hb, key)) return -EINVAL;
            u32 value = (old & FUTEX_OWNER_DIED) | futex_task_tid(task);
            if (q->requeue_pi_key) value |= FUTEX_WAITERS;
            if (__atomic_compare_exchange_n(word, &old, value, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
                return 1;
            continue;
        }
        struct task_struct *owner = pid_namespace_find_task(task->pid_ns, tid, true);
        if (!owner || owner->state == TASK_EXITED || READ_ONCE(owner->futex_state) == FUTEX_STATE_DEAD)
            return -ESRCH;
        if (owner->kind != TASK_KIND_USER) return -EPERM;
        if (READ_ONCE(owner->futex_state) == FUTEX_STATE_EXITING) return -EAGAIN;
        if (!q->rt_waiter) return -EAGAIN;
        if (!futex_timeout_left(&task->futex_timeout)) return -ETIMEDOUT;
        u32 value = old | FUTEX_WAITERS;
        if (!__atomic_compare_exchange_n(word, &old, value, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            continue;
        return attach_to_pi_owner(hb, key, q, owner);
    }
}

/* Reserve the highest-priority live proxy while publishing its virtual TID.
 * The run queue lock prevents changes to the PI tree between the compare and
 * the transfer. Release it before waking the new owner or dropping a ref. */
static int wake_futex_pi(struct futex_hash_bucket *hb, const union futex_key *key,
                         u32 *word, struct task_struct *task, bool died)
{
    struct futex_q *q, *next;
    u32 old = __atomic_load_n(word, __ATOMIC_SEQ_CST);
    if ((old & FUTEX_TID_MASK) != futex_task_tid(task)) return -EPERM;
    plist_for_each_entry_safe(q, next, &hb->chain, list) {
        if (!futex_match(&q->key, key)) continue;
        if (!q->pi_state || q->pi_state->owner != task) return -EINVAL;
        if (!futex_timeout_left(&q->task->futex_timeout)) futex_wake_mark(q, -ETIMEDOUT);
    }
    struct futex_pi_state *ps = lookup_pi_state(hb, key);
    u32 value = died ? FUTEX_OWNER_DIED : 0;
    raw_spin_lock(&scheduler_lock);
    struct rt_mutex_waiter *top = ps ? rt_mutex_top_waiter(&ps->pi_mutex) : NULL;
    if (top) value |= FUTEX_WAITERS | futex_task_tid(top->task);
    if (!__atomic_compare_exchange_n(word, &old, value, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
        raw_spin_unlock(&scheduler_lock);
        return -EAGAIN;
    }
    if (top) {
        __rt_mutex_futex_unlock(&ps->pi_mutex);
        pi_state_update_owner(ps, top->task);
    }
    raw_spin_unlock(&scheduler_lock);
    if (top) futex_wake_mark(top->task->futex_q, 0);
    return 0;
}

int64_t futex_pi_syscall(struct task_struct *task, u64 address, u32 operation, u64 timeout)
{
    unsigned int op = operation & FUTEX_CMD_MASK;
    bool locking = op == FUTEX_LOCK_PI || op == FUTEX_LOCK_PI2;
    struct task_futex_timeout deadline = {};
    union futex_key key;
    unsigned long flags;
    struct futex_q *q = NULL;
    u32 __user *word = (u32 __user *)(uintptr_t)address;
    if ((operation & FUTEX_CLOCK_REALTIME) && op != FUTEX_LOCK_PI2) return -ENOSYS;
    if (locking && task->futex_q) return futex_wait_resume(task);
    int ret;
    if (locking) {
        u32 clock = op == FUTEX_LOCK_PI ? operation | FUTEX_CLOCK_REALTIME : operation;
        ret = futex_timeout_read(timeout, clock, &deadline);
        if (ret) return ret;
    }
    ret = get_futex_key(word, operation, &key, true);
    if (ret) return ret;
    struct futex_hash_bucket *hb = futex_hash(&key);
    if (op != FUTEX_UNLOCK_PI) {
        q = kzalloc(sizeof(*q), GFP_KERNEL);
        if (!q) return -ENOMEM;
        q->task = task;
        q->key = key;
        q->bitset = FUTEX_BITSET_MATCH_ANY;
        if (locking) {
            q->rt_waiter = kzalloc(sizeof(*q->rt_waiter), GFP_KERNEL);
            if (!q->rt_waiter) {
                kfree(q);
                return -ENOMEM;
            }
        }
    }
    spin_lock_irqsave(&hb->lock, flags);
    if (!q) {
        ret = wake_futex_pi(hb, &key, word, task, false);
    } else {
        task->futex_timeout = deadline;
        ret = futex_proxy_trylock_atomic(q, hb, word);
        if (!ret) {
            task->futex_pi = true;
            task->futex_q = q;
            task->futex_result = -EINPROGRESS;
            task->futex_waitv_count = 1;
            futex_queue(q, hb);
            u64 left = futex_timeout_left(&deadline);
            if (left) futex_timeout_park(&deadline, left);
            else sched_mark_ready(task->pid);
            ret = KERNEL_SYSCALL_BLOCKED;
            q = NULL;
        } else {
            task->futex_timeout = (struct task_futex_timeout){0};
            if (ret == 1) ret = 0;
        }
    }
    spin_unlock_irqrestore(&hb->lock, flags);
    if (q) {
        kfree(q->rt_waiter);
        kfree(q);
    }
    if ((!ret || ret == KERNEL_SYSCALL_BLOCKED) && page_cache_note_write)
        page_cache_note_write(address_space_user_page_phys(sched_task_as(task), address));
    return ret;
}

void futex_pi_robust_exit(struct task_struct *task, u64 address, u32 *word)
{
    u64 physical = address_space_user_page_phys(sched_task_as(task), address);
    union futex_key shared = futex_key_init(0, physical + (address & 4095));
    union futex_key private = futex_key_init(sched_task_as(task)->cr3, address);
    struct futex_hash_bucket *a = futex_hash(&private), *b = futex_hash(&shared);
    unsigned long flags;
    local_irq_save(flags);
    double_lock_hb(a, b);
    int ret = lookup_pi_state(b, &shared) ? wake_futex_pi(b, &shared, word, task, true) :
                                           wake_futex_pi(a, &private, word, task, true);
    double_unlock_hb(a, b);
    local_irq_restore(flags);
    if (!ret && page_cache_note_write) page_cache_note_write(physical);
}

void exit_pi_state_list(struct task_struct *task)
{
    unsigned long flags;
    for (;;) {
        raw_spin_lock_irqsave(&task->pi_lock, flags);
        struct futex_pi_state *ps = list_first_entry_or_null(&task->pi_state_list,
                                                              struct futex_pi_state, list);
        if (!ps) {
            raw_spin_unlock_irqrestore(&task->pi_lock, flags);
            return;
        }
        union futex_key key = ps->key;
        raw_spin_unlock_irqrestore(&task->pi_lock, flags);
        struct futex_hash_bucket *hb = futex_hash(&key);
        spin_lock_irqsave(&hb->lock, flags);
        struct futex_q *q, *next;
        plist_for_each_entry_safe(q, next, &hb->chain, list)
            if (q->pi_state && q->pi_state->owner == task && futex_match(&q->key, &key))
                futex_wake_mark(q, -ESRCH);
        spin_unlock_irqrestore(&hb->lock, flags);
    }
}
