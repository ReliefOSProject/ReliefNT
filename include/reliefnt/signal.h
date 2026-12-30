/*
 * ReliefOS kernel signal delivery: user rt_sigframe setup, restoration and
 * disposition management for the Linux rt_sig* syscall subset.
 */
#ifndef RELIEFNT_SIGNAL_H
#define RELIEFNT_SIGNAL_H

#include <reliefnt/trap.h>
#include <reliefnt/types.h>
#include <linux/signal.h>

struct task_struct;
struct kernel_sigqueue_entry;

struct kernel_sigqueue {
    struct kernel_sigqueue_entry *head, *tail;
};

#define KERNEL_SIGNAL_ACTION_MAX 65u
#define KERNEL_SIGNAL_VALID_MASK UINT64_MAX

struct kernel_signal_action {
    uint64_t handler;
    uint64_t mask;
    uint64_t restorer;
    uint32_t flags;
    uint32_t reserved;
};

/**
 * @brief Queue sig on task according to its current disposition.
 *
 * Blocked signals stay pending. Ignored signals are discarded. User-handler
 * dispositions leave the signal pending and wake a blocked task so the next
 * return-to-user path can install the handler frame. Default dispositions are
 * applied immediately.
 *
 * @return 0 on success, or a negative scheduler-style error.
 */
int kernel_signal_queue_task(struct task_struct *task, int signal_number);
/** @brief Send a thread-directed signal with native Linux siginfo.
 * @param task Execution-owned receiver.
 * @param sig Native signal number.
 * @param info Optional kernel record with UID already in the receiver namespace.
 * @return Zero on success or a negative scheduler-style error.
 */
int kernel_signal_queue_task_info(struct task_struct *task, int sig, const struct linux_siginfo *info);
/** @brief Append one pending signal, enforcing the receiver's per-UID queue limit.
 * @param task Execution-owned receiver whose global UID supplies queue accounting.
 * @param process Select the shared process queue instead of the private queue.
 * @param sig Native signal number.
 * @param info Optional kernel record with UID already in the receiver namespace.
 * @return Zero on success or a negative Linux errno.
 */
int kernel_signal_enqueue(struct task_struct *task, bool process, int sig, const struct linux_siginfo *info);
/** @brief Reserve one timer notification and charge its creator's real UID.
 * @param task Timer creator. @param info Native SI_TIMER payload.
 * @return Owned reservation or NULL if allocation or RLIMIT_SIGPENDING fails.
 */
struct kernel_sigqueue_entry *kernel_signal_timer_reserve(struct task_struct *task,
                                                         const struct linux_siginfo *info);
/** @brief Queue a reserved notification, or accumulate overruns on it.
 * @param task Live recipient. @param process Select the shared queue.
 * @param entry Timer-owned reservation. @param expirations Elapsed periods.
 */
void kernel_signal_timer_queue(struct task_struct *task, bool process,
                               struct kernel_sigqueue_entry *entry, uint64_t expirations);
/** @brief Release a timer reservation, optionally discarding its queued signal.
 * @param entry Timer-owned reservation. @param discard Drop pending on exec/exit.
 */
void kernel_signal_timer_release(struct kernel_sigqueue_entry *entry, bool discard);
/** @brief Read the overrun count last delivered from a timer's reservation.
 * @param entry Timer-owned reservation. @return Nonnegative count capped at INT32_MAX.
 */
int kernel_signal_timer_overrun(struct kernel_sigqueue_entry *entry);
/** @brief Reset overrun accounting after changing a timer's expiration.
 * @param entry Timer-owned reservation.
 */
void kernel_signal_timer_reset(struct kernel_sigqueue_entry *entry);
#ifdef CONFIG_SECCOMP_FILTER
/** @brief Publish a synchronous, thread-directed SIGSYS without allocating.
 * @param task Current thread with an unblocked SIGSYS handler, writer-owned.
 * @param ip Saved post-syscall user instruction pointer.
 * @param nr Original Linux syscall number. @param data Filter's 16-bit payload.
 * The private pending bit makes task return pass through signal delivery.
 */
void kernel_signal_enqueue_seccomp(struct task_struct *task, uint64_t ip, int32_t nr, uint16_t data);
#endif
/** @brief Consume one allowed signal, private queue before the shared queue. */
int kernel_signal_dequeue(struct task_struct *task, uint64_t allowed, struct linux_siginfo *info);
/** @brief Inspect the next eligible signal using dequeue's selection order.
 * @param task Execution-owned receiver. @param allowed Eligible signal bits.
 * @return Signal number or zero; does not consume its bitmap or siginfo.
 */
