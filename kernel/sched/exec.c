#include <linux/spinlock.h>
#include <reliefnt/swap.h>
#include "internal.h"
#include <reliefnt/cgroup.h>

/** @brief Invalidate OOM holder snapshots after an exec root commit.
 * Production supplies the allocation-free notifier; detached scheduler
 * fixtures may omit it. The caller still owns the outer execution writer.
 */
extern void sched_oom_membership_changed(void) __attribute__((weak));

#ifdef CONFIG_SWAP
/** @brief Discard a committed exec's old-MM headroom and fault identity.
 * @param task Current execution-owned task, nullable. Its owned old pressure
 * link is unlinked; independent waits remain. No unrelated spinlock may be held.
 * Production links this helper; detached scheduler fixtures may omit it.
 */
extern void memory_headroom_exec_cancel(struct task_struct *task) __attribute__((weak));
#endif



void sched_truncate_file_mappings(const struct storage_node *node, uint64_t size)
{
    /* The execution lock pins task/VMA lifetimes and excludes concurrent
     * faults, fork and exec. Duplicate CLONE_VM entries are harmless. */
    for (uint32_t i = 0; i < task_count; ++i) {
        struct task_struct *task = tasks[i];
        if (task && task->kind == TASK_KIND_USER &&
            !(task->flags & TASK_FLAG_RESOURCES_RELEASED))
            syscall_mm_truncate_file(task, node, size);
    }
}

/**
 * @brief Attach an in-memory image and its length to the task with the given pid.
 */
void sched_set_task_image(uint32_t pid, const void *image, size_t image_len)
{
    struct task_struct *task = sched_find(pid);
    if (!task) {
        return;
    }
    task->image = image;
    task->image_len = image_len;
}

/**
 * @brief Record the storage node backing a task's image and flag it for a lazy load.
 */
void sched_set_task_image_node(uint32_t pid, const struct storage_node *node)
{
    struct task_struct *task = sched_find(pid);
    if (!task) {
        return;
    }
    task->image_node = node ? *node : (struct storage_node){0};
    task->flags |= TASK_FLAG_PENDING_LOAD;
}

/**
 * @brief Copy path into the task's fixed path field, resolving the task by pid.
 */
void sched_set_task_path(uint32_t pid, const char *path)
{
    task_copy_path(sched_find(pid), path);
}

/** @brief Copy exec metadata into exactly sized task-owned allocations.
 * @param task Destination task; existing metadata survives allocation failure.
 * @param argc Argument count. @param argv Pointers into data.
 * @param envc Environment count. @param envp Pointers into data.
 * @param data Packed NUL-terminated strings. @param data_len Valid packed bytes.
 * @return Zero, -EINVAL for invalid metadata, -E2BIG, or -ENOMEM.
 */
int sched_copy_task_exec_params(struct task_struct *task,
                                uint32_t argc, char *const argv[],
                                uint32_t envc, char *const envp[],
                                const char *data, uint32_t data_len)
{
    if (!task || (data_len && !data)) return -22;
    uint64_t pointers = ((uint64_t)(argc ? argc : 1) + envc) * sizeof(char *);
    uint32_t limit = SCHED_EXEC_DATA_MAX;
    if (argc > SCHED_EXEC_ARG_MAX || envc > SCHED_EXEC_ENV_MAX || pointers >= limit ||
        data_len > limit - pointers) return -7;
    char **new_argv = kernel_malloc(((size_t)argc + 1) * sizeof(char *));
    char **new_envp = kernel_malloc(((size_t)envc + 1) * sizeof(char *));
    char *new_data = kernel_malloc(data_len ? data_len : 1);
    if (!new_argv || !new_envp || !new_data) {
        kernel_free(new_argv); kernel_free(new_envp); kernel_free(new_data);
        return -12;
    }
    if (data_len) __builtin_memcpy(new_data, data, data_len);
    for (unsigned v = 0; v < 2; ++v) {
        uint32_t count = v ? envc : argc;
        char *const *src = v ? envp : argv;
        char **dst = v ? new_envp : new_argv;
        for (uint32_t i = 0; i < count; ++i) {
            uintptr_t offset = src && src[i] ? (uintptr_t)src[i] - (uintptr_t)data : UINTPTR_MAX;
            if (offset >= data_len) {
                kernel_free(new_argv); kernel_free(new_envp); kernel_free(new_data);
                return -22;
            }
            dst[i] = new_data + offset;
        }
        dst[count] = NULL;
    }
    kernel_free(task->exec_argv); kernel_free(task->exec_envp); kernel_free(task->exec_data);
    task->exec_argv = new_argv; task->exec_envp = new_envp; task->exec_data = new_data;
    task->exec_argc = argc; task->exec_envc = envc; task->exec_data_len = data_len;
    return 0;
}

