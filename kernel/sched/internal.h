#include <linux/spinlock.h>
#include <reliefnt/device_mapping.h>
#ifndef RELIEFNT_KERNEL_SCHED_SCHED_C_INTERNAL_H
#define RELIEFNT_KERNEL_SCHED_SCHED_C_INTERNAL_H

/*
 * ReliefOS scheduler implementation: manages kernel and Ring-3 task state.
 * Selects runnable tasks, handles waits/exits, and switches address spaces.
 */
#include <reliefnt/console.h>
#include <reliefnt/sysv_shm.h>
#include <reliefnt/bugcheck.h>
#include <reliefnt/arch.h>
#include <reliefnt/paging.h>
#include <reliefnt/sched.h>
#include <linux/utsname.h>
#include <linux/err.h>
#include <net/net_namespace.h>
#include <reliefnt/loadavg.h>
#include <reliefnt/permissions.h>
#include <reliefnt/storage.h>
#include <reliefnt/syscall.h>
#include <reliefnt/syscall_internal.h>
#include <reliefnt/heap.h>
#include <reliefnt/mm.h>
#include <reliefnt/memory_pressure.h>
#include <reliefnt/memcg.h>
#include <reliefnt/smp.h>
#include <reliefnt/fair_group.h>
#include <reliefnt/usercopy.h>
#include <linux/sched.h>
#include <linux/sched/rt.h>
#include <linux/futex.h>
#include <reliefnt/wait.h>
#include <reliefnt/time.h>
#include <linux/time.h>
#include <linux/signal.h>
#include <linux/errno.h>
#include <linux/fcntl.h>

/* The table grows by moving only pointers; task objects keep stable addresses
 * because wait queues and interrupt paths may retain struct task_struct pointers. */


/* A returning task may skip the full scheduler round only when its own CPU
 * has no pending tick or runnable-task notification. */




/* Per-CPU O(1) mirror of the task owning current_pid[]. Updated at every
 * current_pid write so sched_current_task() and the frame capture avoid a
 * linear task-table scan on each syscall return. */




/* CPU time uses the BSP's USER_HZ reference on every CPU. LAPIC IRQs are
 * preemption requests, not a clock: their rate may differ during calibration
 * or fallback. The BSP samples CPU ownership at the existing 10 ms precision;
 * no unverified cross-CPU TSC interpolation enters CPU usage statistics. */

_Static_assert(RELIEFNT_TICK_HZ == 100, "CPU ticks use Linux USER_HZ=100");







/* A READY task can still be owned by the CPU that just saved its interrupt
 * frame.  Keep that reservation until the owner either reclaims or replaces
 * it; otherwise another CPU can select the same address space concurrently. */
#define SCHED_CPU_NONE UINT32_MAX







/* Waking a task can make it eligible on any CPU allowed by its affinity. Mark
 * every online CPU here so a remote wake cannot be hidden by another CPU's
 * scheduler round. Wake callers are serialized with scheduling either by
 * scheduler_lock or by the kernel execution transaction. */


/* This helper deliberately does not take scheduler_lock: callers must have
 * already serialized their runnable-state transition (or hold that lock). */
















/* EEVDF integration; included by sched.c and serialized by scheduler_lock.
 * Keep task lifecycle/state ownership in sched.c. The queues contain both
 * runnable entities and sleepers whose negative lag has not decayed yet. */


































































#ifdef CONFIG_SWAP
/* Scalar-only continuation for a pre-publication fork COW allocation shortage. */
struct fork_cow_reclaim_state {
    uint64_t cr3, rip;
    uint32_t prefix_pages, minimum_pages;
    bool active;
};
/** @brief Cancel one task's scalar-only suspended fork reclaim state. */
void sched_fork_reclaim_cancel(struct task_struct *task);
#endif

/* Keep the scheduler-private tree node next to its task without changing
 * struct task_struct's size or any externally visible task field offset. */
struct sched_task_object {
    struct task_struct task;
    struct eevdf_node fair_node;
    uint32_t fair_slot; /**< Stable task-table index, including across slot reuse. */
    struct futex_exit_cursor futex_exit;
    struct task_struct *exec_prepared;
    struct socket_send_stage *socket_stage;
    int32_t oom_adjustment, oom_minimum;
    uint64_t oom_victim_epoch;
    uint64_t pressure_address, pressure_free, pressure_stall_tick;
    uint64_t pressure_storage_generation;
    struct memcg_high_work memcg_high;
    uint32_t pressure_cause, pressure_stalls;
    uint64_t pressure_fault_cr3, pressure_fault_rip, pressure_fault_pages[4];
    struct pressure_cursor pressure_fault_cursor[2];
#ifdef CONFIG_SWAP
    struct pressure_headroom_state pressure_headroom;
    struct fork_cow_reclaim_state fork_cow_reclaim;
#endif
    uint64_t event_fault_cr3, event_fault_rip, event_fault_page;
    bool event_fault_active, event_fault_major;
};
_Static_assert(__builtin_offsetof(struct sched_task_object, task) == 0,
               "task must be the first member of its private allocation");

