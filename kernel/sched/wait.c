#include <reliefnt/export.h>
#include "internal.h"
#include <reliefnt/cgroup.h>
#include <linux/resource.h>
#include <linux/wait.h>
#include <linux/ptrace.h>

static void sched_wait_info(struct linux_siginfo *info, const struct task *task, int status,
                            const struct pid_namespace *viewer);


/**
 * @brief Mark the current live non-idle task blocked with no timed wakeup.
 * Execution-owned task context. Updates state under scheduler_lock; idle, absent or exited tasks are ignored. Scheduling occurs at the normal return boundary, not inside this function.
 */
void sched_block_current(void)
{
    uint64_t flags;
    kernel_spin_lock_irqsave(&scheduler_lock, &flags);
    struct task *task = sched_current_task();
    if (!task || task->pid == 0 || task->state == TASK_EXITED) {
        kernel_spin_unlock_irqrestore(&scheduler_lock, flags);
        return;
    }
    task->wake_tick = 0;
    task->child_waiting = false;
    task->state = TASK_BLOCKED;
    kernel_spin_unlock_irqrestore(&scheduler_lock, flags);
}

/** @brief Wake a blocked task without reviving stopped/exited/vfork-wait tasks.
 * @param task Borrowed task pinned by execution/wait lifetime, nullable.
 * IRQ/task safe scheduler-lock transaction; publishes readiness before
 * notifying the frame owner or an idle CPU where possible. No allocation,
 * callback or ownership transfer.
 */
bool sched_try_wake_interruptible(struct task *task)
{
    uint64_t flags;
    bool woke = false;
    kernel_spin_lock_irqsave(&scheduler_lock, &flags);
    if (task && task->state == TASK_BLOCKED && !task->vfork_child) {
        task->wake_tick = 0;
        sched_task_set_state_locked(task, TASK_READY);
        sched_request_reschedule_for_wake(task);
        woke = true;
    }
    /* running_cpu prevents another CPU from claiming a not-yet-retired frame. */
    kernel_spin_unlock_irqrestore(&scheduler_lock, flags);
    return woke;
}

void sched_wake_interruptible(struct task *task)
{
    (void)sched_try_wake_interruptible(task);
}

/** @brief Make a stopped or blocked task runnable for an admitted fatal signal.
 * @param task Execution-owned task. Never releases a running CPU reservation.
 */
void sched_wake_fatal(struct task *task)
{
    uint64_t flags;
    kernel_spin_lock_irqsave(&scheduler_lock, &flags);
    if (task && !task->vfork_child && !task->ptrace_stopped &&
        (task->state == TASK_BLOCKED || task->state == TASK_STOPPED)) {
        task->wake_tick = 0;
        sched_task_set_state_locked(task, TASK_READY);
        sched_request_reschedule_all_online();
    }
    kernel_spin_unlock_irqrestore(&scheduler_lock, flags);
}

void sched_mark_ready(uint32_t pid)
{
    uint64_t flags;
    kernel_spin_lock_irqsave(&scheduler_lock, &flags);
    struct task *task = sched_find(pid);
    if (!task || task->state == TASK_EXITED || task->ptrace_stopped || task->vfork_child) {
        kernel_spin_unlock_irqrestore(&scheduler_lock, flags);
        return;
    }
    /* A running task is already runnable.  In particular, an event emitted
     * by CPU0 must not publish a task currently executing on CPU1 as READY:
     * doing so lets a third CPU claim its address space and eventually return
     * through a corrupted trap frame. */
    if (task->state == TASK_RUNNING) {
        kernel_spin_unlock_irqrestore(&scheduler_lock, flags);
        return;
    }
    /* A wakeup may race the owner's syscall epilogue. Publish readiness,
     * but never release another CPU's still-live frame/CR3 reservation. */
    task->wake_tick = 0;
    sched_task_set_state_locked(task, TASK_READY);
    /* A newly runnable task must be considered for scheduling on the next
     * return-to-user boundary; the syscall fast-path skips the scheduler round
     * only while this is clear (plus the per-tick re-evaluation below). */
    sched_request_reschedule_for_wake(task);
    kernel_spin_unlock_irqrestore(&scheduler_lock, flags);
}

