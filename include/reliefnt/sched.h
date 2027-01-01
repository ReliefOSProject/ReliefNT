/*
 * ReliefOS scheduler interface: defines task, VMA, file, and session state.
 * Declares task lifecycle, scheduling, waiting, and process-inspection APIs.
 */
#ifndef RELIEFNT_SCHED_H
#define RELIEFNT_SCHED_H

#include <reliefnt/task/types.h>
#include <reliefnt/task/accessors.h>
#include <reliefnt/user_namespace.h>

struct sched_attr;

/**
 * @brief Initialize the scheduler, its run queue, and the tick bookkeeping.
 */
void sched_init(void);
/**
 * @brief Allocate a stopped kernel task retaining its supplied stack bounds.
 * @param name Task name. @param entry Kernel entry identity. @param low Stack start.
 * @param top Exclusive stack top. @param cpu Fixed discovered CPU.
 * @return Stable task record or NULL; caller holds execution ownership.
 */
struct task *sched_create_kernel_task(const char *name,uint64_t entry,uint64_t low,uint64_t top,uint32_t cpu);
/**
 * @brief Prepare a blocked user task with inherited identity but no cgroup charge.
 * @return Prepared PID or negative errno. Caller finishes with sched_publish_user_task().
 * A prepared child retains its parent's owning user namespace.
 */
int64_t sched_create_user_task(const char *name, uint64_t entry, uint64_t stack_top,
                                uint32_t parent_pid, uint32_t flags);
/** @brief Publish a prepared task under the scheduler lock with current cgroup admission.
 * @return Zero or negative errno. Failed admission leaves the launch uncharged. */
int sched_publish_user_task(uint32_t pid);
/**
 * @brief Wake (or release) task's CLONE_VFORK child as exec/exit completes.
 *
 * Called on the child lifecycle paths after no further failure can occur.  The
 * caller must not hold scheduler_lock. Clearing a link invalidates OOM snapshots.
 * @param child Execution-owned vfork child, nullable; no ownership transfers.
 */
void sched_vfork_child_done(struct task *child);
/**
 * @brief Duplicates the current user task using copy-on-write user mappings.
 * @param parent_frame Saved fork syscall frame; the child receives a copy with rax set to zero.
 * @return Positive child PID to the parent or a negative errno-style failure.
 */
int64_t sched_fork_current(const struct trap_frame *parent_frame);
/**
 * @brief Attach the executable image (image/image_len) to task pid for a later exec.
 */
void sched_set_task_image(uint32_t pid, const void *image, size_t image_len);
/**
 * @brief Attach the executable image described by node to task pid.
 */
void sched_set_task_image_node(uint32_t pid, const struct storage_node *node);
/**
 * @brief Record the executable path that task pid will run.
 */
void sched_set_task_path(uint32_t pid, const char *path);
/**
 * @brief Replace exec metadata with an owned copy, preserving old data on failure.
 * @param task Destination task. @param argc Number of arguments.
 * @param argv Argument pointers into data. @param envc Number of environment entries.
 * @param envp Environment pointers into data. @param data Packed string buffer.
 * @param data_len Buffer length in bytes.
 * @return Zero, -EINVAL for invalid pointers, -E2BIG, or -ENOMEM.
 */
int sched_copy_task_exec_params(struct task *task, uint32_t argc, char *const argv[],
                                uint32_t envc, char *const envp[],
                                const char *data, uint32_t data_len);
/**
 * @brief Assign owned exec metadata to a task identified by pid.
 * @param pid Task identifier. @param argc Number of arguments.
 * @param argv Argument pointers into data. @param envc Number of environment entries.
 * @param envp Environment pointers into data. @param data Packed string buffer.
 * @param data_len Buffer length in bytes.
 * @return Zero or the negative copy/allocation error.
 */
int sched_set_task_exec_params(uint32_t pid,
                                uint32_t argc, char *const argv[],
                                uint32_t envc, char *const envp[],
                                const char *data, uint32_t data_len);
struct task_vma *sched_task_vma_at(struct task *task, uint32_t index);
uint32_t sched_task_vma_capacity(const struct task *task);
/** @brief Release the final MM's VMA and held executable inode/path resources.
 * @param task Task whose final MM ownership is established by the caller,
 * or NULL. Borrowed rollback pointers must already be cleared.
 * Execution-owned task context; final inode/provider puts may perform I/O.
 * No scheduler, graph or module spinlock may span this operation.
 */
void sched_task_vma_release(struct task *task);
/** @brief Retain a copied VMA's canonical OFD and immutable ELF source.
 * @param dst Copied destination without owned backing pins, required.
 * @param src Stable source VMA under execution ownership, required.
 * @return Zero or negative EINVAL/ENOMEM; failure transfers no references.
 * ELF source retention allocates nothing and owns provider/writer exclusion
 * independently of the original MM. No scheduler/graph/module lock is taken.
 */