/** @brief Copy an existing policy while the new task remains unpublished.
 * @param child Unpublished destination. @param parent Borrowed source, nullable.
 * Scheduler serialization pins both private task objects; no references move.
 */
static inline void sched_oom_policy_inherit(struct task_struct *child, const struct task_struct *parent)
{
    struct sched_task_object *dst = (struct sched_task_object *)child;
    const struct sched_task_object *src = (const struct sched_task_object *)parent;
    dst->oom_adjustment = src ? src->oom_adjustment : 0;
    dst->oom_minimum = src ? src->oom_minimum : 0;
}









/* All helpers run under scheduler_lock. Reading statistics must not advance
 * EEVDF runtime or renew its deadlines. scheduler_ticks needs no clock lock. */






























































/* Publish one group-exit notification, after the last user frame retires.
 * Individual pthread exits and sibling destruction during exec are silent. */














































































































































struct cpu_runtime_accounting {
    uint64_t last_tick;
    uint64_t last_usec;
    uint64_t busy_ticks;
    uint64_t idle_ticks;
    uint64_t user_ticks, system_ticks;
    bool kernel_mode;
    bool started;
    bool dispatching;
};

extern struct task_struct **tasks;
extern uint32_t task_count;
extern uint32_t task_capacity;
/* One bit per task slot, stored after the pointer table under scheduler_lock. */
#define FAIR_CANDIDATE_WORDS(n) (((n) + 63u) / 64u)
extern uint64_t *fair_candidates;
extern uint32_t next_pid;
extern uint64_t proc_created, proc_switches;
extern uint32_t proc_last_pid;
extern uint32_t current_pid[SMP_MAX_CPUS];
extern struct task_struct *current_task[SMP_MAX_CPUS];
extern uint32_t next_session_id;
extern uint64_t scheduler_ticks;

/* Conservative deadline hints. Zero forces an initial scan; cancellations
 * may leave an earlier hint and cost one extra scan, never a late expiry. */
extern uint64_t scheduler_next_wake_tick;
extern uint64_t scheduler_next_alarm_tick;
extern uint64_t scheduler_next_posix_timer_tick;

/**
 * @brief Include a newly armed deadline in a scheduler-lock-owned hint.
 * @param next Required hint; zero requests an unconditional next scan.
 * @param deadline Absolute expiry tick, or zero for a disarmed timeout.
 * No lock, allocation, callback or ownership change occurs. Existing earlier
 * hints remain valid after cancellation or task/identity retirement.
 */
static inline void sched_deadline_include(uint64_t *next, uint64_t deadline)
{
    if (deadline && deadline < *next) *next = deadline;
}
extern uint64_t scheduler_loads[3];
extern struct cpu_runtime_accounting cpu_accounting[SMP_MAX_CPUS];
extern raw_spinlock_t scheduler_lock;
extern struct eevdf_queue fair_queues[SMP_MAX_CPUS];
extern uint32_t fair_active_tasks[SMP_MAX_CPUS];
extern struct task_struct *fair_running[SMP_MAX_CPUS];
extern uint64_t fair_started[SMP_MAX_CPUS];
extern uint64_t fair_clock;
/* Scheduler-lock-owned extension of the shared ACPI PM clock. */
struct fair_clock_reference {
    uint64_t microseconds, remainder;
    uint32_t last, mask;
    bool valid;
};
extern struct fair_clock_reference fair_reference;
/* Anchor the architecture clock once to the shared boot-relative domain. */
struct fair_arch_clock_reference {
    uint64_t boot_us, arch_us;
    bool valid;
};
extern struct fair_arch_clock_reference fair_arch_reference;

void sched_truncate_file_mappings(const struct storage_node *node, uint64_t size);

bool thread_group_pending(uint32_t tgid, const struct task_struct *except);

uint32_t scheduler_cpu_index(void);

/** @brief Publish readiness and coalesce remote reschedule IPIs until selection.
 * IRQ/task callers hold scheduler_lock or the execution transaction around the
 * state change. Local CPU needs no IPI; offline CPUs are ignored. No remote
 * completion wait, allocation or task/frame ownership transfer.
 */
void sched_request_reschedule_all_online(void);

