/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/spinlock.h>
#include <reliefnt/sched.h>
#include <reliefnt/usercopy.h>
#include <reliefnt/time.h>
#include <reliefnt/mm.h>
#include <reliefnt/page_cache.h>
#include <reliefnt/swap.h>
#include <reliefnt/syscall_internal.h>
#include <reliefos/system_abi.h>
#include <linux/futex.h>
#include <linux/errno.h>
#include <linux/time.h>
#include "futex.h"

static int atomic_wake_op(uint64_t address, uint32_t encoded)
{
    uint32_t op = (encoded >> 28) & 7;
    int32_t argument = (int32_t)(encoded << 8) >> 20;
    int32_t comparison = (int32_t)(encoded << 20) >> 20;
    /* Linux v6.12 masks even out-of-range shift counts instead of rejecting them. */
    if (encoded & ((uint32_t)FUTEX_OP_OPARG_SHIFT << 28)) argument = (int32_t)(1U << (argument & 31));
    uint32_t *word = (uint32_t *)(uintptr_t)address;
    int32_t old;
    switch (op) {
    case FUTEX_OP_SET: old = (int32_t)__atomic_exchange_n(word, (uint32_t)argument, __ATOMIC_SEQ_CST); break;
    case FUTEX_OP_ADD: old = (int32_t)__atomic_fetch_add(word, (uint32_t)argument, __ATOMIC_SEQ_CST); break;
    case FUTEX_OP_OR: old = (int32_t)__atomic_fetch_or(word, (uint32_t)argument, __ATOMIC_SEQ_CST); break;
    case FUTEX_OP_ANDN: old = (int32_t)__atomic_fetch_and(word, ~(uint32_t)argument, __ATOMIC_SEQ_CST); break;
    case FUTEX_OP_XOR: old = (int32_t)__atomic_fetch_xor(word, (uint32_t)argument, __ATOMIC_SEQ_CST); break;
    default: return -ENOSYS;
    }
    switch ((encoded >> 24) & 15) {
    case FUTEX_OP_CMP_EQ: return old == comparison;
    case FUTEX_OP_CMP_NE: return old != comparison;
    case FUTEX_OP_CMP_LT: return old < comparison;
    case FUTEX_OP_CMP_LE: return old <= comparison;
    case FUTEX_OP_CMP_GT: return old > comparison;
    case FUTEX_OP_CMP_GE: return old >= comparison;
    default: return -ENOSYS;
    }
}

int64_t syscall_futex(uint64_t address, uint64_t operation, uint64_t value,
                      uint64_t timeout, uint64_t address2, uint64_t value3)
{
    struct task_struct *task = sched_current_task();
    uint32_t op = (uint32_t)operation & FUTEX_CMD_MASK;
    union futex_key key, key2;
    u32 __user *word = (u32 __user *)(uintptr_t)address;
    u32 __user *word2 = (u32 __user *)(uintptr_t)address2;
    int ret;
    if (!task) return -ESRCH;
    if (op == FUTEX_LOCK_PI || op == FUTEX_LOCK_PI2 ||
        op == FUTEX_TRYLOCK_PI || op == FUTEX_UNLOCK_PI)
        return futex_pi_syscall(task, address, (uint32_t)operation, timeout);
    if ((operation & FUTEX_CLOCK_REALTIME) &&
        op != FUTEX_WAIT_BITSET && op != FUTEX_WAIT_REQUEUE_PI) return -ENOSYS;
    u32 bitset = op == FUTEX_WAIT_BITSET || op == FUTEX_WAKE_BITSET ? (u32)value3 : FUTEX_BITSET_MATCH_ANY;
    if (!bitset) return -EINVAL;
    switch (op) {
    case FUTEX_WAIT:
    case FUTEX_WAIT_BITSET:
    case FUTEX_WAIT_REQUEUE_PI: {
        if (task->futex_q) return futex_wait_resume(task);
        struct task_futex_timeout deadline;
        ret = futex_timeout_read(timeout, operation, &deadline);
        if (ret) return ret;
        ret = get_futex_key(word, operation, &key, false);
        if (ret) return ret;
        if (op == FUTEX_WAIT_REQUEUE_PI) {
            ret = get_futex_key(word2, operation, &key2, true);
            if (ret) return ret;
            if (futex_match(&key, &key2)) return -EINVAL;
        }
        struct futex_q *q = kzalloc(sizeof(*q), GFP_KERNEL);
        if (!q) return -ENOMEM;
        q->key = key;
        q->bitset = bitset;
        if (op == FUTEX_WAIT_REQUEUE_PI) {
            q->rt_waiter = kzalloc(sizeof(*q->rt_waiter), GFP_KERNEL);
            q->requeue_pi_key = kmemdup(&key2, sizeof(key2), GFP_KERNEL);
            if (!q->rt_waiter || !q->requeue_pi_key) {
                kfree(q->requeue_pi_key);
                kfree(q->rt_waiter);
                kfree(q);
                return -ENOMEM;
            }
        }
        struct futex_waitv entry = { .val = (u32)value, .uaddr = address };
        int64_t result = futex_wait_multiple(task, q, &entry, 1, &deadline);
        if (result != KERNEL_SYSCALL_BLOCKED) {
            kfree(q->requeue_pi_key);
            kfree(q->rt_waiter);
            kfree(q);
        }
        return result;
    }
    case FUTEX_WAKE:
    case FUTEX_WAKE_BITSET:
        ret = get_futex_key(word, operation, &key, false);
        if (ret) return ret;
        return futex_wake_key(&key, (int)value > 0 ? (int)value : 1, bitset);
    case FUTEX_REQUEUE:
    case FUTEX_CMP_REQUEUE:
    case FUTEX_CMP_REQUEUE_PI: {
        if ((int)value < 0 || (int)timeout < 0) return -EINVAL;
        ret = get_futex_key(word, operation, &key, false);
        if (ret) return ret;
        ret = get_futex_key(word2, operation, &key2, op == FUTEX_CMP_REQUEUE_PI);
        if (ret) return ret;
        u32 compare = value3;
        return futex_requeue(&key, &key2, word, value, timeout,
                             op == FUTEX_REQUEUE ? NULL : &compare,
                             op == FUTEX_CMP_REQUEUE_PI ? word2 : NULL);
    }
    case FUTEX_WAKE_OP: {
        ret = get_futex_key(word, operation, &key, false);
        if (ret) return ret;
        ret = get_futex_key(word2, operation, &key2, true);
        if (ret) return ret;
        struct futex_hash_bucket *a = futex_hash(&key), *b = futex_hash(&key2);
        unsigned long flags;
        local_irq_save(flags);
        double_lock_hb(a, b);
        ret = atomic_wake_op(address2, value3);
        if (ret >= 0) {
            int matched = ret;
            ret = futex_wake_locked(a, &key, (int)value > 0 ? (int)value : 1, bitset);
            if (matched && ret >= 0) {
                int more = futex_wake_locked(b, &key2, (int)timeout > 0 ? (int)timeout : 1, bitset);
                ret = more < 0 ? more : ret + more;
            }
        }
        double_unlock_hb(a, b);
        local_irq_restore(flags);
        return ret;
    }
    default:
        return -ENOSYS;
    }
}

