#include <reliefnt/export.h>
#include <reliefnt/pid_namespace.h>
#include <linux/ptrace.h>
#include "internal.h"



void sched_mark_orphaned_group(uint32_t group)
{
    if (!sched_process_group_orphaned(group)) return;
    for (uint32_t i = 0; i < task_count; ++i) {
        struct task *task = tasks[i];
        if (task && task->process_group == group && task->state == TASK_STOPPED) {
            task->flags |= TASK_FLAG_ORPHAN_NOTIFY;
            return;
        }
    }
}

/** @brief Wake signalfd readers attached to the mask updater's shared sighand. */
void sched_signalfd_reconfigure(struct task *updater)
{
    uint64_t flags;
    bool woke = false;
    kernel_spin_lock_irqsave(&scheduler_lock, &flags);
    for (uint32_t i = 0; i < task_count; ++i) {
        struct task *task = tasks[i];
        if (task->signalfd_waiting && task->state == TASK_BLOCKED && !task->vfork_child &&
            sched_task_actions(task) == sched_task_actions(updater)) {
            if (task->syscall_file && task->syscall_file->kind == TASK_FILE_KIND_SIGNALFD)
                task->signalfd_wait_mask = task->syscall_file->aux;
            task->wake_tick = 0;
            sched_task_set_state_locked(task, TASK_READY);
            woke = true;
        }
    }
    if (woke) sched_request_reschedule_all_online();
    kernel_spin_unlock_irqrestore(&scheduler_lock, flags);
}

/** @copydoc sched_wake_process_signal */
void sched_wake_process_signal(uint32_t tgid, uint64_t bit)
{
    bool woke = false;
    for (uint32_t i = 0; i < task_count; ++i) {
        struct task *task = tasks[i];
        if (sched_task_tgid(task) == tgid && task->state == TASK_BLOCKED &&
            (!task->vfork_child || kernel_signal_fatal_pending(task)) &&
            (((~task->blocked_signals | task->sigwait_mask) & bit) || task->signalfd_waiting)) {
            task->wake_tick = 0;
            sched_task_set_state_locked(task, TASK_READY);
            woke = true;
        }
    }
    if (woke) sched_request_reschedule_all_online();
}

/** @brief Queue a scheduler-generated child signal and wake eligible signal recipients.
 * @param child Exited child whose status is under scheduler_lock.
 * @param tgid Internal recipient group ID.
 * @param sig Signal selected by the exit relationship.
 * Caller holds scheduler_lock.
 */
static void sched_notify_child_locked(const struct task *child, uint32_t tgid, unsigned sig)
{
    if (!tgid || !sig || sig >= KERNEL_SIGNAL_ACTION_MAX) return;
    for (uint32_t i = 0; i < task_count; ++i) {
        struct task *parent = tasks[i];
        if (sched_task_tgid(parent) != tgid || parent->state == TASK_EXITED) continue;
        if (sched_task_actions(parent)[sig].handler != 1) {
            struct linux_siginfo info;
            sched_child_exit_info(&info, child, parent->pid_ns);
            info.signo = sig;
            info.fields.child.uid = user_namespace_id_from_kernel_munged(parent->user_ns, false,
                                                                         child->uid);
            uint64_t user, system;
            cpu_accounting_task_times_locked(child, child->pid == sched_task_tgid(child),
                                             &user, &system);
            info.fields.child.utime = user;
            info.fields.child.stime = system;
            if (!kernel_signal_enqueue(parent, true, sig, &info))
                sched_wake_process_signal(tgid, 1ULL << (sig - 1));
        }
        break;
    }
}

/** @brief Notify the tracer or natural parent of an eligible exit.
 * @param task Retired task, nullable. Caller holds scheduler_lock.
 */
void sched_notify_parent_exit_locked(struct task *task)
{
    if (!task || task->state != TASK_EXITED || task->running_cpu != SCHED_CPU_NONE) return;
    bool leader = task->pid == sched_task_tgid(task);
    if (leader && thread_group_pending(task->pid, task)) return;
    if (task->ptrace_tracer_pid) {
        if (!task->ptrace_exit_notified) {
            task->ptrace_exit_notified = true;
            sched_child_wait_notify_locked(task);
            const struct task *tracer = sched_find(task->ptrace_tracer_pid);
            if (tracer)
                sched_notify_child_locked(task, sched_task_tgid(tracer), LINUX_SIGCHLD);
        }
    } else if (leader && !task->parent_exit_notified) {
        task->parent_exit_notified = 1;
        sched_child_wait_notify_locked(task);
        sched_notify_child_locked(task, task->parent_pid, task->parent_exit_signal);
    }
}