/** @brief Kick a newly woken task's frame owner or eligible CPUs.
 * @param task Live READY task under scheduler_lock after a blocked-task wake.
 * Prefer an allowed idle CPU, then an eligible existing fair queue, before
 * broadcasting an unreserved user wake.
 * Batch tasks only prompt selection on their own CPU reservation or an idle
 * CPU. Selection still uses the normal affinity and work-stealing rules.
 */
void sched_request_reschedule_for_wake(const struct task_struct *task);

/** @brief Inherit the parent's policy, nice value and custom fair slice.
 * @param child Unpublished child with its own run-queue entity.
 * @param parent Stable parent under scheduler_lock.
 * Reset-on-fork also clears a custom fair slice and the child's reset flag.
 */
static inline void task_inherit_sched(struct task_struct *child, const struct task_struct *parent)
{
    child->policy = parent->policy;
    child->static_prio = parent->static_prio;
    child->rt_priority = parent->rt_priority;
    if (parent->sched_reset_on_fork) {
        if (rt_policy(child->policy)) {
            child->policy = SCHED_NORMAL;
            child->rt_priority = 0;
            child->static_prio = DEFAULT_PRIO;
        } else if (task_nice(child) < 0) {
            child->static_prio = DEFAULT_PRIO;
        }
    }
    child->prio = child->normal_prio = rt_policy(child->policy) ?
        MAX_RT_PRIO - 1 - (int)child->rt_priority : child->static_prio;
    child->rt = (struct sched_rt_entity){ .time_slice = sched_rr_timeslice };
    INIT_LIST_HEAD(&child->rt.run_list);
    raw_spin_lock_init(&child->pi_lock);
    child->pi_waiters = RB_ROOT_CACHED;
    child->pi_top_task = NULL;
    child->pi_blocked_on = NULL;
    child->fair.slice_ns = parent->sched_reset_on_fork ? 0 : parent->fair.slice_ns;
    child->sched_reset_on_fork = false;
}

void sched_notify_runnable(void);

bool sched_current_cpu_needs_resched(void);

uint64_t sched_user_task_count(uint32_t uid);

/** @brief Check a task against the global per-UID process quota.
 * @param task Borrowed task under scheduler_lock, nullable.
 * @return True at the soft limit unless the global root UID or an initial namespace capability exempts it.
 */
bool task_nproc_denied_locked(const struct task_struct *task);

uint64_t sched_all_cpu_mask(void);

bool task_cpu_allowed(const struct task_struct *task, uint32_t cpu);

uint32_t scheduler_current_pid(void);

/**
 * @brief Read nondecreasing fairness microseconds from the shared PM clock.
 * @return Global scheduling time, retaining the legacy floor on source loss.
 * Caller holds scheduler_lock or exclusive boot ownership; never a user clock.
 */
uint64_t fair_now(void);

void fair_account_cpu(uint32_t cpu, uint64_t now);

void fair_stop_cpu(uint32_t cpu);

/** @brief Remove a retiring slot from the fair queues and candidate bitmap. */
void fair_forget(struct task_struct *task);
/* The scheduler lock protects run queue membership and priority changes. */
void init_rt_rq(unsigned int cpu);
void rt_mutex_adjust_pi_locked(struct task_struct *task);
void sched_change_prio(struct task_struct *task, int prio);
void sched_rt_sync_task(struct task_struct *task, bool runnable);
void sched_rt_account(unsigned int cpu, struct task_struct *task, u64 start, u64 now);
void dequeue_task_rt(struct task_struct *task);
void yield_task_rt(struct task_struct *task);
struct task_struct *pick_next_task_rt(unsigned int cpu, u64 *refill);
void fair_reweight_task(struct task_struct *task);

/** @brief Settle runtime and reconcile fair candidates in task-table order.
 * @param refill Optional in/out deadline for the next cgroup budget refill.
 * Caller holds scheduler_lock.
 */
void fair_sync(uint64_t *refill);

/** @brief Choose local fair work or steal eligible unreserved work.
 * @param cpu CPU making the scheduling decision.
 * @param refill Optional in/out deadline for the next cgroup budget refill.
 * @return Borrowed eligible task under scheduler_lock, or NULL.
 */
struct task_struct *fair_select(uint32_t cpu, uint64_t *refill);

struct task_vma *sched_task_vma_at(struct task_struct *task, uint32_t index);

uint32_t sched_task_vma_capacity(const struct task_struct *task);

void sched_task_vma_release(struct task_struct *task);