int sched_task_vma_retain_file(struct task_vma *dst,const struct task_vma *src);
/* Called with the kernel execution lock held, before file pages are released. */
void sched_truncate_file_mappings(const struct storage_node *node, uint64_t size);
struct task_file *sched_task_file_at(struct task *task, uint32_t index);
/** @brief Borrow a live numeric descriptor slot without promoting its OFD.
 * @param task Execution-owned task/fd table, nullable. @param fd Linux descriptor number.
 * @return Borrowed live slot or NULL, including stdio/grown tables. No reference
 * is acquired, no allocation/lock/wait occurs; retain the canonical description
 * before any operation that can suspend ownership or permit fd-table reuse.
 */
struct task_file *task_descriptor_for_fd(struct task *task, int fd);
uint32_t sched_task_file_capacity(const struct task *task);
void sched_task_file_release(struct task *task);
/**
 * @brief Create the always-runnable idle task that runs when nothing else can.
 */
void sched_create_idle_task(void);
/**
 * @brief Mark task pid as the currently running task.
 */
void sched_set_running(uint32_t pid);
/**
 * @brief Begin exit, preserving traced registers and resources until the exit stop resumes.
 * @param pid Task identifier; PID 1 panics and an absent PID has no exit event.
 * @param code Exit status. A pending ptrace exit retains its first status.
 * The caller owns execution without scheduler_lock. Quiescent cleanup publishes
 * PTRACE_EVENT_EXIT before terminal state. Untraced and completed exits preserve
 * the existing repeated-status semantics. PID 1 panics.
 */
void sched_exit(uint32_t pid, uint64_t code);
/**
 * @brief Release a quiescent user's resources once and invalidate OOM snapshots.
 * @param task Execution-owned task, nullable. Running or released tasks remain
 * unchanged; caller must not hold scheduler_lock across resource teardown.
 * Drops nonwaitable cgroup ownership after the CPU's final accounting settlement.
 */
void sched_release_task_resources(struct task *task);
/**
 * @brief Advance scheduler time and preempt or wake tasks as needed.
 */
void sched_on_tick(void);
/** Request local preemption without advancing wall time or CPU usage. */
void sched_on_cpu_tick(void);
/**
 * @brief Return the number of scheduler ticks since boot.
 */
uint64_t sched_tick_count(void);
void sched_yield_current(void);
/**
 * @brief Request a normal scheduling decision on the current CPU.
 * @note The caller holds the IRQ-disabled syscall execution transaction and
 *       will soon reach the normal user-return scheduling boundary. This
 *       changes only the local reschedule flag; it does not yield the task or
 *       alter scheduler accounting, task state, or remote CPU flags.
 */
void sched_request_reschedule_current(void);
/** @brief Request scheduling on every online CPU after a remote task-state change. */
void sched_request_reschedule_all_online(void);
/**
 * @brief Fix interrupted rseq state and publish the selected task's CPU identity.
 * @param task Pinned user task under execution ownership, without scheduler_lock.
 * @param frame Saved user registers, rewritten to the abort handler when needed.
 * @param cpu Logical CPU that will resume the task.
 * @param fixup True on preemption or signal delivery, false on syscall return.
 * @return Zero, SWAP_STORAGE_CONTENDED if the return must wait, or a
 * negative errno requiring synchronous SIGSEGV delivery.
 */
int sched_rseq_notify(struct task *task, struct trap_frame *frame,
                       uint32_t cpu, bool fixup);
/**
 * @brief Report elapsed busy and idle CPU time in Linux USER_HZ (100) units.
 */
void sched_cpu_ticks(uint64_t *busy_ticks, uint64_t *idle_ticks);
/** Copy elapsed busy and idle time for each CPU, in the same 100 Hz units. */
void sched_cpu_ticks_per_cpu(uint64_t *busy_ticks, uint64_t *idle_ticks,
                             uint32_t capacity);
/** Copy a coherent per-CPU runtime snapshot, including current pid and
 * eligible ready-queue counts. */
void sched_cpu_runtime_snapshot(uint64_t *busy_ticks, uint64_t *idle_ticks,
                                uint32_t *current_pids, uint32_t *ready_counts,
                                uint32_t capacity);
/** Return a coherent task CPU-time snapshot in USER_HZ units. With process
 * true, sum the existing thread-group members. Caller pins
 * task lifetime with the execution transaction. Reaped children are separate. */
uint64_t sched_task_cpu_ticks(const struct task *task, bool process);
/**
 * @brief Read Linux sysinfo-compatible 1/5/15-minute load averages.
 * @param loads Output array of three Q16 values; must not be NULL.
 * @return None. Values are sampled every five seconds under the scheduler lock.
 */
