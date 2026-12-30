/*
 * ReliefOS wait queue interface.
 * Provides the common waiter registration and wakeup primitive used by IPC,
 * device, and filesystem code.
 */
#ifndef RELIEFNT_WAIT_H
#define RELIEFNT_WAIT_H

#include <linux/spinlock.h>
#include <reliefnt/types.h>

struct task_struct;

/**
 * @brief Intrusive task wait list with an atomic conservative readiness hint.
 * @note The queue lock protects head/tail, each linked task's wait links, and
 *       count. A task may belong to at most one wait queue at a time. Queue
 *       storage must remain alive until all linked tasks are woken or removed.
 */
struct kernel_wait_queue {
    raw_spinlock_t lock;
    struct task_struct *head;
    struct task_struct *tail;
    uint32_t count;
    /* Atomic hint: high word is count, low word is the minimum task threshold. */
    uint64_t fast_state;
};

/**
 * @brief Initialize unpublished wait-queue storage and its embedded lock.
 * @param queue Caller-owned unpublished queue, nullable; NULL is ignored.
 * Boot/task context before publication, or after the caller has drained all prior users. Initializes metadata only; no allocation or lock acquisition.
 */
void kernel_wait_queue_init(struct kernel_wait_queue *queue);

/** @brief Publish a task's intrusive wait link without allocating queue storage.
 * @param queue Borrowed live destination queue. @param task Execution-pinned task.
 * @return Zero or -1 for invalid input/count overflow. Caller keeps queue and
 * task alive through unlink/wake; execution ownership serializes cross-queue
 * moves. Short IRQ-safe queue locks, no scheduling, allocation or code pin transfer.
 */
int kernel_wait_queue_add(struct kernel_wait_queue *queue, struct task_struct *task);

/** @brief Detach a task only from the queue that still owns its wait link.
 * @param queue Borrowed queue, nullable. @param task Execution-pinned task, nullable.
 * Execution-owned task/IRQ-safe caller context; queue/task storage stays alive
 * through return. Short queue lock, no callback, allocation or ownership transfer.
 */
void kernel_wait_queue_remove(struct kernel_wait_queue *queue, struct task_struct *task);

/** @brief Wake one eligible task, returning one when a task was woken. */
uint32_t kernel_wait_queue_wake_one(struct kernel_wait_queue *queue);

/** @brief Wake one interruptible waiter and autoremove stale queue entries.
 * @return One if a task transitioned to ready, otherwise zero.
 */
uint32_t kernel_wait_queue_wake_one_interruptible(struct kernel_wait_queue *queue);

/** @brief Detach and wake every currently linked interruptible queue waiter.
 * @param queue Borrowed live queue, nullable for no waiters.
 * @return Number detached and passed to the scheduler. IRQ/task safe with task
 * storage pinned by its existing wait/exit protocol. No allocation or module
 * callback; queue locks do not transfer backing or provider references.
 */
uint32_t kernel_wait_queue_wake_all(struct kernel_wait_queue *queue);

/**
 * @brief Wake all linked tasks whose minimum resource requirement is available.
 * @param queue Queue whose task links are inspected under its lock.
 * @param available Resource amount currently available to waiters.
 * @return Number of tasks woken; stopped tasks remain stopped.
 */
uint32_t kernel_wait_queue_wake_satisfied(struct kernel_wait_queue *queue, uint32_t available);

/** @brief Read the generation of globally published pollable-readiness changes. */
uint64_t kernel_poll_readiness_generation(void);

/** @brief Publish unkeyed readiness and wake all global poll waiters. */
void kernel_poll_readiness_notify(void);

enum kernel_poll_source_type {
    KERNEL_POLL_SOURCE_NONE,
    KERNEL_POLL_SOURCE_PIPE,
    KERNEL_POLL_SOURCE_FILE,
    KERNEL_POLL_SOURCE_UNIX,
    KERNEL_POLL_SOURCE_TCP,
    KERNEL_POLL_SOURCE_UDP,
    KERNEL_POLL_SOURCE_PACKET,
    KERNEL_POLL_SOURCE_NETLINK,
    KERNEL_POLL_SOURCE_INOTIFY,
    KERNEL_POLL_SOURCE_FALLBACK_FILE,
    KERNEL_POLL_SOURCE_FALLBACK_PTY,
    KERNEL_POLL_SOURCE_EPOLL_CTL,
    KERNEL_POLL_SOURCE_SIGNALFD,
};

/** @brief Queue events for epoll registrations on the identified poll source. */
void task_epoll_notify_source(enum kernel_poll_source_type type, uintptr_t id,
                             uint32_t events) __attribute__((weak));

/** @brief Notify fallback epoll source groups for a readiness scan. */
void task_epoll_notify_fallback_sources(void) __attribute__((weak));

/** @brief Notify only epoll registrations for one provider readiness source. */
static inline void kernel_poll_source_notify_epoll(enum kernel_poll_source_type type,
                                                   uintptr_t id, uint32_t events)
{
    if (task_epoll_notify_source) task_epoll_notify_source(type, id, events);
}