/**
 * @brief Share provider-independent device backing with a copied VMA.
 * @param dst Child VMA whose device reference has not yet been acquired.
 * @param src Parent retaining its original backing reference.
 * @return Zero or negative errno with dst unchanged on failure. Execution-owned
 * task context; no backend callback, allocation or registry lock across sharing.
 */
int sched_task_vma_retain_device(struct task_vma *dst,
                                       const struct task_vma *src);

/** @brief Resolve a Linux descriptor number without acquiring a description.
 * @param task Owner under the execution lock. @param fd Linux fd, not array index.
 * @return Borrowed live slot or NULL. Includes stdio and the grown file table.
 */
struct task_file *task_file_for_fd(struct task_struct *task, int fd);




/**
 * @brief Copy name into the task's fixed buffer (bounded, NUL-terminated) and point task->name at it.
 */
void task_copy_name(struct task_struct *task, const char *name);

/**
 * @brief Copy cwd into the task's fixed buffer, defaulting an empty or NULL value to "/".
 */
void task_copy_cwd(struct task_struct *task, const char *cwd);

/**
 * @brief Copy path into the task's fixed buffer, NUL-terminating even for a NULL source.
 */
void task_copy_path(struct task_struct *task, const char *path);

/**
 * @brief Bounded, always-NUL-terminated copy used for username and home identity strings.
 */
void task_copy_identity_text(char *dst, size_t cap, const char *src);

/**
 * @brief Clear task identity and capabilities while retaining its owning user namespace.
 * @param task Execution-owned task, nullable. Releases supplemental groups.
 */
void task_clear_identity(struct task_struct *task);

/**
 * @brief Inherit identity and independent held root/cwd paths from a parent.
 * @param task New task with private filesystem state under execution ownership.
 * @param parent Stable source task; NULL leaves the destination unchanged.
 * Retains groups, the owning user namespace and path references. The destination
 * initially has no owned credential references. Caller serializes publication.
 */
void task_copy_identity_from_parent(struct task_struct *task, const struct task_struct *parent);

/**
 * @brief Reset the task table, pid/session counters, and tick statistics to their initial state.
 */
void sched_init(void);

void task_fair_bind(struct task_struct *task);

void task_fair_reset(struct task_struct *task);

/**
 * @brief Clear every byte of a task struct so it starts from a well-defined zero state.
 */
void task_zero(struct task_struct *task);

/** @brief Settle local CPU usage under scheduler_lock.
 * @param cpu CPU whose previous interval is charged.
 * @return Timestamp for bandwidth checks, or zero when cgroups do not need it.
 */
uint64_t cpu_accounting_settle(uint32_t cpu);
/** @brief Account and arm the next CPU bandwidth check under scheduler_lock.
 * @param cpu Current CPU. @param now Timestamp used to settle this CPU.
 * @return True if its task has bandwidth to run.
 */
bool cpu_accounting_user_return_locked(uint32_t cpu, uint64_t now);

/** @copydoc sched_cpu_accounting_sync_locked */
void sched_cpu_accounting_sync_locked(void);

/** @brief Transfer a recycled nonleader's CPU time to its published leader.
 * @param task Borrowed fully retired task, or NULL. Its counters are consumed.
 * Caller holds scheduler_lock and has established group quiescence; performs
 * no allocation, I/O or additional locking.
 */
void cpu_accounting_retire_thread(struct task_struct *task);

/** @brief Read thread or group CPU time without recursively taking its lock.
 * @param task Borrowed published task, or NULL for zero counters.
 * @param process Include group members and retained retired-thread CPU time.
 * @param user Required kernel output for user ticks.
 * @param system Required kernel output for kernel ticks.
 * Caller holds scheduler_lock; settles per-CPU counters, with no allocation,
 * I/O or reference transfer.
 */
void cpu_accounting_task_times_locked(const struct task_struct *task, bool process,
                                      uint64_t *user, uint64_t *system);
/** @brief Read settled CPU ticks without resampling the running CPUs.
 * @param task Clock target. @param process True for thread-group CPU time.
 * @param user Output for user ticks. @param system Output for system ticks.
 * Caller holds scheduler_lock and has settled CPU accounting for this sample.
 */
void cpu_accounting_task_times_cached_locked(const struct task_struct *task, bool process,
                                             uint64_t *user, uint64_t *system);
/** @brief Resolve a native CPU clock to a task under scheduler_lock.
 * @param caller Calling thread. @param clock Fixed or encoded CPU clock ID.
 * @param resolution Require the target rules for getres and timer creation.
 * @param process True on return for a process clock.
 * @param kind Receives PROF (0), VIRT (1), or SCHED (2).
 * @return Borrowed task, or NULL when the clock cannot name the target.
 */