void sched_load_averages(uint64_t loads[3]);

/**
 * @brief Report the current task totals: all, running, ready, and sleeping.
 */
void sched_task_counts(uint32_t *task_count, uint32_t *running_tasks,
                       uint32_t *ready_tasks, uint32_t *sleeping_tasks);
/**
 * @brief Read the current CPU execution-context task identity.
 * @return Current pid, including zero before the first task switch or for idle execution.
 * @par Context
 * Boot/task/IRQ snapshot without allocation or reference acquisition. Caller must not migrate across a multi-step use of this identity.
 */
uint32_t sched_current_pid(void);
uint64_t sched_all_cpu_mask(void);
int sched_get_task_affinity(uint32_t pid, uint64_t *mask);
int sched_set_task_affinity(uint32_t pid, uint64_t mask);
/**
 * @brief Borrow the current CPU task with the historical idle-task lookup fallback.
 * @return Borrowed current task, idle task, or NULL when no matching task exists.
 * @par Context
 * Caller retains the execution transaction or scheduler lifetime protection through use. No task reference is acquired and the pointer must not survive scheduling or task retirement.
 */
struct task *sched_current_task(void);
/** @brief Resolve a global PID under execution ownership or scheduler protection.
 * @param pid Scheduler identity. @return Borrowed matching task or NULL.
 */
struct task *sched_find(uint32_t pid);
/**
 * @brief Borrow one task slot without allocating a bounded snapshot array.
 * @param index Zero-based scheduler slot, stable while execution is serialized.
 * @return Task or NULL at the end; caller must hold the kernel execution
 * transaction (or scheduler lock) while accessing the borrowed task and MM.
 */
struct task *sched_task_at(uint32_t index);
/** @brief Read scheduler-private preallocated OOM policy of a published task.
 * @param task Execution-owned task, nullable. @param adjustment Optional output.
 * @param minimum Optional output for inherited minimum. No ownership transfers.
 */
void sched_oom_policy_get(const struct task *task, int *adjustment, int *minimum);
/** @brief Change scheduler-private OOM policy under execution ownership.
 * @param task Pinned task, nullable. @param adjustment New policy value.
 * @param minimum New inherited minimum. Changed policy invalidates bounded OOM
 * holder validation; no allocation, extra lock, or reference transfer occurs.
 */
void sched_oom_policy_set(struct task *task, int adjustment, int minimum);
/** @brief Note a scheduler membership or OOM protection change.
 * This allocation-free, lock-free notification may run under scheduler_lock;
 * it transfers no references and makes batched OOM validation restart.
 */
void sched_oom_membership_changed(void);
/** @brief Read the scheduler's OOM membership and protection revision.
 * @return Atomic revision for comparing bounded OOM scans across checkpoints.
 * The caller retains no task or memory ownership through this scalar.
 */
uint64_t sched_oom_membership_revision(void);
/** @brief Mark a task whose fatal signal was published by an OOM selection.
 * @param task Execution-owned live task. @param epoch Nonzero selection identity.
 * Only scheduler-private storage changes; no reference or signal is acquired.
 */
void sched_oom_victim_mark(struct task *task, uint64_t epoch);
/** @brief Check a task's OOM selection identity without retaining it.
 * @param task Execution-owned task, nullable. @param epoch Nonzero selection identity.
 * @return True if this live task object was marked for the current selection.
 */
bool sched_oom_victim_marked(const struct task *task, uint64_t epoch);
/** @brief Count repeated pressure stalls for one current task and fault.
 * @param task Published task. @param address Fault address.
 * @param free_pages Allocatable page snapshot. @param cause Nonzero stall kind.
 * @param progress_generation Monotonic relevant progress identity; zero when
 * no progress source applies. A changed generation starts a new stall window.
 * @param tick Current scheduler tick; count at most once per distinct tick.
 * @return Consecutive stall observations with unchanged identity/progress.
 * Execution-writer ownership keeps the private task allocation stable.
 */
uint32_t sched_pressure_stall(struct task *task, uint64_t address,
                              uint64_t free_pages, uint32_t cause,
                              uint64_t progress_generation, uint64_t tick);
/** @brief Clear a published task's private pressure progress state.
 * @param task Execution-owned task, nullable. No allocation or scheduling.
 */
void sched_pressure_reset(struct task *task);
struct pressure_cursor;
/** @brief Borrow this task's own fault-reclaim progress cursor.
 * @param task Current live task pinned by the sole execution writer.
 * @param allow_oom Select the OOM-capable or no-OOM policy cursor.
 * @return Borrowed cursor, valid only until the writer is dropped; no allocation.
 */