/** @brief Wake one exclusive epoll waiter per fallback source group. */
static inline void kernel_poll_fallback_notify(void)
{
    if (task_epoll_notify_fallback_sources) task_epoll_notify_fallback_sources();
}

/** @brief Compute a conservative subscription bit for one stable provider key.
 * @param type Source kind used by the provider at notification time.
 * @param id Stable handle or open file description, never dereferenced.
 * @return One bit for independent sources, all bits for unknown dependencies.
 * Control changes use a separate range from descriptor events. Collisions
 * cause an extra probe only. A source may keep its periodic or broadcast
 * wakeups even if independent of other keyed providers. Unknown sources,
 * including unresolved epoll trees and generic devices, accept all notifications.
 */
static inline uint32_t kernel_poll_source_mask(enum kernel_poll_source_type type, uintptr_t id)
{
    if (!id || (type != KERNEL_POLL_SOURCE_PIPE && type != KERNEL_POLL_SOURCE_FILE &&
                type != KERNEL_POLL_SOURCE_UNIX && type != KERNEL_POLL_SOURCE_INOTIFY &&
                type != KERNEL_POLL_SOURCE_UDP && type != KERNEL_POLL_SOURCE_NETLINK &&
                type != KERNEL_POLL_SOURCE_SIGNALFD && type != KERNEL_POLL_SOURCE_EPOLL_CTL))
        return UINT32_MAX;
    uint64_t key = (uint64_t)id ^ ((uint64_t)type << 32);
    uint32_t hash = (uint32_t)((key * 0x9e3779b97f4a7c15ULL) >> 32);
    return 1u << (type == KERNEL_POLL_SOURCE_EPOLL_CTL ? 24u + (hash >> 29)
                                                       : (uint32_t)(((uint64_t)hash * 24) >> 32));
}

/** @brief Publish a keyed change to matching global waiters. Providers linked
 * without the shared queue implementation retain broadcast notification. */
void kernel_poll_readiness_notify_mask(uint32_t mask) __attribute__((weak));

/** @brief Recheck matching waiters without inventing an edge for epoll.
 * @param type Stable provider kind. @param id Live opaque provider identity.
 */
static inline void kernel_poll_recheck_source(enum kernel_poll_source_type type, uintptr_t id)
{
    if (kernel_poll_readiness_notify_mask)
        kernel_poll_readiness_notify_mask(kernel_poll_source_mask(type, id));
    else
        kernel_poll_readiness_notify();
}

/** @brief Notify epoll callbacks, then poll/select waiters for the same source. */
static inline void kernel_poll_readiness_notify_source(enum kernel_poll_source_type type,
                                                       uintptr_t id, uint32_t events)
{
    kernel_poll_source_notify_epoll(type, id, events);
    kernel_poll_recheck_source(type, id);
}

/**
 * @brief Register and block the current task if readiness is unchanged.
 * @param generation Generation sampled before checking descriptors.
 * @param wake_tick One-tick fallback deadline, or zero for no fallback.
 * @return 1 if registered and blocked, 0 if readiness changed, -1 if the
 *         current task cannot wait or is linked to a different queue.
 */
int kernel_poll_wait_current(uint64_t generation, uint64_t wake_tick);

/** @brief Register a filtered wait with the same generation check and timeout
 * as kernel_poll_wait_current(). Unknown sources use UINT32_MAX. */
int kernel_poll_wait_current_masked(uint64_t generation, uint64_t wake_tick, uint32_t mask);

/**
 * @brief Remove a task's poll registration if one is still present.
 * @param task Task whose global poll link should be removed; null is ignored.
 */
void kernel_poll_wait_remove(struct task_struct *task);

/**
 * @brief Report whether a task is linked to the global poll wait queue.
 * @param task Task to inspect; null is reported as unregistered.
 * @return True when the task's current queue is the global poll queue.
 */
bool kernel_poll_wait_registered(const struct task_struct *task);

/**
 * @brief Register and block the current task on a queue without a threshold.
 * @param queue Queue protected by its own spinlock; null is ignored.
 * @note Queue storage must remain alive until the task is woken or removed.
 */
void kernel_wait_queue_block_current(struct kernel_wait_queue *queue);

/**
 * @brief Register and block the current task until a threshold is satisfied.
 * @param queue Queue protected by its own spinlock; null is ignored.
 * @param minimum Minimum available resource amount that permits wake_satisfied.
 * @note Queue storage must remain alive until the task is woken or removed.
 */
void kernel_wait_queue_block_current_minimum(struct kernel_wait_queue *queue, uint32_t minimum);

/** @brief Atomically link and time-block the current task on one queue.
 * @param queue Stable queue that remains live until unlink or wake.
 * @param wake_tick Absolute fallback deadline, or zero for an untimed wait.
 * @return Zero on registration, -1 for an invalid task or another queue.
 * The caller must serialize its condition check with the producer.
 */
int kernel_wait_queue_sleep_current_until(struct kernel_wait_queue *queue, uint64_t wake_tick);

#endif