struct task_struct *cpu_clock_task_locked(struct task_struct *caller, int32_t clock, bool resolution,
                                   bool *process, unsigned *kind);

/** @brief Drop the resource-limit reference only when a task is reaped/recycled. */
void task_release_limits(struct task_struct *task);

/**
 * @brief Allocate an unused PID above the initial child reaper, or zero on exhaustion.
 */
uint32_t task_allocate_pid(void);

/**
 * @brief Recycle a fully retired task or allocate a stable zeroed task record.
 * @return Borrowed unpublished task slot, or NULL on allocation/size failure.
 * Caller holds scheduler_lock. Invalidates old PID identities before reuse;
 * does not perform filesystem/device resource teardown or backend I/O.
 * Recycling releases the retired task's owning user namespace reference.
 */
struct task_struct *alloc_task_slot(void);

/**
 * @brief Allocate a stopped kernel task retaining its supplied stack and CPU.
 * @param name Task name. @param entry Kernel entry. @param low Stack start.
 * @param top Exclusive stack top. @param cpu Bound CPU. @return Task or NULL.
 */
struct task_struct *sched_create_kernel_task(const char *name,uint64_t entry,uint64_t low,uint64_t top,uint32_t cpu);

/**
 * @brief Prepare an unpublished user task and its address space; return PID or negative errno.
 * A prepared child retains its parent's owning user namespace.
 */
int64_t sched_create_user_task(const char *name, uint64_t entry, uint64_t stack_top,
                                uint32_t parent_pid, uint32_t flags);

/**
 * @brief Finish a child-side CLONE_VFORK wait under scheduler_lock.
 *
 * Linux completes tsk->vfork_done from mm_release() on both the exec and the
 * final exit path.  The parent is woken only from TASK_BLOCKED; a parent that
 * was concurrently killed or stopped keeps its terminal/job-control state and
 * simply loses the stale child pointer and invalidates OOM snapshots.
 * @param child Execution-owned child, nullable, under scheduler_lock.
 */
uint32_t vfork_child_done_locked(struct task_struct *child);

/** @brief Drop a dying parent's vfork link and invalidate OOM snapshots.
 * @param parent Execution-owned parent, nullable, under scheduler_lock.
 */
void vfork_parent_exit_locked(struct task_struct *parent);

/**
 * @brief Public non-locking wrapper used by exec/exit lifecycle code.
 *
 * Called with the scheduler unlocked after the child is committed to exec or
 * terminally exiting.  Keep the link cleared even when the parent already
 * died: a later task slot reuse must never observe a stale parent pointer.
 * @param child Execution-owned child, nullable; no ownership is transferred.
 */
void sched_vfork_child_done(struct task_struct *child);

/** @brief Prepare independent paths in a new managed mount namespace.
 * @param task Source task whose filesystem state is borrowed.
 * @param owner Borrowed user scope retained by the new graph, NULL for initial.
 * @param out Empty output that owns the new namespace, root and cwd on success.
 * @return Zero or the original VFS error, leaving the source and output intact.
 * Requires execution ownership without scheduler_lock; rollback can put mounts.
 */
int sched_task_fs_snapshot(const struct task_struct *task, struct user_namespace *owner,
                           struct task_fs_paths *out);

/** @brief Detach and release owned namespace and path references.
 * @param paths Owned state to clear before final provider puts.
 * Requires execution ownership without scheduler_lock if state is not empty.
 */
void sched_task_fs_paths_put(struct task_fs_paths *paths);

int64_t sched_fork_current(const struct trap_frame *frame);

int64_t sched_vfork_current(const struct trap_frame *frame);

/**
 * @brief Attach an in-memory image and its length to the task with the given pid.
 */
void sched_set_task_image(uint32_t pid, const void *image, size_t image_len);

/**
 * @brief Record the storage node backing a task's image and flag it for a lazy load.
 */
void sched_set_task_image_node(uint32_t pid, const struct storage_node *node);

/**
 * @brief Copy path into the task's fixed path field, resolving the task by pid.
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
int sched_copy_task_exec_params(struct task_struct *task,
                                uint32_t argc, char *const argv[],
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
int sched_set_task_exec_params(uint32_t pid, uint32_t argc, char *const argv[],
                                uint32_t envc, char *const envp[],
                                const char *data, uint32_t data_len);

/**
 * @brief Create the pid-0 kernel idle task and mark it the running task.
 */
void sched_create_idle_task(void);

/**
 * @brief Make pid the running task and demote every other RUNNING task back to READY.
 */
void sched_set_running(uint32_t pid);

void sched_mark_orphaned_group(uint32_t group);

