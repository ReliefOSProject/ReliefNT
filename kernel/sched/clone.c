#include "internal.h"
#include <reliefnt/landlock.h>
#include <reliefnt/cgroup.h>
#include <reliefnt/seccomp.h>

/** @brief Invalidate OOM snapshots when a vfork relation ends.
 * Production links the allocation-free scheduler notifier; standalone clone
 * fixtures may omit it. This notification is safe under scheduler_lock.
 */
extern void sched_oom_membership_changed(void) __attribute__((weak));

/**
 * @brief Promote requested private task resources to shareable clone state.
 * @param task Stable parent under execution ownership and scheduler_lock.
 * @param flags Linux clone flags selecting resources to promote.
 * @return Zero or ENOMEM; successful promotions remain valid on later failure.
 * CLONE_FS transfers root/cwd pins into the shared owner without extra pins.
 */
static int task_promote_shared(struct task *task, uint64_t flags);


/**
 * @brief Promote requested private task resources to shareable clone state.
 * @param task Stable parent under execution ownership and scheduler_lock.
 * @param flags Linux clone flags selecting resources to promote.
 * @return Zero or ENOMEM; successful promotions remain valid on later failure.
 * CLONE_FS transfers root/cwd pins into the shared owner without extra pins.
 */
static int task_promote_shared(struct task *task, uint64_t flags)
{
    if ((flags & CLONE_THREAD) && !task->shared_limits) {
        struct task_rlimit_state *limits = kernel_malloc_accounted(sizeof(*limits));
        if (!limits) return -12;
        *limits = task->limits;
        limits->references = 1;
        task->shared_limits = limits;
    }
    if ((flags & CLONE_VM) && !task->shared_mm) {
        struct task_address_space_state *mm = kernel_malloc_accounted(sizeof(*mm));
        if (!mm) return -12;
        *mm = task->address_space;
        mm->references = 1;
        if (!mm->initial_stack_top) mm->initial_stack_top = task->stack_top;
        if (!mm->initial_stack_low) mm->initial_stack_low = task->stack_low;
        task->shared_mm = mm;
    }
    if ((flags & CLONE_FILES) && !task->shared_files) {
        struct task_fd_table_state *files = kernel_malloc_accounted(sizeof(*files));
        if (!files) return -12;
        *files = task->fd_table;
        files->references = 1;
        task->shared_files = files;
    }
    if ((flags & CLONE_FS) && !task->shared_fs) {
        struct task_fs_state *fs = kernel_malloc_accounted(sizeof(*fs));
        if (!fs) return -12;
        fs->umask = *sched_task_umask(task);
        for (unsigned i = 0; i < sizeof(fs->cwd); ++i) fs->cwd[i] = sched_task_cwd(task)[i];
        task_copy_identity_text(fs->root_dir, sizeof(fs->root_dir), sched_task_root(task));
        /* Transfer the owned graph and both paths, without an extra reference
         * or a stale inline owner after CLONE_FS promotion. */
        fs->paths=task->fs_paths;
        task->fs_paths=(struct task_fs_paths){0};
        fs->references = 1;
        task->shared_fs = fs;
    }
    if ((flags & CLONE_SIGHAND) && !task->shared_sighand) {
        struct task_sighand_state *handlers = kernel_malloc_accounted(sizeof(*handlers));
        if (!handlers) return -12;
        for (unsigned i = 0; i < KERNEL_SIGNAL_ACTION_MAX; ++i)
            handlers->actions[i] = task->signal_actions[i];
        handlers->references = 1;
        task->shared_sighand = handlers;
    }
    return 0;
}

/**
 * @brief Finish a child-side CLONE_VFORK wait under scheduler_lock.
 *
 * Linux completes tsk->vfork_done from mm_release() on both the exec and the
 * final exit path.  The parent is woken only from TASK_BLOCKED; a parent that
 * was concurrently killed or stopped keeps its terminal/job-control state and
 * simply loses the stale child pointer. Invalidates OOM holder validation.
 * @param child Execution-owned vfork child, nullable, under scheduler_lock.
 * @return Internal tracer PID if completion published a new stop, or zero.
 */
uint32_t vfork_child_done_locked(struct task *child)
{
    struct task *parent = child ? child->vfork_parent : NULL;
    if (!parent) return 0;
    child->vfork_parent = NULL;
    if (parent->vfork_child == child) parent->vfork_child = NULL;
    if (sched_oom_membership_changed) sched_oom_membership_changed();
    uint32_t tracer_pid = ptrace_vfork_done_locked ? ptrace_vfork_done_locked(parent, child) : 0;
    if (parent->state == TASK_BLOCKED) {
        parent->wake_tick = 0;
        sched_task_set_state_locked(parent, TASK_READY);
        sched_request_reschedule_for_wake(parent);
    }
    return tracer_pid;
}

/** @brief Drop a dying parent's vfork link and invalidate OOM holder validation.
 * @param parent Execution-owned parent, nullable, under scheduler_lock.
 */
void vfork_parent_exit_locked(struct task *parent)
{
    struct task *child = parent ? parent->vfork_child : NULL;
    if (!child) return;
    child->vfork_parent = NULL;
    parent->vfork_child = NULL;
    if (sched_oom_membership_changed) sched_oom_membership_changed();
}

/**
 * @brief Public non-locking wrapper used by exec/exit lifecycle code.
 *
 * Called with the scheduler unlocked after the child is committed to exec or
 * terminally exiting.  Keep the link cleared even when the parent already
 * died: a later task slot reuse must never observe a stale parent pointer.
 * @param child Execution-owned vfork child, nullable. A cleared link
 * invalidates bounded OOM holder snapshots without transferring ownership.
 */