/** @brief Notify the current parent after a thread finishes exit cleanup.
 * @param task Retiring group member, retained by the caller.
 * Takes scheduler_lock to resolve the leader and its current parent together.
 */
void sched_notify_parent_exit(struct task *task)
{
    uint64_t flags;
    kernel_spin_lock_irqsave(&scheduler_lock, &flags);
    sched_notify_parent_exit_locked(task);
    if (task->pid != sched_task_tgid(task))
        sched_notify_parent_exit_locked(sched_find(sched_task_tgid(task)));
    kernel_spin_unlock_irqrestore(&scheduler_lock, flags);
}

/** @brief Publish interruptible sleep before rechecking pending notifications.
 * @param deadline Absolute tick deadline, or zero for no timeout.
 * Execution-owned current task context; changes scheduler state under its IRQ
 * lock and allocates nothing. Signal/deadline races restore READY before return;
 * actual scheduling and retained OFD/provider ownership remain with the caller.
 */
void sched_signal_wait_current(uint64_t deadline)
{
    uint64_t flags;
    kernel_spin_lock_irqsave(&scheduler_lock, &flags);
    struct task *task = sched_current_task();
    if (task && task->pid && task->state != TASK_EXITED) {
        task->wake_tick = deadline;
        task->child_waiting = false;
        sched_deadline_include(&scheduler_next_wake_tick, deadline);
        __atomic_store_n(&task->state, TASK_BLOCKED, __ATOMIC_SEQ_CST);
        uint64_t pending = __atomic_load_n(&task->pending_signals, __ATOMIC_SEQ_CST) |
            __atomic_load_n(sched_task_process_pending(task), __ATOMIC_SEQ_CST);
        if ((pending & (~task->blocked_signals | task->sigwait_mask | task->signalfd_wait_mask)) ||
            (deadline && scheduler_ticks >= deadline)) {
            task->wake_tick = 0;
            sched_task_set_state_locked(task, TASK_READY);
        }
    }
    kernel_spin_unlock_irqrestore(&scheduler_lock, flags);
}

/**
 * @brief Terminate a user task by pid, returning a negative error for idle/services/exited/self.
 */
int sched_kill_user_task(uint32_t pid, uint64_t code)
{
    struct task *task = sched_find(pid);
    if (!task || task->pid == 0) {
        return -2;
    }
    if (task->kind != TASK_KIND_USER || task->state == TASK_EXITED ||
        (task->flags & TASK_FLAG_SERVICE) || pid == scheduler_current_pid()) {
        return -1;
    }
    sched_exit(pid, code);
    return 0;
}

/**
 * @brief Record a POSIX signal on a user task, handling STOP/CONT state changes and fatal signals.
 */
int sched_signal_user_task(uint32_t pid, int signal_number)
{
    struct task *task = sched_find(pid);
    if (!task || task->pid == 0 || task->kind != TASK_KIND_USER ||
        task->state == TASK_EXITED || signal_number < 0 || (unsigned)signal_number >= KERNEL_SIGNAL_ACTION_MAX) {
        return -1;
    }
    if (signal_number == 0) {
        return 0;
    }
    /* User-handler delivery now lives beside the signal-frame ABI. Default,
     * ignored, STOP/CONT, blocked and wakeup behavior are all applied here so
     * wait/kill/PTY/console paths do not implement their own signal policy. */
    return kernel_signal_queue_task(task, signal_number);
}

void sched_signal_discard(struct task *task, int signal_number)
{
    uint64_t bit = 1ULL << (signal_number - 1);
    kernel_signal_flush(task, true, bit);
    for (uint32_t i = 0; i < task_count; ++i)
        if (sched_task_tgid(tasks[i]) == sched_task_tgid(task)) kernel_signal_flush(tasks[i], false, bit);
}

/** @brief Stop or resume the thread group and release replayable stopped I/O.
 * @param tgid Target group under execution ownership.
 * @param signal_number Job-control stop signal or SIGCONT.
 */