/**
 * @brief Translate the Linux 6.12 supported futex2 flags to queue flags.
 * @param value Native unsigned-int flags; only U32 and PRIVATE are supported by Linux.
 * @param operation Output classic queue flags.
 * @return Zero or -EINVAL for unsupported size/flags.
 */
static int futex2_flags(uint32_t value, uint32_t *operation)
{
    if (value & ~(FUTEX2_SIZE_MASK | FUTEX2_PRIVATE))
        return -EINVAL;
    if ((value & FUTEX2_SIZE_MASK) != FUTEX2_SIZE_U32)
        return -EINVAL;
    *operation = (value & FUTEX2_PRIVATE) ? FUTEX_PRIVATE_FLAG : 0;
    return 0;
}

/**
 * @brief Wake matching futex_waiters, preserving futex2's strict zero-count behavior.
 * @param address Aligned user futex address; validated even for count zero.
 * @param mask Native unsigned-long mask, restricted to nonzero U32.
 * @param count Native int wake limit (negative counts wake one, as in Linux 6.12).
 * @param flags Native unsigned-int futex2 flags.
 * @return Woken count or negative errno.
 */
int64_t syscall_futex_wake2(uint64_t address, uint64_t mask, uint64_t count,
                            uint64_t flags)
{
    uint32_t operation;
    int ret = futex2_flags(flags, &operation);
    if (ret) return ret;
    if (mask > UINT32_MAX || !mask) return -EINVAL;
    struct task_struct *task = sched_current_task();
    union futex_key key;
    if (!task) return -ESRCH;
    ret = get_futex_key((u32 __user *)(uintptr_t)address, operation, &key, false);
    if (ret) return ret;
    return futex_wake_key(&key, (int)count < 0 ? 1 : (int)count, mask);
}

/**
 * @brief Wait with a futex2 mask and optional absolute Linux clock deadline.
 * @param address Aligned user futex address.
 * @param value Expected U32 value carried in a native unsigned long.
 * @param mask Nonzero U32 wake mask carried in a native unsigned long.
 * @param flags Native unsigned-int futex2 flags.
 * @param timeout Optional user __kernel_timespec pointer; never modified.
 * @param clockid Native clockid_t; ignored without a timeout.
 * @return Zero, negative errno, or KERNEL_SYSCALL_BLOCKED while queued.
 */
int64_t syscall_futex_wait2(uint64_t address, uint64_t value, uint64_t mask,
                            uint64_t flags, uint64_t timeout, uint64_t clockid)
{
    uint32_t operation;
    int ret = futex2_flags(flags, &operation);
    if (ret) return ret;
    if (value > UINT32_MAX || mask > UINT32_MAX) return -EINVAL;
    if (timeout) {
        int32_t clock = (int32_t)clockid;
        if (clock != LINUX_CLOCK_REALTIME && clock != LINUX_CLOCK_MONOTONIC)
            return -EINVAL;
        if (clock == LINUX_CLOCK_REALTIME) operation |= FUTEX_CLOCK_REALTIME;
        struct task_struct *task = sched_current_task();
        if (!task || !task->futex_q) {
            struct task_futex_timeout deadline;
            ret = futex_timeout_read(timeout, FUTEX_WAIT_BITSET | operation, &deadline);
            if (ret) return ret;
        }
    }
    return syscall_futex(address, FUTEX_WAIT_BITSET | operation, value, timeout, 0, mask);
}