void sched_vfork_child_done(struct task *child)
{
    if (!child) return;
    uint64_t flags;
    kernel_spin_lock_irqsave(&scheduler_lock, &flags);
    uint32_t tracer_pid = vfork_child_done_locked(child);
    kernel_spin_unlock_irqrestore(&scheduler_lock, flags);
    if (ptrace_notify_stop) ptrace_notify_stop(tracer_pid);
}

/** @brief Validate clone flags and namespace privilege before TID outputs.
 * @param flags Linux clone flags and exit signal. @param tls Requested TLS base.
 * @return Zero or the original clone validation errno; no allocation, locks,
 * user access or state changes occur.
 * New mount, UTS and network scopes require current-scope CAP_SYS_ADMIN unless CLONE_NEWUSER
 * creates its owning scope in the same operation.
 */
int sched_clone_validate_flags(uint64_t flags,uint64_t tls)
{
    const uint64_t supported = CSIGNAL | CLONE_VM | CLONE_VFORK | CLONE_FS |
        CLONE_FILES | CLONE_SIGHAND | CLONE_PARENT | CLONE_THREAD | CLONE_SYSVSEM |
        CLONE_NEWNS | CLONE_NEWUSER | CLONE_NEWUTS | CLONE_NEWNET | CLONE_NEWPID |
        CLONE_NEWIPC | CLONE_NEWCGROUP |
        CLONE_SETTLS | CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID |
        CLONE_DETACHED | CLONE_UNTRACED | CLONE_CHILD_SETTID | CLONE_CLEAR_SIGHAND;
    if ((flags & CLONE_NEWNS) && (flags & CLONE_FS)) return -LINUX_EINVAL;
    if ((flags & CLONE_NEWIPC) && (flags & CLONE_SYSVSEM)) return -LINUX_EINVAL;
    if ((flags & CLONE_NEWUSER) && (flags & (CLONE_FS | CLONE_THREAD))) return -LINUX_EINVAL;
    if ((flags & CLONE_CLEAR_SIGHAND) && (flags & CLONE_SIGHAND)) return -22;
    if ((flags & CLONE_THREAD) && !(flags & CLONE_SIGHAND)) return -22;
    if ((flags & CLONE_SIGHAND) && !(flags & CLONE_VM)) return -22;
    if (flags & ~supported) return -RELIEFOS_ENOSYS;
    if ((flags & CLONE_NEWPID) && (flags & CLONE_THREAD)) return -LINUX_EINVAL;
    if ((flags & CLONE_THREAD) && (flags & CLONE_NEWPID)) return -LINUX_EINVAL;
    const struct task *parent = sched_current_task();
    if ((flags & CLONE_THREAD) && parent && parent->pid_ns_for_children != parent->pid_ns)
        return -LINUX_EINVAL;
    if ((flags & (CLONE_NEWNS | CLONE_NEWUTS | CLONE_NEWNET | CLONE_NEWPID |
                  CLONE_NEWIPC | CLONE_NEWCGROUP)) &&
        !(flags & CLONE_NEWUSER)) {
        if (!parent || !task_ns_capable(parent, parent->user_ns, CAP_SYS_ADMIN)) return -LINUX_EPERM;
    }
    if ((flags & CLONE_SETTLS) && tls >= RELIEFNT_USER_TLS_LIMIT) return -RELIEFOS_EPERM;
    return 0;
}

/**
 * @brief Create a child task and clone or share the caller's kernel-managed state.
 * @param parent_frame Saved user register frame to copy into the child.
 * @param flags Supported Linux clone flags and optional exit signal.
 * @param stack New user stack pointer, or zero to inherit the caller's stack.
 * @param parent_tid Optional user address receiving the child ID in the parent.
 * @param child_tid Optional user address receiving the child ID in the child.
 * @param tls User TLS base when CLONE_SETTLS is requested.
 * @return Child process ID, or a negative errno if creation fails. Copies held
 * root/cwd objects for fork, shares them for CLONE_FS, or rebinds them in a
 * CLONE_NEWNS snapshot. Called under execution ownership; takes scheduler_lock.
 * Cgroup admission precedes construction and charges occur only at publication.
 * Namespace preparation runs unlocked before taking a child slot or PID.
 * Rollback hides the reserved PID before unlocking for provider cleanup; the
 * blocked slot is not reusable until cleanup completes.
 * The child never borrows the parent's retained PID-identity object or pending
 * syscall lookup names/root/dirfd references or imported vector/transfer state,
 * including on early allocation failure.
 * CLONE_NEWUSER stages an empty-map scope outside scheduler_lock and gives the
 * child full local authority. Other children retain the inherited scope.
 * A new mount graph retains the candidate user scope or the parent's current
 * scope and locks inherited attachments when its owner changes.
 * CLONE_NEWUTS copies names into a scope owned by the candidate user namespace.
 * Other children share the source UTS scope. CLONE_NEWNET creates an empty
 * network owned by the candidate user scope, with its own down loopback.
 * Other children retain their source network. Rollback releases all captures.
 */