void sched_signal_job_control(uint32_t tgid, int signal_number)
{
    const uint64_t stopped = (1ULL << 18) | (1ULL << 19) | (1ULL << 20) | (1ULL << 21);
    for (uint32_t i = 0; i < task_count; ++i) {
        struct task *task = tasks[i];
        uint64_t flags;
        kernel_spin_lock_irqsave(&scheduler_lock, &flags);
        if (sched_task_tgid(task) != tgid || task->state == TASK_EXITED ||
            task->ptrace_exit_pending) {
            kernel_spin_unlock_irqrestore(&scheduler_lock, flags);
            continue;
        }
        uint64_t discard = signal_number == 18 ? stopped : 1ULL << 17;
        kernel_signal_flush(task, false, discard);
        kernel_signal_flush(task, true, discard);
        if (task->ptrace_stopped) {
            kernel_spin_unlock_irqrestore(&scheduler_lock, flags);
            continue;
        }
        if (signal_number == 18) {
            if (task->state != TASK_STOPPED) {
                kernel_spin_unlock_irqrestore(&scheduler_lock, flags);
                continue;
            }
            sched_task_set_state_locked(task, task->vfork_child ? TASK_BLOCKED : TASK_READY);
            if (task->state == TASK_READY) sched_request_reschedule_all_online();
            task->stop_signal = 0;
            task->child_event = TASK_CHILD_EVENT_CONTINUED;
        } else {
            if (task->vfork_child) {
                /* TASK_KILLABLE does not enter a group stop until completion. */
                kernel_signal_enqueue(task, false, signal_number, NULL);
                kernel_spin_unlock_irqrestore(&scheduler_lock, flags);
                continue;
            }
            sched_task_set_state_locked(task, TASK_STOPPED);
            task->stop_signal = (uint32_t)signal_number;
            task->child_event = TASK_CHILD_EVENT_STOPPED;
            if (task->ptrace_tracer_pid) {
                task->ptrace_stopped = true;
                task->ptrace_stop_syscall = false;
                task->ptrace_event = task->ptrace_seized ? LINUX_PTRACE_EVENT_STOP : 0;
                task->ptrace_event_message = 0;
                task->ptrace_trap_code = LINUX_SI_KERNEL;
                sched_request_reschedule_all_online();
            }
        }
        task->wake_tick = 0;
        if (task->child_event == TASK_CHILD_EVENT_CONTINUED ||
            task->running_cpu == SCHED_CPU_NONE)
            sched_child_wait_notify_locked(task);
        kernel_spin_unlock_irqrestore(&scheduler_lock, flags);
        if (signal_number != 18) {
            storage_pause_task_io(task->pid);
            task_sysv_sem_stop(task);
        }
    }
}

int sched_signal_user_process(uint32_t tgid, int signal_number)
{
    struct task *leader = sched_find(tgid);
    if (!leader || sched_task_tgid(leader) != tgid) return -1;
    return sched_signal_user_process_info(tgid, signal_number, NULL);
}

/**
 * @brief Queue process-directed siginfo using the addressed PID or TID's thread group.
 * @param pid Addressed task whose credentials and limits govern the send.
 * @param signal_number Native signal number, zero for an existence probe.
 * @param info Explicit signal data, or NULL for a kernel notification.
 * @return Zero on success, or a negative target/queue error.
 */
int sched_signal_user_process_info(uint32_t pid, int signal_number,
                                   const struct linux_siginfo *info)
{
    return sched_signal_user_process_target(sched_find(pid), signal_number, info);
}

/** @brief Signal the group of a stable task without a second numeric lookup.
 * @param leader Borrowed addressed member, which need not be the group leader.
 * @param signal_number Native signal number, or zero for an existence check.
 * @param info Optional kernel siginfo copied into the group's pending queue.
 * @return Zero on acceptance or for a waitable zombie, or a negative target/
 * queue error. Caller holds execution ownership and has checked permissions;
 * no scheduler_lock may be held across queueing and wakeup. No refs escape.
 */