/**
 * @brief Copy and validate one futex_waitv descriptor before deriving queue keys.
 * @param address User descriptor address.
 * @param waiter Output snapshot, owned by the caller.
 * @param operation Output classic queue flags.
 * @return Zero, -EFAULT for inaccessible input, or -EINVAL for invalid fields.
 */
static int futex2_waiter(uint64_t address, struct futex_waitv *waiter, uint32_t *operation)
{
    int prep = futex_prepare_user(address, sizeof(*waiter), false);
    if (prep) return prep;
    if (!user_range_ok(address, sizeof(*waiter))) return -EFAULT;
    __builtin_memcpy(waiter, (const void *)(uintptr_t)address, sizeof(*waiter));
    if (waiter->__reserved || waiter->val > UINT32_MAX)
        return -EINVAL;
    return futex2_flags(waiter->flags, operation);
}

/**
 * @brief Atomically compare, wake, and move futex_waiters between independent futex keys.
 * @param waiters_ptr User array of exactly two futex_waitv descriptors.
 * @param flags Native unsigned-int reserved flags, must be zero.
 * @param wake_count Native nonnegative int wake limit.
 * @param requeue_count Native nonnegative int requeue limit.
 * @return Total woken/moved or negative errno without queue changes on validation failure.
 */
int64_t syscall_futex_requeue2(uint64_t waiters_ptr, uint64_t flags,
                               uint64_t wake_count, uint64_t requeue_count)
{
    struct futex_waitv entries[2];
    uint32_t source_op, destination_op;
    if ((uint32_t)flags || !waiters_ptr) return -EINVAL;
    int ret = futex2_waiter(waiters_ptr, &entries[0], &source_op);
    if (ret) return ret;
    ret = futex2_waiter(waiters_ptr + sizeof(entries[0]), &entries[1], &destination_op);
    if (ret) return ret;
    wake_count = (uint32_t)wake_count;
    requeue_count = (uint32_t)requeue_count;
    if ((int32_t)wake_count < 0 || (int32_t)requeue_count < 0) return -EINVAL;
    union futex_key src, dst;
    u32 __user *word = (u32 __user *)(uintptr_t)entries[0].uaddr;
    ret = get_futex_key(word, source_op, &src, false);
    if (ret) return ret;
    ret = get_futex_key((u32 __user *)(uintptr_t)entries[1].uaddr, destination_op, &dst, false);
    if (ret) return ret;
    u32 compare = entries[0].val;
    return futex_requeue(&src, &dst, word, wake_count, requeue_count, &compare, NULL);
}

int64_t syscall_futex_waitv(uint64_t waiters_ptr, uint64_t count, uint64_t flags,
                            uint64_t timeout, uint64_t clockid)
{
    struct task_struct *task = sched_current_task();
    struct futex_waitv entries[FUTEX_WAITV_MAX];
    struct task_futex_timeout deadline;
    u32 operation = FUTEX_WAIT_BITSET;
    if (!task) return -ESRCH;
    if (flags || !count || count > FUTEX_WAITV_MAX) return -EINVAL;
    if (task->futex_q) return futex_wait_resume(task);
    if (timeout) {
        if (clockid != LINUX_CLOCK_MONOTONIC && clockid != LINUX_CLOCK_REALTIME) return -EINVAL;
        if (clockid == LINUX_CLOCK_REALTIME) operation |= FUTEX_CLOCK_REALTIME;
    }
    int64_t ret = futex_timeout_read(timeout, operation, &deadline);
    if (ret) return ret;
    size_t bytes = count * sizeof(*entries);
    ret = futex_prepare_user(waiters_ptr, bytes, false);
    if (ret) return ret;
    if (!user_range_ok(waiters_ptr, bytes)) return -EFAULT;
    __builtin_memcpy(entries, (const void *)(uintptr_t)waiters_ptr, bytes);
    struct futex_q *queues = kcalloc(count, sizeof(*queues), GFP_KERNEL);
    if (!queues) return -ENOMEM;
    for (unsigned int i = 0; i < count; ++i) {
        u32 op;
        ret = -EINVAL;
        if (entries[i].__reserved || entries[i].val > UINT32_MAX ||
            futex2_flags(entries[i].flags, &op)) goto free;
        ret = get_futex_key((u32 __user *)(uintptr_t)entries[i].uaddr, op, &queues[i].key, false);
        if (ret) goto free;
        queues[i].bitset = FUTEX_BITSET_MATCH_ANY;
    }
    ret = futex_wait_multiple(task, queues, entries, count, &deadline);
    if (ret == KERNEL_SYSCALL_BLOCKED) return ret;
free:
    kfree(queues);
    return ret;
}