int64_t sched_clone_current(const struct trap_frame *parent_frame, uint64_t flags,
                           uint64_t stack, uint64_t parent_tid,
                           uint64_t child_tid, uint64_t tls)
{
    int validate=sched_clone_validate_flags(flags,tls);
    if(validate)return validate;
    if ((flags & CLONE_PARENT_SETTID) && !user_range_writable(parent_tid, 4)) return -14;
    if ((flags & CLONE_CHILD_SETTID) && !user_range_writable(child_tid, 4)) return -14;
    if (stack && (stack < RELIEFNT_USER_BASE || stack >= RELIEFNT_USER_TOP)) return -14;
#ifdef CONFIG_SWAP
    bool fork_reclaim_admitted = flags == 17 && parent_frame &&
        parent_frame->rax == LINUX_SYS_FORK && kernel_execution_is_outermost();
    uint64_t fork_free_before = fork_reclaim_admitted ? mm_free_memory_kib() / 4 : 0;
#endif
    struct pid *identity = sched_task_identity_prepare();
    if (!identity) {  return -12; }
    uint64_t lock_flags;
    kernel_spin_lock_irqsave(&scheduler_lock, &lock_flags);
    struct task *parent = sched_current_task();
    struct task *child;
    uint32_t child_pid;
    bool files_retained = false;
    struct task_fs_paths snapshot = {0};
    struct user_namespace *user_ns = NULL;
    struct pid_namespace *pid_ns = NULL;
    struct uts_namespace *uts_ns = NULL;
    struct net_namespace *net_ns = NULL;
    struct ipc_namespace *ipc_ns = NULL;
    struct cgroup_namespace *cgroup_ns = NULL;
    if (!parent || !parent_frame || parent->kind != TASK_KIND_USER ||
        parent->state == TASK_EXITED || !(*sched_task_as(parent)).cr3) {
        kernel_spin_unlock_irqrestore(&scheduler_lock, lock_flags);
        sched_task_identity_put(identity);
        return -22;
    }
    if (task_nproc_denied_locked(parent) || (cgroup2_fork_allowed && !cgroup2_fork_allowed(parent))) {
        kernel_spin_unlock_irqrestore(&scheduler_lock, lock_flags);
        sched_task_identity_put(identity);
        if (cgroup2_kick) cgroup2_kick();
        return -LINUX_EAGAIN;
    }
    parent->nproc_exceeded = false;
    if (flags & (CLONE_NEWNS | CLONE_NEWUSER | CLONE_NEWUTS | CLONE_NEWNET |
                 CLONE_NEWPID | CLONE_NEWIPC | CLONE_NEWCGROUP)) {
        /* Execution ownership keeps admission and the source stable. VFS can
         * call into providers on failure, so take no scheduler lock or PID. */
        kernel_spin_unlock_irqrestore(&scheduler_lock, lock_flags);
        int rc = flags & CLONE_NEWUSER ? sched_task_user_namespace_create(parent, &user_ns) : 0;
        if (!rc && (flags & CLONE_NEWPID))
            rc = pid_namespace_create(parent->pid_ns_for_children,
                user_ns ? user_ns : parent->user_ns, &pid_ns);
        if (!rc && (flags & CLONE_NEWUTS))
            rc = uts_namespace_create(parent->uts_ns, user_ns ? user_ns : parent->user_ns, &uts_ns);
        if (!rc && (flags & CLONE_NEWNET))
            rc = net_namespace_create(user_ns ? user_ns : parent->user_ns, &net_ns);
        if (!rc && (flags & CLONE_NEWIPC))
            rc = ipc_namespace_create(user_ns ? user_ns : parent->user_ns, &ipc_ns);
        if (!rc && (flags & CLONE_NEWCGROUP))
            rc = cgroup_namespace_create(parent, user_ns ? user_ns : parent->user_ns, &cgroup_ns);
        if (!rc && (flags & CLONE_NEWNS))
            rc = sched_task_fs_snapshot(parent, user_ns ? user_ns : parent->user_ns, &snapshot);
        if (rc) {
            pid_namespace_put(pid_ns);
            net_namespace_put(net_ns);
            ipc_namespace_put(ipc_ns);
            cgroup_namespace_put(cgroup_ns);
            uts_namespace_put(uts_ns);
            user_namespace_put(user_ns);
            sched_task_identity_put(identity);
            return rc;
        }
        kernel_spin_lock_irqsave(&scheduler_lock, &lock_flags);
    }
    if (task_promote_shared(parent, flags) < 0) goto fail_prepare;
    child = alloc_task_slot();
    if (!child) goto fail_prepare;
    child_pid = task_allocate_pid();
    if (!child_pid) {

        task_zero(child);
        child->state = TASK_EXITED;
        goto fail_prepare;
    }
    task_zero(child);
    *child = *parent;
    child->user_ns = user_namespace_get(parent->user_ns);
    child->uts_ns = flags & CLONE_NEWUTS ? uts_ns : uts_namespace_get(parent->uts_ns);
    child->net_ns = flags & CLONE_NEWNET ? net_ns : net_namespace_get(parent->net_ns);
    child->ipc_ns = flags & CLONE_NEWIPC ? ipc_ns : ipc_namespace_get(parent->ipc_ns);
    child->cgroup_ns = flags & CLONE_NEWCGROUP ? cgroup_ns : cgroup_namespace_get(parent->cgroup_ns);
    net_ns = NULL;
    uts_ns = NULL;
    ipc_ns = NULL;
    cgroup_ns = NULL;
    if (user_ns) {
        sched_task_user_namespace_install(child, user_ns);
        user_ns = NULL;
    }
    /* Borrowed by the shallow copy; only successful publication takes a charge. */
    child->cgroup = NULL;
    child->landlock_domain = NULL;
    /* Forked processes start unset and new threads use their existing leader. */
    child->child_subreaper = false;
#ifdef CONFIG_SECCOMP_FILTER
    /* The shallow copy hasn't taken a reference, nor does a new thread
     * inherit a pending synchronous signal. */
    child->seccomp_filter = NULL;
    child->seccomp_count = 0;
    child->seccomp_sigsys = (struct task_seccomp_sigsys){0};
#endif
    sched_oom_policy_inherit(child, parent);
    child->identity_token=NULL;
    /* Pending syscall operands belong to the caller, never its new child. */
    child->lookup_scope=(struct task_lookup_scope){0};
    child->transfer_io=NULL;
    child->vector_io=NULL;
    child->exec_argv = NULL;
    child->exec_envp = NULL;
    child->exec_data = NULL;
    task_fair_reset(child);
    task_inherit_sched(child, parent);
    child->limits = *sched_task_limits(parent);
    child->limits.references = 1;
    child->limits.cpu_ticks = 0;
    child->shared_limits = NULL;
    child->shared_mm = NULL;
    child->vfork_parent = NULL;
    child->vfork_child = NULL;
    child->shared_files = NULL;
    child->shared_fs = NULL;
    child->fs_paths = snapshot;
    if (!(flags & (CLONE_FS | CLONE_NEWNS))) sched_task_fs_inherit(child, parent);
    child->shared_sighand = NULL;
    child->address_space = *sched_task_mm(parent);
    child->address_space.as = (struct address_space){0};
    child->address_space.vma_extra = NULL;
    child->address_space.vma_extra_count = 0;
    child->address_space.vma_extra_capacity = 0;
    child->address_space.executable_inode = NULL;
    child->address_space.executable_denied_write = false;
    child->address_space.executable_path = (struct vfs_path){0};
    for (uint32_t i = 0; i < SCHED_TASK_VMA_MAX; ++i) {
        child->address_space.vmas[i].inode = NULL;
        child->address_space.vmas[i].device_mapping = NULL;
        /* Until each VMA is explicitly retained, copied pointers are borrowed.
         * An early page-table clone failure must never drop parent resources. */
        child->address_space.vmas[i].mapping_file = NULL;
        child->address_space.vmas[i].exec_source = NULL;
        child->address_space.vmas[i].sysv_shm_attachment = NULL;
    }
    child->fd_table = *sched_task_fds(parent);
    child->fd_table.lock_owner = 0;
    child->fd_table.file_extra = NULL;
    child->fd_table.file_extra_count = 0;
    child->fd_table.file_extra_capacity = 0;
    child->fd_table.pty_fds = NULL;
    child->fd_table.pty_fd_count = 0;
    child->fd_table.pty_fd_capacity = 0;
    task_copy_cwd(child, sched_task_cwd(parent));
    task_copy_identity_text(child->root_dir, sizeof(child->root_dir), sched_task_root(parent));
    *sched_task_umask(child) = *sched_task_umask(parent);
    for (unsigned i = 0; i < KERNEL_SIGNAL_ACTION_MAX; ++i)
        child->signal_actions[i] = sched_task_actions(parent)[i];
    if (flags & CLONE_CLEAR_SIGHAND) {
        for (unsigned i = 1; i < KERNEL_SIGNAL_ACTION_MAX; ++i) {
            if (child->signal_actions[i].handler != 1)
                child->signal_actions[i] = (struct kernel_signal_action){0};
        }
    }
    child->pid = child_pid;
    child->start_uptime_ms = time_uptime_ms();
    child->tgid = (flags & CLONE_THREAD) ? sched_task_tgid(parent) : child_pid;
    struct pid_namespace *active_pid_ns = flags & CLONE_NEWPID ? pid_ns :
        flags & CLONE_THREAD ? parent->pid_ns : parent->pid_ns_for_children;
    int pid_ns_rc = pid_namespace_assign_task_locked(child, parent, active_pid_ns,
                                                      (flags & CLONE_THREAD) != 0);
    if (pid_ns_rc) goto fail;
    if (pid_ns) {
        pid_namespace_put(pid_ns);
        pid_ns = NULL;
    }
    child->process_pending_signals = 0;
    child->signal_queue = (struct kernel_sigqueue){0};
    child->process_signal_queue = (struct kernel_sigqueue){0};
    child->shared_process_signal_queue = flags & CLONE_THREAD ?
        sched_task_process_signal_queue(parent) : NULL;
    child->alarm_deadline = 0;
    child->alarm_interval_ns = child->alarm_last_expiry = 0;
    __builtin_memset(child->cpu_itimers, 0, sizeof(child->cpu_itimers));
    /* The leader's task storage survives until the last group member exits. */
    child->shared_process_pending = flags & CLONE_THREAD ? sched_task_process_pending(parent) : NULL;
    child->parent_pid = flags & (CLONE_THREAD | CLONE_PARENT)
        ? parent->parent_pid : sched_task_tgid(parent);
    child->parent_exit_signal = flags & CLONE_THREAD ? 0 : flags & CLONE_PARENT
        ? sched_find(sched_task_tgid(parent))->parent_exit_signal : flags & CSIGNAL;
    child->parent_exit_notified = 0;
    /* Linux copy_process clears pdeath_signal and records real_parent: the
     * creating thread, or the parent's own real parent for CLONE_PARENT and
     * CLONE_THREAD children. */
    child->pdeath_signal = 0;
    child->pdeath_parent_pid = flags & (CLONE_THREAD | CLONE_PARENT)
        ? parent->pdeath_parent_pid : parent->pid;
    child->exit_signal = 0;
    child->clear_child_tid = (flags & CLONE_CHILD_CLEARTID) ? child_tid : 0;
    child->robust_list = 0;
    child->rseq_area = (flags & CLONE_VM) ? 0 : parent->rseq_area;
    child->rseq_len = (flags & CLONE_VM) ? 0 : parent->rseq_len;
    child->rseq_sig = (flags & CLONE_VM) ? 0 : parent->rseq_sig;
    child->restart_syscall = 0;
    child->ptrace_tracer_pid = 0;
    child->ptrace_options = 0;
    child->ptrace_event = 0;
    child->ptrace_event_message = 0;
    child->ptrace_orig_rax = UINT64_MAX;
    __builtin_memset(child->ptrace_debug_address, 0, sizeof(child->ptrace_debug_address));
    child->ptrace_dr6 = child->ptrace_dr7 = 0;
    child->ptrace_trap_code = 0;
    child->ptrace_vfork_done_pid = 0;
    child->ptrace_wait_syscall_exit = false;
    child->ptrace_exit_notified = false;
    child->ptrace_exit_pending = false;
    child->ptrace_exit_reported = false;
    child->ptrace_exit_signal = 0;
    child->ptrace_exec_old_tid = 0;
    child->ptrace_seized = false;
    child->ptrace_stopped = false;
    child->ptrace_syscall = false;
    child->ptrace_stop_syscall = false;
    child->ptrace_entry_resume = false;
    child->ptrace_stop_syscall_entry = false;
    child->ptrace_single_step = false;
    child->ptrace_signal_stopped = false;
    child->ptrace_signal_ready = false;
    child->ptrace_signal_info = (struct linux_siginfo){0};
    child->core_dump = NULL;
    child->core_dumped = false;
    child->nanosleep_deadline_ns = child->nanosleep_remaining = 0;
    child->sigwait_deadline = child->sigwait_mask = 0;
    child->signalfd_waiting = false;
    child->signalfd_wait_mask = 0;
    child->signalfd_vectors = NULL;
    child->signalfd_vector_bytes = 0;
    child->signalfd_vector_count = child->signalfd_read_flags = 0;
    child->sigwait_active = 0;
    /* POSIX timers are process objects; a forked child starts with none and
     * a CLONE_THREAD child resolves timer operations through its leader. */
    child->timers = NULL;
    child->next_posix_timer_id = 0;
    child->child_waiting = false;
    child->waiting_queue = NULL;
    child->wait_next = NULL;
    child->wait_prev = NULL;
    child->wait_minimum = 0;
    child->socket_receive_file = NULL;
    child->socket_receive_done = 0;
    child->socket_receive_message = child->socket_receive_control_capacity = 0;
    child->socket_receive_name_capacity = 0;
    child->socket_receive_flags = child->socket_receive_path_length = 0;
    child->socket_receive_name = 0;
    __builtin_memset(&child->tcp_receive, 0, sizeof(child->tcp_receive));
    child->mmsg = (struct task_mmsg_state){0};
    child->sysv_msg = (struct task_sysv_msg_state){0};
    child->sysv_sem = (struct task_sysv_sem_state){0};
    child->sysv_undo = NULL;
    child->syscall_file = NULL;
    child->syscall_file_state = NULL;
    child->syscall_file_state_release = NULL;
#ifdef CONFIG_FUSE_FS
    child->fuse_requests = NULL;
    child->fuse_writer = NULL;
    child->fuse_writer_connection = NULL;
    child->fuse_closing = NULL;
    child->fuse_unmount = NULL;
    child->fuse_syscall_active = child->fuse_waiting = false;
    child->fuse_fault_active = child->fuse_daemon_eagain = false;
#endif
    child->module_file_inode = NULL;
    child->fifo_open_file = NULL;
    __builtin_memset(&child->regular_io, 0, sizeof(child->regular_io));
    child->tty_old_pgrp = 0;
    child->syscall_pty = (struct task_pty_fd){0};
    child->socket_io_deadline = 0;
    child->socket_io_timed = false;
    if ((flags & (CLONE_VM | CLONE_VFORK)) == CLONE_VM) {
        child->signal_stack_base = 0;
        child->signal_stack_size = 0;
        child->signal_stack_flags = 0;
    }
    child->futex_next = NULL;
    child->futex_state = 0;
    child->futex_pi = false;
    child->futex_pi_owner = NULL;
    child->futex_pi_result = 0;
    child->futex_pi_page = 0;
    child->futex_waitv_count = 0;
    child->futex_waitv_index = 0;
    child->futex_address = 0;
    if (flags & CLONE_SETTLS) child->fs_base = tls;
    child->image = NULL;
    child->image_len = 0;
    /**
 * @brief Kernel service authority is never inherited by an ordinary fork child.
 */
    child->flags &= ~(TASK_FLAG_RESOURCES_RELEASED | TASK_FLAG_PENDING_LOAD |
                      TASK_FLAG_SERVICE);
    child->flags |= TASK_FLAG_STARTED;
    if (flags & CLONE_THREAD) child->flags &= ~TASK_FLAG_WAITABLE_CHILD;
    else child->flags |= TASK_FLAG_WAITABLE_CHILD;
    child->flags |= TASK_FLAG_FORK_NOEXEC;
    child->state = TASK_BLOCKED;
    child->running_cpu = SCHED_CPU_NONE;
    child->wake_tick = 0;
    child->poll_deadline_ticks = 0;
    child->exit_code = 0;
    child->cpu_ticks = 0;
    child->pending_signals = 0;
    child->frame = *parent_frame;
    child->frame.rax = 0;
    if (stack) {
        child->frame.rsp = stack;
        child->stack_low = stack & ~4095ULL;
        child->stack_top = (stack + 4095) & ~4095ULL;
        for (uint32_t i = 0; i < sched_task_vma_capacity(parent); ++i) {
            struct task_vma *vma = sched_task_vma_at(parent, i);
            if (vma && vma->used && stack > vma->start && stack <= vma->end) {
                child->stack_low = vma->start;
                child->stack_top = vma->end;
                break;
            }
        }
    }
    arch_fpu_save(sched_task_fpu_state(child));
    task_copy_name(child, parent->name);
    if (flags & CLONE_VM) {
        child->shared_mm = parent->shared_mm;
        ++child->shared_mm->references;
    } else {
        /* Lock policy belongs to the parent MM and is never inherited by fork. */
        child->mlockall_flags = 0;
        bool cloned;
#ifdef CONFIG_SWAP
        bool allocation_exhausted = false;
        uint64_t failure_free = 0;
        uint64_t before_cow = fork_reclaim_admitted ? mm_free_memory_kib() / 4 : 0;
        if (fork_reclaim_admitted)
            cloned = address_space_clone_cow_fork(sched_task_as(parent), sched_task_as(child),
                                                   &allocation_exhausted, &failure_free);
        else
#endif
            cloned = address_space_clone_cow(sched_task_as(parent), sched_task_as(child));
        if (!cloned) {
#ifdef CONFIG_SWAP
            if (fork_reclaim_admitted && allocation_exhausted) {
                uint64_t prefix = fork_free_before > before_cow ? fork_free_before - before_cow : 0;
                uint64_t peak = fork_free_before > failure_free ? fork_free_before - failure_free : 0;
                if (prefix <= UINT32_MAX && peak < UINT32_MAX) {
                    struct fork_cow_reclaim_state *state =
                        &((struct sched_task_object *)parent)->fork_cow_reclaim;
                    *state = (struct fork_cow_reclaim_state){
                        .cr3 = sched_task_as(parent)->cr3, .rip = parent_frame->rip,
                        .prefix_pages = (uint32_t)prefix,
                        .minimum_pages = (uint32_t)peak + 1, .active = true};
                }
            }
#endif
             goto fail;
        }
        child->address_space.executable_inode = sched_task_mm(parent)->executable_inode;
        storage_inode_retain(child->address_space.executable_inode);
        if(sched_task_mm(parent)->executable_denied_write) {
            if(storage_inode_deny_write(child->address_space.executable_inode)<0) {
                 goto fail;
            }
            child->address_space.executable_denied_write=true;
        }
        vfs_path_get(&sched_task_mm(parent)->executable_path,&child->address_space.executable_path);
        for (uint32_t i = 0; i < SCHED_TASK_VMA_MAX; ++i) {
            const struct task_vma *src = &sched_task_mm(parent)->vmas[i];
            struct task_vma *dst = &child->address_space.vmas[i];
            *dst = *src;
            dst->flags &= ~(TASK_VMA_FLAG_LOCKED | TASK_VMA_FLAG_LOCKONFAULT);
            dst->inode = NULL;
            dst->device_mapping = NULL;
            dst->mapping_file = NULL;
            dst->exec_source = NULL;
            dst->sysv_shm_attachment = NULL;
            if (src->inode) storage_inode_retain(dst->inode = src->inode);
            if (sched_task_vma_retain_device(dst, src) < 0) {  goto fail; }
            if (sched_task_vma_retain_file(dst, src) < 0) {  goto fail; }
            if (sysv_shm_vma_clone(child, dst, src) < 0) {  goto fail; }
        }
        for (uint32_t i = 0; i < sched_task_mm(parent)->vma_extra_count; ++i) {
            struct task_vma *dst = sched_task_vma_at(child, SCHED_TASK_VMA_MAX + i);
            if (!dst) {  goto fail; }
            const struct task_vma *src = &sched_task_mm(parent)->vma_extra[i];
            *dst = *src;
            dst->flags &= ~(TASK_VMA_FLAG_LOCKED | TASK_VMA_FLAG_LOCKONFAULT);
            dst->inode = NULL;
            dst->device_mapping = NULL;
            dst->mapping_file = NULL;
            dst->exec_source = NULL;
            dst->sysv_shm_attachment = NULL;
            if (src->inode) storage_inode_retain(dst->inode = src->inode);
            if (sched_task_vma_retain_device(dst, src) < 0) {  goto fail; }
            if (sched_task_vma_retain_file(dst, src) < 0) {  goto fail; }
            if (sysv_shm_vma_clone(child, dst, src) < 0) {  goto fail; }
        }
    }
    if (flags & CLONE_FILES) {
        child->shared_files = parent->shared_files;
        ++child->shared_files->references;
    } else {
        for (uint32_t i = 0; i < sched_task_fds(parent)->file_extra_count; ++i) {
            struct task_file *dst = sched_task_file_at(child, SCHED_TASK_FILE_MAX + i);
            if (!dst) {  goto fail; }
            *dst = sched_task_fds(parent)->file_extra[i];
        }
        if (syscall_clone_task_files(parent, child) < 0) {  goto fail; }
        files_retained = true;
    }
    /**
 * @brief exec_argv and exec_envp are interior pointers, so rebuild them to reference the child-owned packed string storage after the structure copy.
 */
    if (sched_set_task_exec_params(child_pid, parent->exec_argc, parent->exec_argv,
                                   parent->exec_envc, parent->exec_envp,
                                   parent->exec_data, parent->exec_data_len) < 0) {
         goto fail;
    }
    if (task_sysv_sem_clone(parent, child, flags) < 0) {  goto fail; }
    if (flags & CLONE_FS) {
        child->shared_fs = parent->shared_fs;
        ++child->shared_fs->references;
    }
    if (flags & CLONE_SIGHAND) {
        child->shared_sighand = parent->shared_sighand;
        ++child->shared_sighand->references;
    }
    if (flags & CLONE_THREAD) {
        child->shared_limits = parent->shared_limits;
        ++child->shared_limits->references;
    }
    task_groups_retain(child->groups);
    uint32_t child_pid_in_parent = pid_namespace_task_nr(child, parent->pid_ns);
    uint32_t child_tid_in_child = pid_namespace_task_nr(child, child->pid_ns);
    if (!child_pid_in_parent || !child_tid_in_child) goto fail;
    if (flags & CLONE_PARENT_SETTID)
        __builtin_memcpy((void *)(uintptr_t)parent_tid,&child_pid_in_parent,
                         sizeof(child_pid_in_parent));
    if (flags & CLONE_CHILD_SETTID) {
        /* Resolve COW on both possible pages without demand-faulting while
         * scheduler_lock is held; the task copy checks physical aliases. */
        uint64_t endpoints[] = {child_tid, child_tid + sizeof(child_pid) - 1};
        bool writable = true;
        for (unsigned i = 0; i < 2; ++i) {
            if (!address_space_user_page_writable(sched_task_as(child), endpoints[i]) &&
                (!address_space_handle_cow_fault(sched_task_as(child), endpoints[i]) ||
                 !address_space_user_page_writable(sched_task_as(child), endpoints[i]))) {
                writable = false;
                break;
            }
        }
        if (writable) (void)user_copy_to_task(child, child_tid, &child_tid_in_child,
                                               sizeof(child_tid_in_child));
    }
    if (flags & CLONE_VFORK) {
        /* Publish the parent/child relation while still holding
         * scheduler_lock.  The child cannot run and complete before the lock
         * is dropped, so the parent either observes a real completion or is
         * safely put to sleep by this transaction. */
        child->vfork_parent = parent;
        parent->vfork_child = child;
        parent->wake_tick = 0;
        parent->state = TASK_BLOCKED;
    }
    sched_task_identity_bind(child, identity);
#ifdef CONFIG_SECCOMP_FILTER
    seccomp_inherit(child, parent);
#endif
    landlock_inherit(child, parent);
    child->proc_read_chars = child->proc_write_chars = 0;
    child->proc_read_calls = child->proc_write_calls = 0;
    child->proc_read_bytes = child->proc_write_bytes = 0;
    child->cpu_user_ticks = child->cpu_system_ticks = 0;
    child->retired_user_ticks = child->retired_system_ticks = 0;
    if (cgroup2_fork_commit) cgroup2_fork_commit(child, parent);
    ++proc_created;
    sched_task_set_state_locked(child, TASK_READY);
    uint32_t tracer_pid = ptrace_fork_locked ? ptrace_fork_locked(parent, child, flags) : 0;
    if (child->state == TASK_READY) sched_request_reschedule_for_wake(child);
    kernel_spin_unlock_irqrestore(&scheduler_lock, lock_flags);
    if (ptrace_notify_stop) ptrace_notify_stop(tracer_pid);
    if (cgroup2_kick) cgroup2_kick();
    /* Execution ownership keeps the published child stable while this
     * non-scheduler-locked healthy-path MM identity preparation runs. */
    uint64_t generation;
    (void)mm_context_ensure_generation(sched_task_as(child), &generation);
    return (int64_t)child_pid_in_parent;

fail:
    /* Retain the blocked slot, but hide its unbound PID before allowing
     * provider puts to take scheduler_lock (e.g. Unix socket GC closing a
     * cgroup file from an SCM_RIGHTS queue). */
    pid_namespace_unassign_task_locked(child);
    child->pid = 0;
    if (child->shared_mm) --child->shared_mm->references;
    if (child->shared_files) --child->shared_files->references;
    kernel_spin_unlock_irqrestore(&scheduler_lock, lock_flags);
    pid_namespace_put(child->pid_ns);
    pid_namespace_put(pid_ns);
    pid_ns = NULL;
    child->pid_ns = NULL;
    pid_namespace_put(child->pid_ns_for_children);
    child->pid_ns_for_children = NULL;
    child->pid_map_count = 0;
    sched_task_fs_release(child);
    user_namespace_put(child->user_ns);
    child->user_ns = NULL;
    uts_namespace_put(child->uts_ns);
    child->uts_ns = NULL;
    net_namespace_put(child->net_ns);
    child->net_ns = NULL;
    ipc_namespace_put(child->ipc_ns);
    child->ipc_ns = NULL;
    cgroup_namespace_put(child->cgroup_ns);
    child->cgroup_ns = NULL;
    if (!child->shared_mm) {
        address_space_destroy(sched_task_as(child));
        sched_task_vma_release(child);
    }
    if (!child->shared_files) {
        if (files_retained) syscall_release_task_files(child);
        else {
            sched_task_file_release(child);
            sched_task_pty_release(child);
        }
    }
    kernel_free(child->exec_argv);
    kernel_free(child->exec_envp);
    kernel_free(child->exec_data);
    kernel_spin_lock_irqsave(&scheduler_lock, &lock_flags);
    task_zero(child);
    child->state = TASK_EXITED;
    child->running_cpu = SCHED_CPU_NONE;
    child->flags = TASK_FLAG_RESOURCES_RELEASED;
    kernel_spin_unlock_irqrestore(&scheduler_lock, lock_flags);
    sched_task_identity_put(identity);
    return -12;

fail_prepare:
    kernel_spin_unlock_irqrestore(&scheduler_lock, lock_flags);
    sched_task_fs_paths_put(&snapshot);
    pid_namespace_put(pid_ns);
    net_namespace_put(net_ns);
    ipc_namespace_put(ipc_ns);
    cgroup_namespace_put(cgroup_ns);
    uts_namespace_put(uts_ns);
    user_namespace_put(user_ns);
    sched_task_identity_put(identity);
    return -LINUX_ENOMEM;
}