int sched_signal_user_process_target(struct task *leader, int signal_number,
                                     const struct linux_siginfo *info)
{
    struct task *live = NULL, *eligible = NULL;
    if (!leader || leader->kind != TASK_KIND_USER ||
        signal_number < 0 || (unsigned)signal_number >= KERNEL_SIGNAL_ACTION_MAX) return -1;
    uint32_t tgid = sched_task_tgid(leader);
    if (!signal_number) return 0;
    uint64_t bit = 1ULL << (signal_number - 1);
    for (uint32_t i = 0; i < task_count; ++i) {
        struct task *task = tasks[i];
        if (sched_task_tgid(task) != tgid || task->state == TASK_EXITED) continue;
        if (!live) live = task;
        if (!eligible && ((~task->blocked_signals | task->sigwait_mask) & bit)) eligible = task;
    }
    if (!live) return 0; /* A zombie still owns its PID until wait reaps it. */
    if (signal_number == 18) sched_signal_job_control(tgid, signal_number);
    if (signal_number >= 19 && signal_number <= 22) sched_signal_discard(live, 18);
    struct kernel_signal_action *action = &sched_task_actions(live)[signal_number];
    /* Ignore only when the addressed task has neither blocked nor waited for
     * this signal, matching Linux sig_ignored() and real_blocked semantics. */
    if (!leader->ptrace_tracer_pid &&
        !((leader->blocked_signals | leader->sigwait_mask) & bit) &&
        (action->handler == 1 || (!action->handler &&
         (tgid == 1 || kernel_signal_default_ignored(signal_number)))))
        return 0;
    if (signal_number == 9 || signal_number == 19)
        return info ? kernel_signal_queue_task_info(eligible ? eligible : live, signal_number, info) :
            kernel_signal_queue_task(eligible ? eligible : live, signal_number);
    int result = kernel_signal_enqueue(leader, true, signal_number, info);
    if (result < 0) return result;
    /* All eligible sleepers may recheck; only one consumes the process signal. */
    uint64_t flags;
    kernel_spin_lock_irqsave(&scheduler_lock, &flags);
    sched_wake_process_signal(tgid, bit);
    kernel_spin_unlock_irqrestore(&scheduler_lock, flags);
    return 0;
}

/**
 * @brief Read or update a task's default/ignored signal disposition.
 * @param pid Target user-task ID.
 * @param signal_number POSIX signal number.
 * @param operation Query or update operation.
 * @param disposition Requested value for update and previous value on return.
 * @return Zero on success or a negative scheduler error.
 */
int sched_signal_action(uint32_t pid, int signal_number, uint32_t operation,
                        uint32_t *disposition)
{
    struct task *task = sched_find(pid);
    uint32_t bit;
    if (!task || task->pid == 0 || task->kind != TASK_KIND_USER ||
        task->state == TASK_EXITED || !disposition || signal_number <= 0 ||
        signal_number >= 32 || signal_number == 9 || signal_number == 17) {
        return -1;
    }
    bit = 1u << (uint32_t)signal_number;
    if (operation == 1U) {
        *disposition = (task->ignored_signals & bit) ? 1U : 0U;
        return 0;
    }
    if (operation != 2U || *disposition > 1U) {
        return -1;
    }
    {
        uint32_t previous = (task->ignored_signals & bit) ? 1U : 0U;
        if (*disposition) {
            task->ignored_signals |= bit;
            task->pending_signals &= ~bit;
        } else {
            task->ignored_signals &= ~bit;
        }
        *disposition = previous;
    }
    return 0;
}

/**
 * @brief Signal every user task in a group the caller owns; returns the count or a negative error.
 */
int sched_signal_kernel_group(uint32_t process_group, int signal_number)
{
    int count = 0;
    for (uint32_t i = 0; i < task_count; ++i) {
        struct task *task = tasks[i];
        if (task && task->kind == TASK_KIND_USER && task->state != TASK_EXITED &&
            task->process_group == process_group && task->pid == sched_task_tgid(task) &&
            sched_signal_user_process(task->pid, signal_number) == 0)
            ++count;
    }
    return count ? count : -LINUX_ESRCH;
}

/** @brief Send SI_USER siginfo to an eligible process using the sender's real UID.
 * @param sender Borrowed caller with stable execution ownership.
 * @param target Borrowed process leader whose namespace governs permission.
 * @param signum Valid Linux signal number or zero.
 * @return Zero on acceptance, EPERM for denied sends, or the queue error.
 */
static int signal_user_from(struct task *sender, struct task *target, int signum)
{
    if (!kernel_signal_may_send(sender, target, signum)) return -LINUX_EPERM;
    struct linux_siginfo info = {.signo = signum, .code = LINUX_SI_USER,
        .fields.sender = {.pid = (int32_t)sched_task_tgid(sender),
            .uid = sender->uid}};
    kernel_signal_translate_user_info(sender, target, &info);
    return sched_signal_user_process_target(target, signum, &info);
}