/**
 * @brief Block the current live non-idle task until an absolute scheduler tick.
 * @param wake_tick Absolute wake tick; zero retains the untimed-blocked convention.
 * Execution-owned task context. Scheduler lock protects state/wake_tick; absent, idle or exited tasks are ignored. CPU ownership stays reserved until the normal saved-frame scheduling boundary.
 */
void sched_sleep_current_until(uint64_t wake_tick)
{
    uint64_t flags;
    kernel_spin_lock_irqsave(&scheduler_lock, &flags);
    struct task *task = sched_current_task();
    if (!task || task->pid == 0 || task->state == TASK_EXITED) {
        kernel_spin_unlock_irqrestore(&scheduler_lock, flags);
        return;
    }
    task->wake_tick = wake_tick;
    task->child_waiting = false;
    sched_deadline_include(&scheduler_next_wake_tick, wake_tick);
    /* Keep the CPU reservation until the interrupt frame is captured by
     * userland_schedule_from_frame().  Clearing it here would make that
     * capture look like a second CPU owns the task. */
    task->state = TASK_BLOCKED;
    kernel_spin_unlock_irqrestore(&scheduler_lock, flags);
}

/** @brief Ready threads parked on child events in either affected group.
 * @param parent Natural parent's TGID, zero if none.
 * @param tracer Tracer's TGID, zero if none. Caller holds scheduler_lock.
 * The waiter rechecks its own PID, pgrp and event selectors on resumption.
 */
static void sched_wake_child_groups_locked(uint32_t parent, uint32_t tracer)
{
    if (!parent && !tracer) return;
    for (uint32_t i = 0; i < task_count; ++i) {
        struct task *task = tasks[i];
        if (!task->child_waiting || task->state != TASK_BLOCKED || task->vfork_child)
            continue;
        uint32_t tgid = sched_task_tgid(task);
        if (tgid != parent && tgid != tracer) continue;
        task->wake_tick = 0;
        sched_task_set_state_locked(task, TASK_READY);
        sched_request_reschedule_for_wake(task);
    }
}

/** @copydoc sched_wake_child_waiters_locked */
void sched_wake_child_waiters_locked(uint32_t tgid)
{
    sched_wake_child_groups_locked(tgid, 0);
}

/** @copydoc sched_child_wait_notify_locked */
void sched_child_wait_notify_locked(const struct task *child)
{
    uint32_t parent = child->pid == sched_task_tgid(child) ? child->parent_pid : 0;
    const struct task *tracer = child->ptrace_tracer_pid ? sched_find(child->ptrace_tracer_pid) : NULL;
    sched_wake_child_groups_locked(parent, tracer ? sched_task_tgid(tracer) : 0);
}

/** @brief Arm a wait after checking the child table under scheduler_lock.
 * @param waiter Current running task; its CPU reservation survives the park.
 * Signal and child wakes both serialize readiness under scheduler_lock.
 */
static void sched_park_child_wait_locked(struct task *waiter)
{
    waiter->wake_tick = 0;
    waiter->child_waiting = true;
    __atomic_store_n(&waiter->state, TASK_BLOCKED, __ATOMIC_SEQ_CST);
    uint64_t pending = __atomic_load_n(&waiter->pending_signals, __ATOMIC_SEQ_CST) |
        __atomic_load_n(sched_task_process_pending(waiter), __ATOMIC_SEQ_CST);
    if (pending & ~waiter->blocked_signals)
        sched_task_set_state_locked(waiter, TASK_READY);
}

