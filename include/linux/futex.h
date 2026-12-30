/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_FUTEX_H
#define _LINUX_FUTEX_H
#include <uapi/linux/futex.h>
#include <reliefnt/types.h>

struct task_struct;
struct mm_struct;
#define FUT_OFF_INODE 1
#define FUT_OFF_MMSHARED 2
union futex_key {
    struct { __u64 i_seq; unsigned long pgoff; unsigned int offset; } shared;
    struct {
        union { struct mm_struct *mm; __u64 __tmp; };
        unsigned long address;
        unsigned int offset;
    } private;
    struct { __u64 ptr; unsigned long word; unsigned int offset; } both;
};
#define FUTEX_KEY_INIT ((union futex_key){ .both = {0} })
enum { FUTEX_STATE_OK, FUTEX_STATE_EXITING, FUTEX_STATE_DEAD };
/* Internal scheduler result, never exposed as a Linux errno. */
#define KERNEL_SYSCALL_BLOCKED (-4096LL)

int64_t syscall_futex(uint64_t address, uint64_t operation, uint64_t value,
                      uint64_t timeout, uint64_t address2, uint64_t value3);
void futex_exit_release(struct task_struct *task);
void futex_exec_release(struct task_struct *task);
void futex_cancel_wait(struct task_struct *task);

/** @brief Test whether an active waiter keys a queue by this physical frame.
 * @param physical Aligned resident frame. @return True while its key is queued.
 * Caller holds execution ownership and no unrelated spinlock. The queue lock
 * is held only during inspection; no reference, allocation or I/O is acquired.
 */
bool futex_swap_pinned(uint64_t physical);

/* Scheduler-private tail state; all addresses are user values, never aliases. */
struct futex_exit_cursor {
    uint64_t root, generation, head, entry, next, pending, offset;
    uint32_t phase, count;
    bool pending_pi;
};
/** @brief Borrow a preallocated cursor owned by an unreleased task slot.
 * @param task Stable task. @return Private cursor, reset on slot reuse.
 */
struct futex_exit_cursor *sched_futex_exit_cursor(struct task_struct *task);
/** @brief Progress one bounded robust-list or clear-child-tid cleanup step.
 * @param task Unreleased target, with its root actually retained by the task.
 * @return One when complete, zero for more work, or SWAP_STORAGE_CONTENDED.
 * Requires outer writer depth one, with no other lock and target I/O drained.
 */
int futex_task_exit_step(struct task_struct *task);

/**
 * @brief Wake matching futex2 waiters, preserving zero-count semantics.
 * @param address Aligned user U32 futex address.
 * @param mask Native unsigned-long U32 bitset.
 * @param count Native int wake limit.
 * @param flags Native unsigned-int futex2 flags.
 * @return Woken count or negative errno.
 */
int64_t syscall_futex_wake2(uint64_t address, uint64_t mask, uint64_t count,
                            uint64_t flags);
/**
 * @brief Wait on a U32 futex with an optional absolute Linux clock deadline.
 * @param address Aligned user U32 futex address.
 * @param value Native unsigned-long expected U32 value.
 * @param mask Native unsigned-long nonzero U32 bitset.
 * @param flags Native unsigned-int futex2 flags.
 * @param timeout Optional user timespec pointer.
 * @param clockid Native clockid_t, ignored without timeout.
 * @return Zero, negative errno, or KERNEL_SYSCALL_BLOCKED while queued.
 */
int64_t syscall_futex_wait2(uint64_t address, uint64_t value, uint64_t mask,
                            uint64_t flags, uint64_t timeout, uint64_t clockid);
/**
 * @brief Compare, wake, and requeue between independently keyed futexes.
 * @param waiters User array of two futex_waitv descriptors.
 * @param flags Native unsigned-int reserved flags, must be zero.
 * @param wake_count Native nonnegative int wake limit.
 * @param requeue_count Native nonnegative int move limit.
 * @return Woken/moved count or negative errno.
 */
int64_t syscall_futex_requeue2(uint64_t waiters, uint64_t flags,
                               uint64_t wake_count, uint64_t requeue_count);
int64_t syscall_futex_waitv(uint64_t waiters, uint64_t count, uint64_t flags,
                            uint64_t timeout, uint64_t clockid);

#endif