struct pressure_cursor *sched_pressure_cursor(struct task *task, bool allow_oom);
#ifdef CONFIG_SWAP
struct pressure_headroom_state;
/** @brief Borrow a task's private optional headroom state under execution ownership.
 * @param task Live task, nullable. @return State valid until gate release, or NULL.
 */
struct pressure_headroom_state *sched_pressure_headroom_state(struct task *task);
#endif
/** @brief Record one resolved page for the current user instruction.
 * @param task Current execution-owned task. @param rip Interrupted instruction.
 * @param address Resolved byte address. Stores only scalar MM/page identities.
 */
void sched_pressure_fault_resolved(struct task *task, uint64_t rip, uint64_t address);
/** @brief Admit one user hardware fault for accounting across timed retries.
 * @param task Current execution-owned task. @param rip User instruction.
 * @param address Faulting byte. @return True only for a new logical fault.
 * Scalar identity is private to the task; no lock, allocation or pin occurs.
 */
bool sched_fault_event_begin(struct task *task, uint64_t rip, uint64_t address);
/** @brief Admit one completed backing read for the current logical fault.
 * @param task Current execution-owned task. @return True once per active
 * hardware fault. Kernel prefault operations have no active fault identity.
 */
bool sched_fault_event_major(struct task *task);
/** @brief Finish accounting for a resolved or terminal user fault.
 * @param task Current execution-owned task, nullable. No allocation or pin.
 */
void sched_fault_event_end(struct task *task);
/** @brief Snapshot four recent resolved pages of the same user instruction.
 * @param task Current execution-owned task. @param rip Interrupted instruction.
 * @param pages Receives four aligned pages, newest first; empty entries are zero.
 */
void sched_pressure_fault_pages(const struct task *task, uint64_t rip,
                                uint64_t pages[4]);
/** @brief Register the built-in memory waiter's resource-retirement callback.
 * @param notify Stable kernel function called after actual resource release.
 * Execution-writer context; the callback must not free or block the exiting task.
 */
void sched_set_memory_release_notify(void (*notify)(void));

struct task *sched_find_by_name(const char *name);
struct task *sched_find_by_path(const char *path);
struct task *sched_find_by_path_basename(const char *basename);
/**
 * @brief Save the current user frame without releasing its CPU reservation.
 * @param frame User context to publish while holding the execution transaction.
 * @return True on capture; false if the frame or CPU ownership is invalid.
 */
bool sched_capture_current_user_frame(const struct trap_frame *frame);
/**
 * @brief Save a valid frame and continue the current task without ending its fair-accounting interval.
 * @param frame Live user context to publish while holding the execution transaction.
 * @return True only when the task is still RUNNING on this CPU, has no pending
 *         reschedule or deliverable signal, and remains eligible on this CPU.
 */
bool sched_try_resume_current_user_frame(const struct trap_frame *frame);
/** Release this CPU's ownership after its current task was marked EXITED. */
void sched_quiesce_exited_current(void);
/**
 * @brief Retire the old task and reserve the next eligible task on this CPU.
 * Caller holds the execution transaction, has saved the live user frame,
 * and has interrupts disabled. Switching to a task sharing the exact MM
 * can leave its root loaded; a different MM or idle retires the old root.
 * @return CPU-reserved task, or NULL with the kernel CR3 active.
 */
struct task *sched_select_next_user(void);
/* Query the local CPU's tick/wakeup reschedule request before taking the
 * returning-task fast path. Other CPUs clear only their own request. */
bool sched_current_cpu_needs_resched(void);
/** @brief Change a task's state and publish it to the fair candidate scan.
 * @param task Live scheduler task. @param state New state.
 * Caller holds scheduler_lock. This does not change frame ownership or
 * request rescheduling. Leaving TASK_BLOCKED disarms any child-event sleep.
 */
void sched_task_set_state_locked(struct task *task, enum task_state state);
/**
 * @brief Request scheduling after publishing a runnable task.
 * Caller serializes the task-state transition. Marks online CPUs pending and
 * sends coalesced remote IPIs after SMP startup; never waits for a task switch
 * or acquires scheduler_lock, so the caller may already hold that lock.
 */
void sched_notify_runnable(void);
/** @brief Notify only the CPU eligible to run a freshly queued bound context.
 * @param cpu Fixed logical CPU from the published run queue. Invalid or
 * offline remote destinations are ignored. Coalesces a pending notification,
 * does not acquire scheduler_lock, and never waits for a context switch.
 */
void sched_notify_cpu_runnable(uint32_t cpu);
/* Reclaim the task just saved by this CPU when no other task is runnable. */
struct task *sched_reclaim_current_user(void);
struct trap_frame *sched_task_frame(struct task *task);
/**
 * @brief Return the page-table root (CR3 value) of task.
 */
uint64_t sched_task_cr3(struct task *task);
/**
 * @brief Move task pid back onto the ready queue so it can be scheduled.
 */