/** @copydoc sched_signal_broadcast */
int sched_signal_broadcast(struct task *sender, int signal_number)
{
    uint32_t tgid = sched_task_tgid(sender);
    bool found = false;
    int result = 0;
    for (uint32_t i = 0; i < task_count; ++i) {
        struct task *task = tasks[i];
        uint32_t visible_pid = task ? pid_namespace_tgid_nr(task, sender->pid_ns) : 0;
        if (!task || task->kind != TASK_KIND_USER || visible_pid <= 1 || task->pid == tgid ||
            task->pid != sched_task_tgid(task) ||
            (task->state == TASK_EXITED && !(task->flags & TASK_FLAG_WAITABLE_CHILD))) continue;
        int rc = signal_user_from(sender, task, signal_number);
        found = true;
        /* Linux broadcast ignores individual permission denials. */
        if (rc != -LINUX_EPERM) result = rc;
    }
    return found ? result : -LINUX_ESRCH;
}

/** @copydoc sched_signal_process_group */
int sched_signal_process_group(uint32_t sender_pid, uint32_t process_group,
                               int signal_number)
{
    struct task *sender = sched_find(sender_pid);
    int count = 0;
    int error = -LINUX_ESRCH;
    if (!sender) return -LINUX_EPERM;
    for (uint32_t i = 0; i < task_count; ++i) {
        struct task *task = tasks[i];
        if (!task || !task->pid || task->kind != TASK_KIND_USER ||
            !pid_namespace_tgid_nr(task, sender->pid_ns) ||
            task->process_group != process_group || task->pid != sched_task_tgid(task) ||
            (task->state == TASK_EXITED && !(task->flags & TASK_FLAG_WAITABLE_CHILD))) continue;
        int result = signal_user_from(sender, task, signal_number);
        if (result == -LINUX_EPERM) {
            if (error == -LINUX_ESRCH) error = -LINUX_EPERM;
            continue;
        }
        if (result >= 0) ++count;
        else error = result;
    }
    return count ? count : error;
}

/**
 * @brief Kill every user task (except keep_pid) attached to pty_id and clear its PTY fds.
 */
int sched_kill_user_tasks_for_pty(uint32_t pty_id, uint32_t keep_pid,
                                  uint64_t code)
{
    int killed = 0;
    if (!pty_id) {
        return 0;
    }
    for (uint32_t i = 0; i < task_count; ++i) {
        struct task *task = tasks[i];
        if (task->pid == 0 || task->pid == keep_pid ||
            task->kind != TASK_KIND_USER || task->state == TASK_EXITED ||
            (task->flags & TASK_FLAG_SERVICE) || task->pty_id != pty_id) {
            continue;
        }
        /* This task may still be executing on another CPU.  It becomes
         * reclaimable only after that CPU observes TASK_EXITED and clears
         * running_cpu at its next scheduling boundary. */
        sched_exit(task->pid, code);
        ++killed;
    }
    return killed;
}

int sched_hangup_user_tasks_for_pty(uint32_t pty_id, uint32_t keep_pid)
{
    int detached = 0;
    (void)keep_pid;
    if (!pty_id) {
        return 0;
    }
    for (uint32_t i = 0; i < task_count; ++i) {
        struct task *task = tasks[i];
        if (!task || task->kind != TASK_KIND_USER) continue;
        if (task->controlling_pty_id == pty_id) {
            task->controlling_pty_id = 0;
            ++detached;
        }
        if (task->pty_id == pty_id) {
            task->pty_id = 0;
            task->wait_pty_id = 0;
            /* Open endpoints retain their descriptions through hangup. */
        }
    }
    pty_reap_hungup(pty_id);
    return detached;
}

/**
 * @brief Kill every non-service user task in this uid/session except keep_pid.
 */
int sched_kill_user_tasks_for_logout(uint32_t uid, uint32_t session_id,
                                     uint32_t keep_pid, uint64_t code)
{
    int killed = 0;
    if (!uid || !session_id) {
        return 0;
    }
    for (uint32_t i = 0; i < task_count; ++i) {
        struct task *task = tasks[i];
        if (task->pid == 0 || task->pid == keep_pid ||
            task->kind != TASK_KIND_USER || task->state == TASK_EXITED ||
            task->uid != uid || task->session_id != session_id ||
            (task->flags & TASK_FLAG_SERVICE)) {
            continue;
        }
        sched_exit(task->pid, code);
        ++killed;
    }
    return killed;
}

EXPORT_SYMBOL(sched_signal_wait_current);