#ifdef CONFIG_SWAP
/** @brief Discard a suspended fork's scalar-only COW reclaim continuation.
 * @param task Current or retiring task, nullable. Holds no MM/child references.
 */
void sched_fork_reclaim_cancel(struct task *task)
{
    if (!task) return;
    struct fork_cow_reclaim_state *state =
        &((struct sched_task_object *)task)->fork_cow_reclaim;
    if (!state->active) return;
    *state = (struct fork_cow_reclaim_state){0};
    sched_pressure_reset(task);
}

/** @brief Recount one suspended fork and advance one outer-writer reclaim batch.
 * @param task Current parent. @param frame Original live fork frame.
 * @return Zero when ready, a retry marker, or the original ENOMEM. No child,
 * MM pointer, physical reservation or scheduler lock survives this call.
 */
static int64_t fork_cow_reclaim_step(struct task *task, const struct trap_frame *frame)
{
    struct fork_cow_reclaim_state *state =
        &((struct sched_task_object *)task)->fork_cow_reclaim;
    uint32_t tables;
    uint64_t swapped;
    if (!frame || frame->rip < 2 || frame->rax != LINUX_SYS_FORK ||
        !kernel_execution_is_outermost() || task != sched_current_task() ||
        state->rip != frame->rip || state->cr3 != sched_task_as(task)->cr3 ||
        !address_space_fork_page_cost(sched_task_as(task), &tables, &swapped)) {
        sched_fork_reclaim_cancel(task); return -12;
    }
    uint64_t metadata = mm_fork_metadata_page_bound(sched_task_as(task), swapped);
    if (metadata == UINT64_MAX || metadata > UINT32_MAX - (uint64_t)tables ||
        metadata + tables > UINT32_MAX - (uint64_t)state->prefix_pages) {
        sched_fork_reclaim_cancel(task); return -12;
    }
    uint64_t required = metadata + tables + state->prefix_pages;
    if (required < state->minimum_pages) required = state->minimum_pages;
    uint64_t total = mm_total_memory_kib() / 4, reserve = mm_emergency_reserve_pages();
    if (total <= reserve || required > total - reserve) {
        sched_fork_reclaim_cancel(task); return -12;
    }
    memory_reclaim_fault_scope_begin(task, frame->rip - 2, frame->rsp);
    int rc = memory_try_reclaim((uint32_t)required, 0);
    memory_reclaim_fault_scope_end();
    if (rc == -EAGAIN) return KERNEL_SYSCALL_SWAP_CONTENDED;
    if (rc) { sched_fork_reclaim_cancel(task); return -12; }
    return 0;
}
#endif