int kernel_signal_peek(struct task_struct *task, uint64_t allowed);
/** @brief Flush matching records and release their original UID charges. */
void kernel_signal_flush(struct task_struct *task, bool process, uint64_t mask);
/** @brief Move shared pending state into the sole surviving exec thread. */
void kernel_signal_detach_process(struct task_struct *task);
/** @brief Implement native queued signals with user-copy and permission checks.
 * @param tgid Target PID, or group ID when thread is true.
 * @param tid Target TID for a thread-directed signal; ignored otherwise.
 * @param sig Native signal number, or zero for a permission/existence check.
 * @param info User siginfo address, validated and imported before enqueue.
 * @param thread Select rt_tgsigqueueinfo rather than rt_sigqueueinfo semantics.
 * @return Zero, negative Linux errno, or a pre-enqueue swap retry result.
 * Requires current-task execution ownership without caller-held spinlocks.
 * User-supplied UIDs are converted to the receiver namespace before enqueue.
 * Neither user memory nor target references are retained.
 */
int64_t kernel_signal_queueinfo(int32_t tgid, int32_t tid, int sig, uint64_t info, bool thread);
/** @brief Import native siginfo without changing its reported signal number.
 * @param caller Borrowed caller for prefaulting, or NULL to skip prefault.
 * @param pointer User siginfo address, validated before access.
 * @param sig Requested signal selecting the meaningful siginfo layout.
 * @param info Required kernel output, zeroed first and not retained.
 * @return Zero, -EFAULT/-E2BIG, or KERNEL_SYSCALL_SWAP_CONTENDED before enqueue.
 * Requires execution ownership without spinlocks across prefaulting.
 */
int kernel_signal_import_info(struct task_struct *caller, uint64_t pointer, int sig,
                              struct linux_siginfo *info);

/** @brief Translate a user-supplied siginfo UID before it enters the receiver queue.
 * @param sender Borrowed live sender with execution-owned credentials.
 * @param target Borrowed live receiver with execution-owned credentials.
 * @param info Imported kernel record with its final signal number, updated in place.
 * Same-namespace numbers, including unmapped values, are preserved. Cross-namespace
 * kill, child and realtime layouts map through global IDs with overflow 65534.
 * Other union payloads and PIDs are preserved. No allocation or reference transfer.
 */
void kernel_signal_translate_user_info(const struct task_struct *sender, const struct task_struct *target,
                                       struct linux_siginfo *info);

/** @brief Check native Linux signal permissions for numeric and pidfd sends.
 * @param caller Borrowed sender under execution ownership, nullable.
 * @param target Borrowed identity-checked receiver, nullable.
 * @param sig Requested signal; SIGCONT permits the same-session exception.
 * @return True for an authorized sender, false for NULL tasks or denial.
 * Does not acquire locks, retain references or enqueue a signal.
 * Check the CAP_KILL override in the target's owning user namespace.
 */
bool kernel_signal_may_send(const struct task_struct *caller, const struct task_struct *target, int sig);
/** @brief Test Linux's default-ignore signal set. */
bool kernel_signal_default_ignored(int sig);
/** @brief Pending signal that can interrupt a Linux TASK_KILLABLE wait, or zero. */
int kernel_signal_fatal_pending(const struct task_struct *task);
/** @brief Force a synchronous fault, preserving a usable unblocked handler. */
void kernel_signal_force_fault(struct task_struct *task, int sig, int code, uint64_t address);

/**
 * @brief Install one user signal action and report the previous action.
 *
 * handler 0 means SIG_DFL, handler 1 means SIG_IGN. restorer must be supplied
 * for a real user handler.
 */
int kernel_signal_set_action(struct task_struct *task, int signal_number,
                             uint64_t handler, uint64_t mask, uint32_t flags,
                             uint64_t restorer,
                             struct kernel_signal_action *previous);

/**
 * @brief Deliver one pending, unblocked user-handler signal by rewriting frame.
 *
 * Called on a kernel path that is about to return to, or select, this task.
 * The caller must not hold the scheduler lock while invoking this function.
 *
 * @return 1 when a user handler frame was installed, 0 when nothing was due,
 *         or a negative errno when the user stack could not be written.
 */
int kernel_signal_deliver_pending(struct task_struct *task, struct trap_frame *frame);

/** @brief Scheduler-only delivery with bounded swap preparation.
 * @param task Current selected user task. @param frame Its saved return frame.
 * @return As delivery, or SWAP_STORAGE_CONTENDED before signal consumption.
 * Requires the outermost writer and no other spin/reader/loader lock.
 */
int kernel_signal_deliver_pending_outer(struct task_struct *task, struct trap_frame *frame);

/**
 * @brief Restore the interrupted frame saved by kernel_signal_deliver_pending().
 *
 * The libc restorer issues rt_sigreturn with rsp = frame_base + 8. The saved
 * context and blocked mask are copied back into task/frame.
 */
int64_t kernel_signal_rt_sigreturn(struct task_struct *task, struct trap_frame *frame);

/**
 * @brief Drop all installed user handlers (execve semantics).
 */
void kernel_signal_reset_handlers(struct task_struct *task);

/**
 * @brief Copy the task's currently effective signal state into out.
 */
void kernel_signal_state_snapshot(const struct task_struct *task,
                                  struct kernel_signal_action actions[KERNEL_SIGNAL_ACTION_MAX],
                                  uint64_t *pending, uint64_t *blocked,
                                  uint64_t *ignored);

#endif