/** @brief Format a child event as native SIGCHLD siginfo without user access.
 * @param info Optional kernel output; NULL leaves the event unformatted.
 * @param task Borrowed child whose PID and UID identify the event.
 * @param status Encoded native wait status, including stop/continue events.
 * Caller holds scheduler_lock; performs no allocation or reference transfer.
 * The UID remains kernel-global for conversion at the final userspace boundary.
 */
static void sched_wait_info(struct linux_siginfo *info, const struct task *task, int status,
                            const struct pid_namespace *viewer)
{
    if (!info) return;
    *info = (struct linux_siginfo){.signo = 17};
    info->fields.child.pid = (int32_t)pid_namespace_task_nr(task, viewer);
    info->fields.child.uid = task->uid;
    if (status == 0xffff) {
        info->code = 6; /* CLD_CONTINUED */
        info->fields.child.status = 18;
    } else if ((status & 0xff) == 0x7f) {
        info->code = task->ptrace_stopped ? 4 : 5; /* CLD_TRAPPED / CLD_STOPPED */
        info->fields.child.status = status >> 8;
    } else if (status & 0x7f) {
        info->code = status & 0x80 ? 3 : 2;
        info->fields.child.status = status & 0x7f;
    } else {
        info->code = 1; /* CLD_EXITED */
        info->fields.child.status = status >> 8;
    }
}

/** @copydoc sched_child_exit_info */
int sched_child_exit_info(struct linux_siginfo *info, const struct task *task,
                          const struct pid_namespace *viewer)
{
    int status = task->exit_signal ?
        (int)((task->exit_signal & 0x7fU) | (task->core_dumped ? 0x80u : 0u)) :
        (int)((task->exit_code & 0xffU) << 8);
    sched_wait_info(info, task, status, viewer);
    return status;
}

/** @brief Snapshot the CPU counters available for a waitable child's group.
 * @param out Optional kernel rusage destination; untracked counters remain zero.
 * @param task Waitable child under scheduler_lock; no user memory is accessed.
 */
static void sched_wait_usage(struct linux_rusage *out, const struct task *task)
{
    if (!out) return;
    uint64_t user, system;
    cpu_accounting_task_times_locked(task, task->pid == sched_task_tgid(task), &user, &system);
    *out = (struct linux_rusage){
        .ru_utime = {(int64_t)(user / RELIEFNT_TICK_HZ),
                     (int64_t)((user % RELIEFNT_TICK_HZ) * (1000000ULL / RELIEFNT_TICK_HZ))},
        .ru_stime = {(int64_t)(system / RELIEFNT_TICK_HZ),
                     (int64_t)((system % RELIEFNT_TICK_HZ) * (1000000ULL / RELIEFNT_TICK_HZ))},
    };
}

/**
 * @brief Observe child events or consume a quiescent zombie, logging a successful reap after unlock.
 * @param waiter_pid Waiting task identifier.
 * @param wanted_pid Child or process-group selector using waitpid semantics.
 * @param identity Optional retained PID object that overrides the numeric selector.
 * @param options Native wait-event flags and optional SCHED_WAIT_BLOCK.
 * @param status Optional output wait status.
 * @param info Optional output child siginfo.
 * @param usage Optional output resource usage, written only for a child event.
 * @return Child PID on an observed event, zero without a matching child,
 * -2 for an absent waiter, -RELIEFOS_EAGAIN for a probe or pending teardown,
 * or KERNEL_SYSCALL_BLOCKED after arranging an interruptible event recheck.
 * The caller must not hold scheduler_lock; resource teardown and diagnostics
 * execute outside it. WNOWAIT observes without consuming or logging a reap.
 * Consuming a zombie releases its cgroup charge and invalidates its retained
 * PID identity before PID unpublish.
 * A consuming reap also releases the zombie's user and UTS namespace references.
 */