int64_t sched_fork_current(const struct trap_frame *frame)
{
#ifdef CONFIG_SWAP
    struct task *parent = sched_current_task();
    if (parent && frame && frame->rax == LINUX_SYS_FORK && kernel_execution_is_outermost()) {
        struct fork_cow_reclaim_state *state =
            &((struct sched_task_object *)parent)->fork_cow_reclaim;
        if (state->active && (state->rip != frame->rip || state->cr3 != sched_task_as(parent)->cr3))
            sched_fork_reclaim_cancel(parent);
        if (state->active) {
            int64_t rc = fork_cow_reclaim_step(parent, frame);
            if (rc) return rc;
            sched_fork_reclaim_cancel(parent);
        }
        int64_t result = sched_clone_current(frame, 17, 0, 0, 0, 0);
        if (result == -12 && state->active) {
            /* Rollback may itself return many child tables and slab pages.
             * Demand a real ordinary-page gain beyond that post-rollback
             * snapshot, not merely a target the rollback already satisfied. */
            uint64_t free = mm_free_memory_kib() / 4, reserve = mm_emergency_reserve_pages();
            uint64_t ordinary = free > reserve ? free - reserve : 0;
            if (ordinary >= UINT32_MAX) { sched_fork_reclaim_cancel(parent); return -12; }
            if (state->minimum_pages <= ordinary) state->minimum_pages = (uint32_t)ordinary + 1;
            int64_t rc = fork_cow_reclaim_step(parent, frame);
            return rc ? rc : KERNEL_SYSCALL_SWAP_CONTENDED;
        }
        return result;
    }
#endif
    return sched_clone_current(frame, 17, 0, 0, 0, 0);
}

int64_t sched_vfork_current(const struct trap_frame *frame)
{
    /* kernel/fork.c:SYSCALL_DEFINE0(vfork): exit_signal = SIGCHLD (17). */
    return sched_clone_current(frame, CLONE_VM | CLONE_VFORK | 17,
                               0, 0, 0, 0);
}