void sched_mark_ready(uint32_t pid);
/**
 * @brief Mark the current live non-idle task blocked with no timed wakeup.
 * Execution-owned task context. Updates state under scheduler_lock; idle, absent or exited tasks are ignored. Scheduling occurs at the normal return boundary, not inside this function.
 */
void sched_block_current(void);
/**
 * @brief Block the current live non-idle task until an absolute scheduler tick.
 * @param wake_tick Absolute wake tick; zero retains the untimed-blocked convention.
 * Execution-owned task context. Scheduler lock protects state/wake_tick; absent, idle or exited tasks are ignored. CPU ownership stays reserved until the normal saved-frame scheduling boundary.
 */
void sched_sleep_current_until(uint64_t wake_tick);
/**
 * @brief Sleep the current task until a window event or the given tick.
 */
/**
 * @brief Wake task pid if it is waiting on window_id.
 */
/**
 * @brief Terminate user task pid with code; 0 on success.
 */
int sched_kill_user_task(uint32_t pid, uint64_t code);
/**
 * @brief Sends a supported signal to a user task.
 * @param pid Target process identifier.
 * @param signal_number POSIX signal number.
 * @return Zero on success or a negative scheduler error.
 */
int sched_signal_user_task(uint32_t pid, int signal_number);
int sched_signal_user_process(uint32_t tgid, int signal_number);
/** @brief Send to a thread group's shared queue, preserving the supplied siginfo. */
int sched_signal_user_process_info(uint32_t tgid, int sig, const struct linux_siginfo *info);
/** @brief Drop a tracing relationship and resume a ptrace-stopped task.
 * @param tracee Borrowed task under scheduler_lock and execution ownership.
 */
void sched_ptrace_unlink_locked(struct task *tracee);
/** @brief Signal an identity-checked member's group without numeric PID lookup.
 * @param target Borrowed addressed member, which need not be the leader.
 * @param sig Native signal number, or zero for an existence check.
 * @param info Optional kernel siginfo copied into the pending queue.
 * @return Zero on acceptance or for a waitable zombie, or negative target/queue
 * error. Caller holds execution ownership, has checked permission and holds no
 * scheduler_lock across queueing/wakeup. Does not retain the target.
 */
int sched_signal_user_process_target(struct task *target, int sig, const struct linux_siginfo *info);
/** @brief Publish interruptible sleep before rechecking pending notifications.
 * @param deadline Absolute tick deadline, or zero for no timeout.
 * Execution-owned current task context; changes scheduler state under its IRQ
 * lock and allocates nothing. Signal/deadline races restore READY before return;
 * actual scheduling and retained OFD/provider ownership remain with the caller.
 */
void sched_signal_wait_current(uint64_t deadline);
/** @brief Wake a blocked task without reviving stopped/exited/vfork-wait tasks.
 * @param task Borrowed task pinned by execution/wait lifetime, nullable.
 * IRQ/task safe scheduler-lock transaction; requests remote rescheduling only
 * after publishing readiness. No allocation, callback or ownership transfer;
 * running_cpu keeps an unretired frame from being claimed by another CPU.
 */
void sched_wake_interruptible(struct task *task);
/** @brief Wake an interruptible task and report whether it transitioned to READY. */
bool sched_try_wake_interruptible(struct task *task);
/** @brief Wake a stopped or blocked task for an already queued fatal signal.
 * @param task Borrowed task pinned by execution ownership, nullable. Scheduler
 * locking and CPU reservation rules remain in force; no ownership transfers.
 */
void sched_wake_fatal(struct task *task);
/** @brief Share SEM_UNDO on CLONE_SYSVSEM; ordinary fork starts with no undo records. */
int task_sysv_sem_clone(struct task *parent, struct task *child, uint64_t flags);
/** @brief Apply the final owner's undo adjustments on exit and release its records. */
void task_sysv_sem_exit(struct task *task);
/** @brief Finish interruptible semaphore waits before a group stop. */
void task_sysv_sem_stop(struct task *task);
void sched_signal_job_control(uint32_t tgid, int signal_number);
void sched_signal_discard(struct task *task, int signal_number);
uint32_t sched_alarm_task(struct task *task, uint32_t seconds);
struct linux_itimerval;
void sched_itimer_task(struct task *task, const struct linux_itimerval *value, struct linux_itimerval *old);
/** @brief Read or update a process-wide virtual or profiling interval timer.
 * @param task Calling thread. @param which ITIMER_VIRTUAL or ITIMER_PROF.
 * @param value Validated new setting, or NULL for a read.
 * @param old Output receiving the previous setting, or NULL to skip the read.
 */
void sched_cpu_itimer_task(struct task *task, int32_t which,
                           const struct linux_itimerval *value, struct linux_itimerval *old);