/** @brief Assign a task's next launch arguments using owned heap storage.
 * @param pid Destination task ID.
 * @param argc Argument count. @param argv Pointers into data.
 * @param envc Environment count. @param envp Pointers into data.
 * @param data Packed strings. @param data_len Number of valid bytes.
 * @return Zero or a negative validation/allocation error.
 */
int sched_set_task_exec_params(uint32_t pid, uint32_t argc, char *const argv[],
                                uint32_t envc, char *const envp[],
                                const char *data, uint32_t data_len)
{
    return sched_copy_task_exec_params(sched_find(pid), argc, argv, envc, envp, data, data_len);
}

/** @brief Retire sibling threads and detach execution state before image commit.
 * @param task Current task under exclusive execution ownership; required.
 * @return Zero when ready, negative file-table error, or EAGAIN while a remote
 * sibling is retiring. Retains the filesystem state shared via CLONE_FS.
 * During de-threading, the child subreaper setting follows the process
 * identity; the retired leader's PID charge does not. Called without
 * scheduler_lock; takes it for signals and the leader handover. Success
 * resets the saved FS/GS bases and GS selector before the new image can run.
 */
int sched_prepare_exec_current(struct task_struct *task)
{
    int result = syscall_unshare_task_files(task);
    if (result < 0) return result;
    if (task) {
        task->rseq_area = 0;
        task->rseq_len = 0;
        task->rseq_sig = 0;
    }
    uint32_t group = sched_task_tgid(task);
    struct task_struct *leader = sched_find(group);
    bool pending = false;
    for (uint32_t i = 0; i < task_count; ++i) {
        struct task_struct *other = tasks[i];
        if (other == task || sched_task_tgid(other) != group) continue;
        if (other->state != TASK_EXITED) sched_exit(other->pid, 0);
        if (other->state != TASK_EXITED || other->running_cpu != SCHED_CPU_NONE) pending = true;
        else if (!(other->flags & TASK_FLAG_RESOURCES_RELEASED)) {
            sched_release_task_resources(other);
            if (!(other->flags & TASK_FLAG_RESOURCES_RELEASED)) pending = true;
        }
    }
    /* Remote members retire at their next kernel boundary before mm changes. */
    if (pending) return -11;
    storage_drain_task_io(task->pid);
#ifdef CONFIG_SWAP
    int cleanup = futex_task_exit_step(task);
    if (cleanup == 0 || cleanup == SWAP_STORAGE_CONTENDED) return -EAGAIN;
    if (cleanup != 1) return cleanup < 0 ? cleanup : -EIO;
    *sched_futex_exit_cursor(task) = (struct futex_exit_cursor){0};
    __atomic_store_n(&task->futex_state, FUTEX_STATE_OK, __ATOMIC_RELEASE);
#else
    futex_exec_release(task);
#endif
    task->robust_list = 0;
    sched_timer_clear(task);
    uint64_t signal_flags;
    raw_spin_lock_irqsave(&scheduler_lock, signal_flags);
    kernel_signal_detach_process(task);
    raw_spin_unlock_irqrestore(&scheduler_lock, signal_flags);
    if (leader) {
        task->alarm_deadline = leader->alarm_deadline;
        task->alarm_interval_ns = leader->alarm_interval_ns;
        task->alarm_last_expiry = leader->alarm_last_expiry;
    }
    const struct task_struct *tracer = sched_find(task->ptrace_tracer_pid);
    task->ptrace_exec_old_tid = tracer ? pid_namespace_task_nr(task, tracer->pid_ns) : 0;
    if (leader && leader != task) {
        uint64_t flags;
        raw_spin_lock_irqsave(&scheduler_lock, flags);
        uint32_t old_tid = task->pid;
        task->parent_pid = leader->parent_pid;
        task->parent_exit_signal = leader->parent_exit_signal;
        task->parent_exit_notified = 0;
        task->child_subreaper = __atomic_load_n(&leader->child_subreaper, __ATOMIC_RELAXED);
        task->flags |= leader->flags & TASK_FLAG_WAITABLE_CHILD;
        leader->flags &= ~TASK_FLAG_WAITABLE_CHILD;
        if (cgroup2_task_reap) cgroup2_task_reap(leader);
        leader->process_pending_signals = 0;
        leader->alarm_deadline = 0;
        leader->alarm_interval_ns = leader->alarm_last_expiry = 0;
        __builtin_memcpy(task->cpu_itimers, leader->cpu_itimers, sizeof(task->cpu_itimers));
        __builtin_memset(leader->cpu_itimers, 0, sizeof(leader->cpu_itimers));
        sched_task_identity_swap(task,leader);
        leader->pid = old_tid;
        task->pid = group;
        /* de_thread() consumes the retired leader without a second zombie
         * notification under the exec caller's former TID. Namespace IDs
         * and held proc/pidfd identities follow the surviving process. */
        pid_namespace_unassign_task_locked(task);
        task->pid_map_count = leader->pid_map_count;
        __builtin_memcpy(task->pid_numbers, leader->pid_numbers, sizeof(task->pid_numbers));
        leader->pid_map_count = 0;
        __builtin_memset(leader->pid_numbers, 0, sizeof(leader->pid_numbers));
        sched_ptrace_unlink_locked(leader);
        sched_task_identity_detach(leader);
        task->retired_user_ticks = leader->retired_user_ticks;
        task->retired_system_ticks = leader->retired_system_ticks;
        leader->retired_user_ticks = leader->retired_system_ticks = 0;
        cpu_accounting_retire_thread(leader);
        leader->pid = 0;
        /* A tick may have rescanned while this task was still a nonleader.
         * Publish the transferred alarm with its new process identity. */
        sched_deadline_include(&scheduler_next_alarm_tick, task->alarm_deadline);
        for (uint32_t i = 0; i < task_count; ++i) {
            if (tasks[i]->pdeath_parent_pid == old_tid) tasks[i]->pdeath_parent_pid = group;
            if (tasks[i]->ptrace_tracer_pid == old_tid) tasks[i]->ptrace_tracer_pid = group;
        }
        current_pid[scheduler_cpu_index()] = group;
        current_task[scheduler_cpu_index()] = task;
        raw_spin_unlock_irqrestore(&scheduler_lock, flags);
        if (cgroup2_kick) cgroup2_kick();
    }
    if (task->shared_sighand) {
        struct task_sighand_state *old = task->shared_sighand;
        for (unsigned i = 0; i < KERNEL_SIGNAL_ACTION_MAX; ++i) task->signal_actions[i] = old->actions[i];
        task->shared_sighand = NULL;
        if (!--old->references) kernel_free(old);
    }
    task->fs_base = 0;
    task->gs_base = 0;
    task->gs_selector = 0;
    task->gs_restore_pending = true;
    return 0;
}

