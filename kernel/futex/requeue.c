/* SPDX-License-Identifier: Apache-2.0 */
#include "futex.h"

static void requeue_futex(struct futex_q *q, struct futex_hash_bucket *src,
                          struct futex_hash_bucket *dst, const union futex_key *key)
{
    if (src != dst) {
        plist_del(&q->list, &src->chain);
        atomic_dec(&src->waiters);
        atomic_inc(&dst->waiters);
        plist_add(&q->list, &dst->chain);
        __atomic_store_n(&q->lock_ptr, &dst->lock, __ATOMIC_RELEASE);
    }
    q->key = *key;
}

/* Both keys have been faulted in before taking locks. The first PI waiter
 * gets a chance to acquire the destination word directly. Subsequent ones
 * donate their priority through the new owner's proxy mutex. */
int futex_requeue(const union futex_key *src, const union futex_key *dst, u32 __user *uaddr,
                  int wake, int requeue, const u32 *compare, u32 __user *pi_word)
{
    if (wake < 0 || requeue < 0) return -EINVAL;
    if (pi_word && (wake != 1 || futex_match(src, dst))) return -EINVAL;
    struct futex_hash_bucket *a = futex_hash(src), *b = futex_hash(dst);
    struct futex_q *q, *next;
    unsigned long flags;
    int ret = 0;
    local_irq_save(flags);
    double_lock_hb(a, b);
    if (compare && __atomic_load_n(uaddr, __ATOMIC_SEQ_CST) != *compare) {
        ret = -EAGAIN;
        goto out;
    }
    if (futex_queue_conflicts_locked(a, src, false) || futex_queue_conflicts_locked(b, dst, !!pi_word)) {
        ret = -EINVAL;
        goto out;
    }
    plist_for_each_entry_safe(q, next, &a->chain, list) {
        if (ret >= wake && ret - wake >= requeue) break;
        if (!futex_match(&q->key, src)) continue;
        if (!!q->rt_waiter != !!pi_word ||
            (pi_word && (!q->requeue_pi_key || !futex_match(q->requeue_pi_key, dst)))) {
            ret = -EINVAL;
            break;
        }
        if (!futex_timeout_left(&q->task->futex_timeout)) continue;
        if (pi_word) {
            int acquired = futex_proxy_trylock_atomic(q, b, pi_word);
            if (acquired < 0) {
                ret = acquired;
                break;
            }
            q->task->futex_pi = true;
            if (acquired) {
                if (futex_wake_mark(q, 0)) ++ret;
                continue;
            }
        } else if (ret < wake) {
            if (futex_wake_mark(q, q - q->task->futex_q)) ++ret;
            continue;
        }
        requeue_futex(q, a, b, dst);
        ++ret;
    }
out:
    double_unlock_hb(a, b);
    local_irq_restore(flags);
    return ret;
}