void sched_alarm_rearm(struct task *task);
struct linux_itimerspec;
int sched_timer_create(struct task *task, int32_t clockid, int32_t notify,
                       int32_t signo, int32_t target_pid, uint64_t value,
                       int32_t *timerid);
int sched_timer_delete(struct task *task, int32_t timerid);
int sched_timer_settime(struct task *task, int32_t timerid, uint32_t flags,
                        const struct linux_itimerspec *value,
                        struct linux_itimerspec *old);
int sched_timer_gettime(struct task *task, int32_t timerid,
                        struct linux_itimerspec *value);
int sched_timer_getoverrun(struct task *task, int32_t timerid);
/** @brief Drop all POSIX timers owned by the task's thread group.
 * @param task Execution-owned thread undergoing exec or final group cleanup.
 */
void sched_timer_clear(struct task *task);
/**
 * @brief Read or update a task's default/ignored signal disposition.
 * @param pid Target user-task ID.
 * @param signal_number POSIX signal number.
 * @param operation Query or update operation.
 * @param disposition Requested value for update and previous value on return.
 * @return Zero on success or a negative scheduler error.
 */
int sched_signal_action(uint32_t pid, int signal_number, uint32_t operation,
                        uint32_t *disposition);
/**
 * @brief Sends a signal to all eligible user tasks in a process group.
 * @param sender_pid Process that requested the signal.
 * @param process_group Target process group identifier.
 * @param signal_number POSIX signal number.
 * @return Number of signalled tasks, or a negative scheduler error.
 * CAP_KILL is checked in each target's owning user namespace.
 * Each queued record maps the sender's real UID into that receiver's namespace.
 */
int sched_signal_process_group(uint32_t sender_pid, uint32_t process_group,
                               int signal_number);
/**
 * @brief Broadcast a kill(2) signal to eligible user processes once per group.
 * @param sender Calling task retained under execution ownership.
 * @param signal_number Valid Linux signal number or zero for a probe.
 * @return Linux kill(-1) result, including ESRCH when there are no candidates.
 * The sender's thread group and PID 1 are excluded; per-target DAC still applies.
 */
int sched_signal_broadcast(struct task *sender, int signal_number);
/* Terminal-generated signals originate in the kernel, independent of UID. */
int sched_signal_kernel_group(uint32_t process_group, int signal_number);
int64_t sched_process_group_session(uint32_t process_group);
int sched_process_group_orphaned(uint32_t process_group);
/**
 * @brief Updates the process group of the caller or one of its direct children.
 * @param caller_pid Process issuing setpgid.
 * @param pid Target process, or zero for the caller.
 * @param process_group Target group, or zero to create a group led by the target.
 * @return Zero on success or a negative errno-style failure.
 */
int sched_set_process_group(uint32_t caller_pid, uint32_t pid,
                            uint32_t process_group);
/**
 * @brief Returns the process group for a task.
 * @param pid Target process, or zero for the current process.
 * @return Positive process-group identifier or a negative scheduler error.
 */
int64_t sched_get_process_group(uint32_t pid);
/**
 * @brief Creates a new POSIX-style session for the calling process.
 * @param pid Calling process identifier.
 * @return New session identifier or a negative scheduler error.
 */
int64_t sched_create_process_session(uint32_t pid);
/**
 * @brief Checks whether a process group has a task attached to a PTY.
 * @param process_group Process group identifier.
 * @param pty_id PTY identifier.
 * @return Non-zero when an attached group member exists.
 */
int sched_process_group_has_pty(uint32_t process_group, uint32_t pty_id);
/**
 * @brief Count endpoint descriptors and controlling-TTY attachments to a PTY.
 * @param pty_id Stable PTY session identifier; zero has no references.
 * @return Number of transfer references, open endpoint aliases, and attached tasks.
 */
uint32_t sched_pty_reference_count(uint32_t pty_id);
/**
 * @brief Count master-endpoint references that prevent PTY session teardown.
 * @param pty_id Stable PTY session identifier; zero has no references.
 * @return Number of transfer references and open master aliases.
 */
uint32_t sched_pty_master_reference_count(uint32_t pty_id);
/**
 * @brief Returns the POSIX process session containing a task.
 * @param pid Task process identifier.
 * @return Positive session identifier or a negative scheduler error.
 */
int64_t sched_get_process_session(uint32_t pid);
/**
 * @brief Reads or updates a task's nice-style priority.
 * @param pid Target process identifier.
 * @param priority New priority when set is non-zero.
 * @param set Non-zero to update, zero to read.
 * @return Priority on read/update or a negative error.
 */