static int64_t sched_wait_child(uint32_t waiter_pid, int32_t wanted_pid,
                                const struct task_identity *identity,
                                uint32_t options, int *status, struct linux_siginfo *info,
                                struct linux_rusage *usage)
{
    uint64_t lock_flags;
    struct task *waiter;
    struct task *reap_task = NULL;
    uint32_t reap_pid = 0;
    int reap_status = 0;
    int found_child = 0;
    bool reap_event = false;
    bool reap_external_tracer = false;
    bool notify_pidfd = false;
    bool match_group = false;
    uint32_t wanted_group = 0;
    kernel_spin_lock_irqsave(&scheduler_lock, &lock_flags);
    waiter = sched_find(waiter_pid);
    if (!waiter) {
        kernel_spin_unlock_irqrestore(&scheduler_lock, lock_flags);
        return -2;
    }
    const struct task *exact = sched_task_identity_task(identity);
    if (identity && !exact) {
        kernel_spin_unlock_irqrestore(&scheduler_lock, lock_flags);
        return 0;
    }
    if (!identity && wanted_pid < -1) {
        wanted_group = (uint32_t)(-(int64_t)wanted_pid);
        match_group = true;
    } else if (!identity && wanted_pid == 0) {
        wanted_group = pid_namespace_group_nr(waiter->pid_ns, waiter->process_group);
        match_group = true;
    }
    for (uint32_t i = 0; i < task_count; ++i) {
        struct task *task = tasks[i];
        if (exact && task != exact) continue;
        if (task->pid == 0 || task->kind != TASK_KIND_USER || (task->flags & TASK_FLAG_LAUNCH_PREPARING)) {
            continue;
        }
        if (!pid_namespace_task_nr(task, waiter->pid_ns)) continue;
        const struct task *tracer = task->ptrace_tracer_pid ? sched_find(task->ptrace_tracer_pid) : NULL;
        bool traced_child = tracer && sched_task_tgid(tracer) == sched_task_tgid(waiter) &&
            (!(options & LINUX_WNOTHREAD) || tracer == waiter);
        bool leader = task->pid == sched_task_tgid(task);
        if (!leader && !traced_child) continue;
        if (task->parent_pid != sched_task_tgid(waiter) && !traced_child && waiter_pid != 0) {
            continue;
        }
        if (!traced_child && (options & LINUX_WNOTHREAD) && task->pdeath_parent_pid != waiter_pid)
            continue;
        if (wanted_pid > 0 && pid_namespace_task_nr(task, waiter->pid_ns) !=
            (uint32_t)wanted_pid) {
            continue;
        }
        if (match_group && pid_namespace_group_nr(waiter->pid_ns, task->process_group) !=
            wanted_group) {
            continue;
        }
        if (!traced_child && !(options & LINUX_WALL) &&
            ((task->parent_exit_signal != 17) != ((options & LINUX_WCLONE) != 0))) continue;
        bool group_pending = leader && task->state == TASK_EXITED &&
            thread_group_pending(sched_task_tgid(task), task);
        if (task->state == TASK_EXITED && !(options & LINUX_WEXITED) &&
            !group_pending) continue;
        found_child = 1;
        if (task->ptrace_tracer_pid && !traced_child) continue;
        if ((options & LINUX_WEXITED) && task->state == TASK_EXITED && task->running_cpu == SCHED_CPU_NONE &&
            !group_pending &&
            !(task->flags & TASK_FLAG_REAP_IN_PROGRESS)) {
            reap_task = task;
            reap_pid = task->pid;
            reap_external_tracer = traced_child && leader && task->parent_pid != sched_task_tgid(waiter);
            reap_status = sched_child_exit_info(info, task, waiter->pid_ns);
            if ((options & LINUX_WNOWAIT) && !task->core_dump
#ifdef CONFIG_SWAP
                && (task->flags & TASK_FLAG_RESOURCES_RELEASED)
#endif
               ) {
                sched_wait_usage(usage, task);
                if (status) *status = reap_status;
                kernel_spin_unlock_irqrestore(&scheduler_lock, lock_flags);
                return pid_namespace_task_nr(reap_task, waiter->pid_ns);
            }
            task->flags |= TASK_FLAG_REAP_IN_PROGRESS;
            break;
        }
        if (task->child_event == TASK_CHILD_EVENT_STOPPED &&
            ((options & LINUX_WSTOPPED) || traced_child) && task->running_cpu == SCHED_CPU_NONE) {
            uint32_t signal = task->stop_signal & 0xffU;
            if (task->ptrace_stop_syscall &&
                (task->ptrace_options & LINUX_PTRACE_O_TRACESYSGOOD)) signal |= 0x80u;
            int stopped_status = (int)((signal << 8) | 0x7fU |
                ((task->ptrace_event & 0xffu) << 16));
            sched_wait_info(info, task, stopped_status, waiter->pid_ns);
            sched_wait_usage(usage, task);
            if (status) {
                *status = stopped_status;
            }
            if (!(options & LINUX_WNOWAIT)) task->child_event = TASK_CHILD_EVENT_NONE;
            kernel_spin_unlock_irqrestore(&scheduler_lock, lock_flags);
            return pid_namespace_task_nr(task, waiter->pid_ns);
        }
        if (task->child_event == TASK_CHILD_EVENT_CONTINUED && (options & LINUX_WCONTINUED)) {
            sched_wait_info(info, task, 0xffff, waiter->pid_ns);
            sched_wait_usage(usage, task);
            if (status) {
                *status = 0xffff;
            }
            if (!(options & LINUX_WNOWAIT)) task->child_event = TASK_CHILD_EVENT_NONE;
            kernel_spin_unlock_irqrestore(&scheduler_lock, lock_flags);
            return pid_namespace_task_nr(task, waiter->pid_ns);
        }
    }
    if (reap_task) {
        /* Address-space, storage, and pipe teardown can take other locks and
         * may touch page tables.  Never perform that work while holding the
         * scheduler spinlock with interrupts disabled. */
        kernel_spin_unlock_irqrestore(&scheduler_lock, lock_flags);
        sched_release_task_resources(reap_task);

        kernel_spin_lock_irqsave(&scheduler_lock, &lock_flags);
        if (reap_task->pid == reap_pid &&
            (reap_task->flags & TASK_FLAG_REAP_IN_PROGRESS)) {
            if (!(reap_task->flags & TASK_FLAG_RESOURCES_RELEASED)) {
                reap_task->flags &= ~TASK_FLAG_REAP_IN_PROGRESS;
                kernel_spin_unlock_irqrestore(&scheduler_lock, lock_flags);
                return -RELIEFOS_EAGAIN;
            }
            if (reap_task->exit_signal && reap_task->core_dumped) reap_status |= 0x80;
            sched_wait_info(info, reap_task, reap_status, waiter->pid_ns);
            sched_wait_usage(usage, reap_task);
            if (options & LINUX_WNOWAIT) {
                reap_task->flags &= ~TASK_FLAG_REAP_IN_PROGRESS;
                if (status) *status = reap_status;
                uint32_t visible_pid = pid_namespace_task_nr(reap_task, waiter->pid_ns);
                kernel_spin_unlock_irqrestore(&scheduler_lock, lock_flags);
                return visible_pid;
            }
            uint32_t waited_pid = pid_namespace_task_nr(reap_task, waiter->pid_ns);
            /* Other waiters must notice eligibility changes even if this
             * caller raced ahead and consumed the only matching child. */
            sched_child_wait_notify_locked(reap_task);
            reap_task->ptrace_tracer_pid = 0;
            if (reap_external_tracer) {
                reap_task->flags &= ~TASK_FLAG_REAP_IN_PROGRESS;
                sched_notify_parent_exit_locked(reap_task);
                if (status) *status = reap_status;
                kernel_spin_unlock_irqrestore(&scheduler_lock, lock_flags);
                return waited_pid;
            }
            if (cgroup2_task_reap) cgroup2_task_reap(reap_task);
            cpu_accounting_retire_thread(reap_task);
            reap_task->parent_pid = 0;
            notify_pidfd = sched_task_pidfd_watched(reap_task);
            sched_task_identity_detach(reap_task);
            user_namespace_put(reap_task->user_ns);
            reap_task->user_ns = NULL;
            uts_namespace_put(reap_task->uts_ns);
            reap_task->uts_ns = NULL;
            net_namespace_put(reap_task->net_ns);
            reap_task->net_ns = NULL;
            pid_namespace_unassign_task_locked(reap_task);
            pid_namespace_put(reap_task->pid_ns);
            reap_task->pid_ns = NULL;
            pid_namespace_put(reap_task->pid_ns_for_children);
            reap_task->pid_ns_for_children = NULL;
            task_release_limits(reap_task);
            reap_task->flags &= ~(TASK_FLAG_WAITABLE_CHILD | TASK_FLAG_REAP_IN_PROGRESS);
            task_copy_name(reap_task, "reaped");
            reap_task->image = NULL;
            reap_task->image_len = 0;
            reap_task->pty_id = 0;
            task_clear_identity(reap_task);
            task_copy_cwd(reap_task, "/");
            for (size_t j = 0; j < SCHED_TASK_FILE_MAX; ++j) {
                sched_task_fds(reap_task)->files[j].used = 0;
                sched_task_fds(reap_task)->files[j].offset = 0;
                sched_task_fds(reap_task)->files[j].aux = 0;
            }
            /* A zombie owns its PID until wait consumes it, not until this
             * storage slot happens to be reused. Unpublish under the same
             * scheduler lock as reaping so kill(pid, 0) returns ESRCH now. */
            reap_task->pid = 0;
            reap_event = true;
            reap_pid = waited_pid;
        }
        kernel_spin_unlock_irqrestore(&scheduler_lock, lock_flags);
        if (notify_pidfd) kernel_poll_readiness_notify();
        if (reap_event) {
            if (cgroup2_kick) cgroup2_kick();
            console_debug("[reliefnt] scheduler wait reaped pid=%u by pid=%u\n",
                           reap_pid, waiter_pid);
        }
        if (status) {
            *status = reap_status;
        }
        return reap_pid;
    }
    /* No child can change state between this scan and the park. A selected
     * zombie still doing teardown takes the separate EAGAIN path above. */
    bool park = found_child && (options & SCHED_WAIT_BLOCK) &&
        !(options & LINUX_WNOHANG) && waiter == sched_current_task() &&
        waiter->state == TASK_RUNNING;
    if (park) sched_park_child_wait_locked(waiter);
    kernel_spin_unlock_irqrestore(&scheduler_lock, lock_flags);
    return park ? KERNEL_SYSCALL_BLOCKED : found_child ? -RELIEFOS_EAGAIN : 0;
}

/** @copydoc sched_wait_reap */
int64_t sched_wait_reap(uint32_t waiter_pid, int32_t wanted_pid,
                        uint32_t options, int *status, struct linux_siginfo *info)
{
    return sched_wait_child(waiter_pid, wanted_pid, NULL, options, status, info, NULL);
}

/** @copydoc sched_wait_identity */
int64_t sched_wait_identity(uint32_t waiter_pid, const struct task_identity *identity,
                            uint32_t options, struct linux_siginfo *info,
                            struct linux_rusage *usage)
{
    return identity ? sched_wait_child(waiter_pid, -1, identity, options, NULL, info, usage) : 0;
}

EXPORT_SYMBOL(sched_wake_interruptible);

EXPORT_SYMBOL(sched_block_current);
EXPORT_SYMBOL(sched_sleep_current_until);