/**
 * @brief Commit an exec address space and release the task's previous mappings.
 * @param task Execution-owned current task, after exec's last fallible check.
 * @param replacement Prepared address space whose ownership transfers to task.
 * @return None; this commit cannot fail or return to the replaced user image.
 * @note Task context. Cancel saved graphics user pointers, release a vfork
 * parent, activate the kernel CR3 and drop the old mm/VMA owner references
 * before installing the replacement. The committed root change invalidates
 * OOM holder snapshots and old-MM headroom identity. No scheduler or unrelated
 * spinlock spans wait unlink or any provider callback.
 */
void sched_exec_replace_mm(struct task_struct *task, const struct mm_struct *replacement)
{
#ifdef CONFIG_SWAP
    /* This is past exec's last fallible check, before the old root can be
     * destroyed or recycled. Failed exec preparation keeps its old token. */
    if(memory_headroom_exec_cancel)memory_headroom_exec_cancel(task);
#endif
    struct task_address_space_state *old = task->shared_mm;
    /* exec_mmap() calls exec_mm_release() before the new mm is activated.
     * At this point userland_exec_current_path() cannot fail any more, so a
     * vfork parent must be released even though the child is still loading
     * the new image lazily.  A failing execve returns before this function
     * and therefore never wakes the parent early. */
    sched_vfork_child_done(task);
    paging_load_cr3(paging_kernel_cr3());
    if (!old || !--old->references) {
        address_space_destroy(sched_task_as(task));
        sched_task_vma_release(task);
        if (old) kernel_free(old);
    }
    task->shared_mm = NULL;
    task->address_space = (struct task_address_space_state){.as = *replacement};
    if (sched_oom_membership_changed) sched_oom_membership_changed();
}