/**
 * @brief Publish terminal task state and log its first exit after releasing the scheduler lock.
 * @param pid Task identifier; PID 1 panics and an absent PID has no exit event.
 * @param code Exit status; repeated calls retain the existing status-update and cleanup semantics.
 * The caller must not hold scheduler_lock. Capture a bounded diagnostic under
 * that lock; defer resource release until the CPU reservation is quiescent.
 */
void sched_exit(uint32_t pid, uint64_t code);

/**
 * @brief Release a quiescent task's resources once and invalidate OOM snapshots.
 * @param task Execution-owned task or NULL; no scheduler lock across teardown.
 */
void sched_release_task_resources(struct task_struct *task);

void sched_exit_group(uint32_t tgid, uint64_t code);

int sched_prepare_exec_current(struct task_struct *task);

/**
 * @brief Commit exec after its final fallible check and release the old mm/VMA pins.
 * @param task Execution-owned current task; saved graphics user pointers are canceled.
 * @param replacement Prepared address space transferred to task without retaining it.
 * @return None; caller cannot resume the replaced image after this commit.
 * @note Task context without scheduler locks across cleanup; releases the vfork
 * parent and switches to kernel CR3 before dropping the former address space;
 * the resulting MM membership change invalidates OOM snapshots.
 */
void sched_exec_replace_mm(struct task_struct *task, const struct mm_struct *replacement);

/** @brief Wake signalfd readers attached to the mask updater's shared sighand. */
void sched_signalfd_reconfigure(struct task_struct *updater);

/** @brief Ready eligible blocked group members after queueing a process signal.
 * @param tgid Global thread-group ID. @param bit Bit for the queued signal.
 * Caller holds scheduler_lock across the readiness scan and publication.
 */
void sched_wake_process_signal(uint32_t tgid, uint64_t bit);

/** @brief Make a group recheck child waits after a relationship change.
 * @param tgid Global thread-group ID. Caller holds scheduler_lock.
 */
void sched_wake_child_waiters_locked(uint32_t tgid);

/** @brief Report a waitable group exit once to its current parent.
 * @param leader Group leader, nullable. Caller holds scheduler_lock.
 */
void sched_notify_parent_exit_locked(struct task_struct *leader);
/** @brief Report group exit after a member finishes cleanup.
 * @param task Retiring member, retained by caller. Takes scheduler_lock.
 */
void sched_notify_parent_exit(struct task_struct *task);

void sched_itimer_task(struct task_struct *task, const struct linux_itimerval *value, struct linux_itimerval *old);

uint32_t sched_alarm_task(struct task_struct *task, uint32_t seconds);

void sched_alarm_rearm(struct task_struct *task);

void sched_alarm_expire(void);

/** @brief Check active process interval timers after settling CPU time under scheduler_lock. */
void sched_cpu_itimers_expire(void);
/** @brief Retire the process interval timers when the last thread exits.
 * @param task Last thread, under execution ownership.
 */
void sched_cpu_itimers_exit(struct task_struct *task);

int sched_timer_create(struct task_struct *task, int32_t clockid, int32_t notify,
                       int32_t signo, int32_t target_pid, uint64_t value,
                       int32_t *timerid);

int sched_timer_delete(struct task_struct *task, int32_t timerid);

int sched_timer_settime(struct task_struct *task, int32_t timerid, uint32_t flags,
                        const struct linux_itimerspec *value,
                        struct linux_itimerspec *old);

int sched_timer_gettime(struct task_struct *task, int32_t timerid,
                        struct linux_itimerspec *value);

int sched_timer_getoverrun(struct task_struct *task, int32_t timerid);

void sched_posix_timer_expire(void);

/** @brief Account a tick and queue expirations; signal actions run on return to user mode. */
void sched_on_tick(void);

/**
 * Request local-APIC preemption. The BSP PIT alone advances wall time,
 * sleepers and CPU usage; an AP tick must never manufacture CPU time.
 */
void sched_on_cpu_tick(void);

/**
 * @brief Return the total number of scheduler ticks since init.
 */
uint64_t sched_tick_count(void);

/**
 * @brief Read a consistent snapshot of the Linux Q16 load averages.
 * @param loads Output array of three 1/5/15-minute averages; must not be NULL.
 * @return None. The scheduler lock serializes readers with BSP tick sampling.
 */
void sched_load_averages(uint64_t loads[3]);

void sched_yield_current(void);

/**
 * @brief Request a normal scheduling decision on the current CPU.
 * @note The caller holds the IRQ-disabled syscall execution transaction and
 *       will soon reach the normal user-return scheduling boundary. This
 *       changes only the local reschedule flag; it does not yield the task or
 *       alter scheduler accounting, task state, or remote CPU flags.
 */