int sched_task_priority(uint32_t pid, int priority, int set);
/** @brief Atomically enforce RLIMIT_NICE and set a task's nice priority.
 * @param pid Target task identifier. @param priority New nice value.
 * @param caller Execution-owned caller credentials, or NULL for a trusted kernel update.
 * @param applied_priority Optional output receiving the clamped value.
 * @return Zero, -ESRCH for a missing task, or -EACCES when the target's
 * RLIMIT_NICE does not permit this priority increase. Returns -EPERM when
 * the target has additional permitted capabilities and the caller lacks
 * CAP_SYS_NICE in the target's user namespace.
 * Syscall callers check target ownership before calling this function.
 */
int sched_task_priority_set(uint32_t pid, int priority, const struct task *caller,
                            int *applied_priority);
/** @brief Snapshot one thread's scheduling parameters under scheduler_lock.
 * @param task Target pinned by the execution transaction.
 * @param attr Writable native scheduling attribute snapshot.
 * @return Zero or -ESRCH if the thread is no longer visible.
 */
int sched_task_policy_get(const struct task *task, struct sched_attr *attr);
/** @brief Snapshot the policy's round-robin interval under scheduler_lock.
 * @param task Target pinned by the execution transaction.
 * @param interval Writable native timespec output.
 * @return Zero or -ESRCH if the thread is no longer visible.
 */
int sched_task_rr_interval_get(const struct task *task, struct linux_timespec *interval);
/** @brief Set one thread's policy and parameters as a scheduler transaction.
 * @param task Target pinned by the execution transaction.
 * @param caller Execution-owned thread supplying credentials.
 * @param attr Captured native policy, flags and parameter request.
 * @param legacy True for sched_setparam/sched_setscheduler, which preserve
 * the target's nice value and custom slice.
 * @return Zero or negative Linux errno. No user addresses are accessed.
 */
int sched_task_policy_set(struct task *task, const struct task *caller,
                          const struct sched_attr *attr, bool legacy);
/** @brief Snapshot one Linux resource limit under scheduler serialization.
 * @param task Stable target task. @param resource Linux RLIMIT identifier.
 * @param value Output limit. @return Zero or -EINVAL for an invalid argument.
 */
int sched_task_rlimit_get(const struct task *task, uint32_t resource,
                          struct linux_rlimit64 *value);
/** @brief Snapshot all Linux resource limits in one scheduler transaction.
 * @param task Stable target task. @param values Output array of LINUX_RLIM_NLIMITS.
 * @return Zero or -EINVAL for an invalid argument.
 */
int sched_task_rlimits_snapshot(const struct task *task,
                                struct linux_rlimit64 values[LINUX_RLIM_NLIMITS]);
/** @brief Atomically update a Linux resource limit and return its old value.
 * @param task Stable target task. @param resource Linux RLIMIT identifier.
 * @param value New soft and hard limits, with soft no greater than hard.
 * @param cap_sys_resource True when caller may raise the hard limit.
 * @param old_value Optional output receiving the previous limit.
 * @return Zero, -EINVAL for an invalid limit, or -EPERM for an unauthorized
 * hard-limit increase. Caller holds execution ownership, not scheduler_lock.
 */
int sched_task_rlimit_set(struct task *task, uint32_t resource,
                          const struct linux_rlimit64 *value,
                          bool cap_sys_resource,
                          struct linux_rlimit64 *old_value);
/**
 * @brief Kill every task attached to pty_id except keep_pid; returns the count.
 */
int sched_kill_user_tasks_for_pty(uint32_t pty_id, uint32_t keep_pid,
                                  uint64_t code);
/**
 * @brief Send SIGHUP to tasks attached to a closed PTY and detach survivors.
 * @param pty_id Closed PTY identifier.
 * @param keep_pid PTY owner to leave untouched.
 * @return Number of signalled tasks, or zero when no PTY was supplied.
 */
int sched_hangup_user_tasks_for_pty(uint32_t pty_id, uint32_t keep_pid);
/**
 * @brief Kill tasks of uid/session_id except keep_pid; returns the count.
 */
int sched_kill_user_tasks_for_logout(uint32_t uid, uint32_t session_id,
                                     uint32_t keep_pid, uint64_t code);
/** @brief Encode a child's exit status for wait, ptrace and signal delivery.
 * @param info Optional output, with the PID translated into viewer.
 * @param task Child whose exit state is protected by scheduler_lock.
 * @param viewer Recipient's PID namespace, nullable when info is NULL.
 * @return Native wait status for a normal exit or fatal signal.
 */
int sched_child_exit_info(struct linux_siginfo *info, const struct task *task,
                          const struct pid_namespace *viewer);
/** @brief Wake the natural parent and tracer groups to recheck their waits.
 * @param child Child whose wait state or eligibility changed.
 * Caller holds scheduler_lock. Does not deliver a signal or release its frame.
 */
void sched_child_wait_notify_locked(const struct task *child);

/* Kernel-only option: arm the current caller for a child event if none is ready.
 * Native wait syscall front doors validate user-supplied flags separately. */
#define SCHED_WAIT_BLOCK 0x10000000u

/**
 * @brief Observe child events or consume a quiescent zombie, logging a successful reap after unlock.
 * @param waiter_pid Waiting task identifier.
 * @param wanted_pid Child or process-group selector using waitpid semantics.
 * @param options Native wait-event flags and optional SCHED_WAIT_BLOCK.
 * @param status Optional output wait status.
 * @param info Optional output child siginfo.
 * @return Child PID on an observed event, zero without a matching child,
 * -2 for an absent waiter, or -RELIEFOS_EAGAIN if no event can be returned yet.
 * KERNEL_SYSCALL_BLOCKED means the blocking caller must recheck after a child
 * event or signal, with no dependency on storage progress.
 * The caller must not hold scheduler_lock; resource teardown and diagnostics
 * execute outside it. WNOWAIT observes without consuming or logging a reap.
 */
int64_t sched_wait_reap(uint32_t waiter_pid, int32_t wanted_pid,
                        uint32_t options, int *status, struct linux_siginfo *info);
struct linux_rusage;
/** @brief Observe or reap only the child named by a retained PID object.
 * @param waiter_pid Calling task ID. @param identity Borrowed PID object.
 * @param options Native wait flags and optional SCHED_WAIT_BLOCK.
 * @param info Optional kernel siginfo output.
 * @param usage Optional kernel resource usage output, written only for an event.
 * @return Child PID, zero without an eligible child, negative errno, or
 * KERNEL_SYSCALL_BLOCKED for an armed blocking wait.
 * Call under execution ownership without scheduler_lock.
 */
int64_t sched_wait_identity(uint32_t waiter_pid, const struct task_identity *identity,
                            uint32_t options, struct linux_siginfo *info,
                            struct linux_rusage *usage);
/** @brief Advance at most budget deferred exited-task slots at an outer gate.
 * @param budget Maximum slots examined, not a count of released tasks.
 */
void sched_cleanup_poll(uint32_t budget);
/** @brief Transfer a loaded post-preparation exec image into its task slot.
 * @param task Current owner. @param prepared Caller-owned prepared task.
 * @return True on transfer; false retains caller ownership. The old MM stays
 * owned until commit or fatal cancellation.
 */
bool sched_exec_stage(struct task *task, struct task *prepared);
/** @brief Borrow a committed exec image. @param task Owner, nullable.
 * @return Borrowed image or NULL, without detaching it.
 */
struct task *sched_exec_staged(const struct task *task);
/** @brief Detach the committed exec image. @param task Owner, nullable.
 * @return Transferred image or NULL for exactly-once commit/cancellation.
 */
struct task *sched_exec_take(struct task *task);
struct socket_send_stage;
/** @brief Borrow a task-owned socket stage. @param task Owner, nullable.
 * @return Borrowed stage or NULL, without transferring it.
 */
struct socket_send_stage *sched_socket_stage(const struct task *task);
/** @brief Transfer a socket stage into an empty task slot.
 * @param task Owner. @param stage Caller-owned stage. @return True on transfer.
 */
bool sched_socket_stage_set(struct task *task, struct socket_send_stage *stage);
/** @brief Detach a task-owned socket stage. @param task Owner, nullable.
 * @return Transferred stage or NULL for completion/cancellation.
 */
struct socket_send_stage *sched_socket_stage_take(struct task *task);
/**
 * @brief Copy up to capacity task summaries into out and report the current tick.
 */
uint32_t sched_snapshot(struct task_snapshot_info *out, uint32_t capacity, uint64_t *tick);
/**
 * @brief Attach user identity and session to task pid.
 */
void sched_set_task_identity(uint32_t pid, const struct reliefos_user_info *user,
                             uint32_t session_id);
/**
 * @brief Attach user identity and session to parent_pid's existing session.
 */
void sched_set_session_identity(uint32_t parent_pid, const struct reliefos_user_info *user,
                                uint32_t session_id);
/**
 * @brief Detach the identity associated with session_id.
 */
void sched_clear_session_identity(uint32_t session_id);
/**
 * @brief Allocate and return a fresh session identifier.
 */
uint32_t sched_next_session_id(void);
/**
 * @brief Print scheduler and task state to the console for debugging.
 */
void sched_dump(void);


/**
 * @brief Set the controlling tty of every thread in a process.
 * @param pid Any thread ID in the process.
 * @param pty_id New controlling tty ID, or zero to detach.
 */
void sched_set_controlling_pty(uint32_t pid, uint32_t pty_id);
/**
 * @brief Clear a stolen controlling tty from all its former processes.
 * @param pty_id Controlling tty to detach.
 */
void sched_clear_controlling_pty(uint32_t pty_id);

#endif