void sched_request_reschedule_current(void);

/**
 * @brief Write the accumulated busy and idle tick counters into the caller's outputs.
 */
void sched_cpu_ticks(uint64_t *busy_ticks, uint64_t *idle_ticks);

void sched_cpu_ticks_per_cpu(uint64_t *busy_ticks, uint64_t *idle_ticks,
                             uint32_t capacity);

void sched_cpu_runtime_snapshot(uint64_t *busy_ticks, uint64_t *idle_ticks,
                                uint32_t *current_pids, uint32_t *ready_counts,
                                uint32_t capacity);

uint64_t sched_task_cpu_ticks(const struct task_struct *task, bool process);

/**
 * @brief Count tasks by RUNNING/READY/BLOCKED state and report each plus the total count.
 */
void sched_task_counts(uint32_t *out_task_count, uint32_t *running_tasks,
                       uint32_t *ready_tasks, uint32_t *sleeping_tasks);

/**
 * @brief Read the current CPU execution-context task identity.
 * @return Current pid, including zero before the first task switch or for idle execution.
 * @par Context
 * Boot/task/IRQ snapshot without allocation or reference acquisition. Caller must not migrate across a multi-step use of this identity.
 */
uint32_t sched_current_pid(void);

int sched_get_task_affinity(uint32_t pid, uint64_t *mask);

int sched_set_task_affinity(uint32_t pid, uint64_t mask);

/**
 * @brief Look up a PID under task-table lifetime protection, or NULL when absent.
 */
struct task_struct *sched_find(uint32_t pid);

/**
 * @brief Return the first task whose name matches, or NULL when none does.
 */
struct task_struct *sched_find_by_name(const char *name);

/**
 * @brief Return the live user task whose path matches exactly, or NULL.
 */
struct task_struct *sched_find_by_path(const char *path);

/**
 * @brief Return the live user task whose path's basename matches, or NULL.
 */
struct task_struct *sched_find_by_path_basename(const char *basename);


/**
 * @brief Borrow the current CPU task with the historical idle-task lookup fallback.
 * @return Borrowed current task, idle task, or NULL when no matching task exists.
 * @par Context
 * Caller retains the execution transaction or scheduler lifetime protection through use. No task reference is acquired and the pointer must not survive scheduling or task retirement.
 */
struct task_struct *sched_current_task(void);

/**
 * Save the interrupted Ring-3 state before its CPU releases the task. The
 * frame copy and ownership change share one scheduler-lock transaction so no
 * other CPU can claim a partially published return context.
 */
bool sched_capture_current_user_frame(const struct trap_frame *frame);

/**
 * Save a syscall/timer return frame while preserving the current CPU's fair
 * accounting interval.  This fast path is deliberately narrower than full
 * capture: callers must schedule normally for signals, newly runnable work,
 * a blocked/exited task, an image replacement, or an affinity change.
 */
bool sched_try_resume_current_user_frame(const struct trap_frame *frame);

/**
 * A remote exit may mark a task terminal while it is still executing in
 * Ring-3 on this CPU.  Keep its address space and descriptor table alive
 * until this CPU reaches a scheduling boundary, then drop only this CPU's
 * reservation.  Reapers and slot recycling require running_cpu == NONE.
 */
void sched_quiesce_exited_current(void);

/**
 * @brief Select this CPU's earliest eligible deadline and retire the old task.
 * Caller holds the execution transaction with interrupts disabled and has
 * saved the live frame. scheduler_lock serializes ownership publication;
 * a handoff between tasks sharing the exact MM can preserve the loaded root.
 * @return Reserved user task, or NULL after retiring into the kernel CR3.
 */
struct task_struct *sched_select_next_user(void);

/**
 * @brief Retry selection without bypassing EEVDF eligibility or CPU ownership.
 */
struct task_struct *sched_reclaim_current_user(void);

/**
 * @brief Return a pointer to the task's saved trap frame, or NULL for a NULL task.
 */
struct trap_frame *sched_task_frame(struct task_struct *task);

/**
 * @brief Return the task's address-space CR3, or 0 for a NULL task.
 */
uint64_t sched_task_cr3(struct task_struct *task);

/**
 * @brief Wake a non-exited task: clear its wait state and set it READY.
 */
void sched_block_current(void);

/**
 * @brief Publish signal-wait sleep before rechecking pending notifications.
 * @param deadline Absolute tick deadline, or zero for no timeout.
 */
void sched_signal_wait_current(uint64_t deadline);

/**
 * @brief Wake a published interruptible wait without resuming stopped/exited tasks.
 * @param task Task pinned by the kernel execution lock; it may still be retiring on another CPU.
 */
void sched_wake_interruptible(struct task_struct *task);

void sched_mark_ready(uint32_t pid);

/**
 * @brief Put the current task to sleep until wake_tick (no-op for the idle or an exited task).
 */
void sched_sleep_current_until(uint64_t wake_tick);

/**
 * @brief Terminate a user task by pid, returning a negative error for idle/services/exited/self.
 */
int sched_kill_user_task(uint32_t pid, uint64_t code);

/**
 * @brief Record a POSIX signal on a user task, handling STOP/CONT state changes and fatal signals.
 */
int sched_signal_user_task(uint32_t pid, int signal_number);

void sched_signal_discard(struct task_struct *task, int signal_number);

void sched_signal_job_control(uint32_t tgid, int signal_number);

int sched_signal_user_process(uint32_t tgid, int signal_number);

/**
 * @brief Queue process-directed siginfo using the addressed PID or TID's thread group.
 * @param pid Addressed task whose credentials and limits govern the send.
 * @param signal_number Native signal number, zero for an existence probe.
 * @param info Explicit signal data, or NULL for a kernel notification.
 * @return Zero on success, or a negative target/queue error.
 */
int sched_signal_user_process_info(uint32_t pid, int signal_number,
                                   const struct linux_siginfo *info);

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
 * @brief Signal every user task in a group the caller owns; returns the count or a negative error.
 */
int sched_signal_kernel_group(uint32_t process_group, int signal_number);

int64_t sched_process_group_session(uint32_t process_group);

int sched_process_group_orphaned(uint32_t process_group);

/** @brief Send to a process group after checking CAP_KILL in each target's namespace. */
int sched_signal_process_group(uint32_t sender_pid, uint32_t process_group,
                               int signal_number);

/**
 * @brief Move a caller-controlled task into an existing or newly created process group.
 */
int sched_set_process_group(uint32_t caller_pid, uint32_t pid,
                            uint32_t process_group);

/**
 * @brief Return the process group of pid (0 = current), or a negative error.
 */
int64_t sched_process_identity(uint32_t pid, bool session);

int64_t sched_get_process_group(uint32_t pid);

/**
 * @brief Make the calling task the leader of a new session and process group.
 */
int64_t sched_create_process_session(uint32_t pid);




/**
 * @brief Return the process session of pid, or a negative error.
 */
int64_t sched_get_process_session(uint32_t pid);

/**
 * @brief Read or set a user task's nice-style priority, clamping new values to [-20, 19].
 */
int sched_task_priority(uint32_t pid, int priority, int set);



/**
 * @brief Kill every non-service user task in this uid/session except keep_pid.
 */
int sched_kill_user_tasks_for_logout(uint32_t uid, uint32_t session_id,
                                     uint32_t keep_pid, uint64_t code);

/**
 * @brief Observe child events or consume a quiescent zombie, logging a successful reap after unlock.
 * @param waiter_pid Waiting task identifier.
 * @param wanted_pid Child or process-group selector using waitpid semantics.
 * @param options Wait-event selection and WNOWAIT flags.
 * @param status Optional output wait status.
 * @param info Optional output child siginfo.
 * @return Child PID on an observed event, zero without a matching child,
 * -2 for an absent waiter, or -RELIEFOS_EAGAIN while a matching child is pending.
 * The caller must not hold scheduler_lock; resource teardown and diagnostics
 * execute outside it. WNOWAIT observes without consuming or logging a reap.
 */
int64_t sched_wait_reap(uint32_t waiter_pid, int32_t wanted_pid,
                        uint32_t options, int *status, struct linux_siginfo *info);

/**
 * @brief Fill out[] with up to capacity task snapshots, storing the tick count via tick.
 */
uint32_t sched_snapshot(struct task_snapshot_info *out, uint32_t capacity, uint64_t *tick);

/**
 * @brief Set a task's uid/role/session/username/home from user, or clear it when user is empty.
 */
void sched_set_task_identity(uint32_t pid, const struct reliefos_user_info *user,
                             uint32_t session_id);

/**
 * @brief Apply identity to the given task and its non-service children in a session.
 */
void sched_set_session_identity(uint32_t parent_pid, const struct reliefos_user_info *user,
                                uint32_t session_id);

/**
 * @brief Clear identity and reset cwd for every non-service task in this session.
 */
void sched_clear_session_identity(uint32_t session_id);

/**
 * @brief Return the next session id, wrapping past zero back to 1.
 */
uint32_t sched_next_session_id(void);

/**
 * @brief Print one console line per task with pid, identity, name, state, and flags.
 */
void sched_dump(void);



#endif
