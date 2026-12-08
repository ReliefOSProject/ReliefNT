/*
 * ReliefOS process syscall handlers: process identity, groups, signals,
 * priorities, and resource limits.
 */
#include <reliefnt/sched.h>
#include <reliefnt/pid_namespace.h>
#include <reliefnt/seccomp.h>
#include <reliefnt/signal.h>
#include <reliefnt/console.h>
#include <reliefnt/power.h>
#include <reliefnt/mm.h>
#include <reliefnt/storage.h>
#include <reliefnt/syscall.h>
#include <reliefnt/time.h>
#include <reliefnt/usercopy.h>
#include <reliefnt/swap.h>
#include <reliefnt/syscall_internal.h>
#include <reliefnt/version.h>
#include <reliefnt/uts.h>
#include <reliefnt/arch.h>
#include <reliefnt/smp.h>
#include <linux/arch_prctl.h>
#include <linux/reboot.h>
#include <linux/utsname.h>
#include <linux/futex.h>
#include <linux/sched.h>
#include <linux/rseq.h>
#include <linux/errno.h>
#include <linux/time.h>
#include <reliefos/signal_abi.h>
#include <linux/signal.h>
#include <linux/capability.h>
#include <linux/securebits.h>
#include <reliefos/auth_abi.h>
#include <reliefos/system_abi.h>
#include <reliefos/prctl.h>
#include <stdint.h>


#define RELIEFOS_MEMBARRIER_SUPPORTED \
    (MEMBARRIER_CMD_GLOBAL | MEMBARRIER_CMD_GLOBAL_EXPEDITED | \
     MEMBARRIER_CMD_REGISTER_GLOBAL_EXPEDITED | MEMBARRIER_CMD_PRIVATE_EXPEDITED | \
     MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED | MEMBARRIER_CMD_GET_REGISTRATIONS | \
     MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE | MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE)

/** @brief Resolve a native PID/TID in the caller's active PID namespace. */
static struct task *process_find_pid(struct task *caller, uint32_t pid, bool include_threads)
{
    if (!pid) return caller;
    return caller ? pid_namespace_find_task(caller->pid_ns, pid, include_threads) : NULL;
}

/** @brief Prepare a small signal or process operand before its first access.
 * @param task Current user task. @param address User address. @param size Bytes.
 * @param writing True for output. @return Zero, EFAULT, or private contention.
 * Called only at the outer syscall writer, before any affected state change.
 */
static int process_prepare_user(struct task *task, uint64_t address, uint64_t size,
                                bool writing)
{
    int rc = swap_prepare_user_range(task, address, size, writing);
    if (rc == SWAP_STORAGE_CONTENDED) return KERNEL_SYSCALL_SWAP_CONTENDED;
    return rc < 0 ? -LINUX_EFAULT : 0;
}

/**
 * @brief Implement Linux get/set/prlimit ordering and process-wide limit updates.
 * Input is captured before an overlapping old-limit output is written. Linux
 * commits the update before reporting an old-limit copy fault; preserve that.
 * All Linux resource identifiers remain available through the native ABI.
 * Limits without an enforcement point remain available for queries and updates.
 * @param number Resource-limit syscall number.
 * @param a0 First syscall argument. @param a1 Second syscall argument.
 * @param a2 Third syscall argument. @param a3 Fourth syscall argument.
 * @return Zero on success, or a negative Linux errno or retry sentinel.
 * Cross-process overrides use the target's owning user namespace.
 * Increasing a hard limit requires CAP_SYS_RESOURCE in the initial user namespace.
 */
static int64_t process_resource_limit(uint64_t number, uint64_t a0, uint64_t a1,
                                      uint64_t a2, uint64_t a3)
{
    struct task *caller = sched_current_task();
    bool combined = number == LINUX_SYS_PRLIMIT64;
    uint32_t resource = (uint32_t)(combined ? a1 : a0);
    uint64_t new_pointer = combined ? a2 : number == LINUX_SYS_SETRLIMIT ? a1 : 0;
    uint64_t old_pointer = combined ? a3 : number == LINUX_SYS_GETRLIMIT ? a1 : 0;
    bool setting = new_pointer || number == LINUX_SYS_SETRLIMIT;
    struct linux_rlimit64 next, previous;
    if (setting) {
#ifdef CONFIG_SWAP
        if (caller && caller->lookup_scope.armed) {
            struct task_user_text snapshot={0};
            int prep=task_lookup_user_bytes(caller,new_pointer,sizeof(next),&snapshot);
            if(prep)return prep;
            __builtin_memcpy(&next,snapshot.text,sizeof(next));
        } else
#endif
        {
        int prep = process_prepare_user(caller, new_pointer, sizeof(next), false);
        if (prep) return prep;
        if (!user_range_ok(new_pointer, sizeof(next))) return -LINUX_EFAULT;
        /* User buffers need not have natural alignment. */
        for (uint32_t i = 0; i < sizeof(next); ++i)
            ((uint8_t *)&next)[i] = ((const uint8_t *)(uintptr_t)new_pointer)[i];
        }
    }
    struct task *target;
#ifdef CONFIG_SWAP
    struct task_lookup_path *identity_slot=NULL;
    if(combined && (uint32_t)a0 && caller && caller->lookup_scope.armed) {
        int rc=task_lookup_scope_next(caller,&identity_slot);if(rc)return rc;
        if(identity_slot->name &&
           (identity_slot->flags!=TASK_LOOKUP_PRLIMIT_IDENTITY_KIND ||
            identity_slot->dirfd!=(int32_t)(uint32_t)a0))return -LINUX_EINVAL;
    }
    if(identity_slot && identity_slot->name)
        target=sched_task_identity_task((struct task_identity *)identity_slot->name);
    else
#endif
        target=combined && (uint32_t)a0 ? process_find_pid(caller, (uint32_t)a0, true) : caller;
    if (!target) return -LINUX_ESRCH;
    if (combined && caller != target && !task_ns_capable(caller, target->user_ns, CAP_SYS_RESOURCE) &&
        (caller->uid != target->uid || caller->uid != target->euid || caller->uid != target->suid ||
         caller->gid != target->gid || caller->gid != target->egid || caller->gid != target->sgid))
        return -LINUX_EPERM;
    if (resource >= LINUX_RLIM_NLIMITS) return -LINUX_EINVAL;
    if (setting && next.rlim_cur > next.rlim_max) return -LINUX_EINVAL;
    if (setting && resource == LINUX_RLIMIT_NOFILE && next.rlim_max > SCHED_NR_OPEN)
        return -LINUX_EPERM;
    bool cap_sys_resource =
        (task_initial_capabilities(caller) & (1ULL << CAP_SYS_RESOURCE)) != 0;
    if (setting && !cap_sys_resource && old_pointer) {
        int result = sched_task_rlimit_get(target, resource, &previous);
        if (result) return result;
        if (next.rlim_max > previous.rlim_max) return -LINUX_EPERM;
    }
    if ((old_pointer || number == LINUX_SYS_GETRLIMIT) &&
        process_prepare_user(caller, old_pointer, sizeof(previous), true) ==
            KERNEL_SYSCALL_SWAP_CONTENDED) {
#ifdef CONFIG_SWAP
        if(identity_slot && !identity_slot->name) {
            struct task_identity *identity=NULL;
            int rc=sched_task_identity_get(target,&identity);if(rc)return rc;
            identity_slot->name=(char *)identity;
            identity_slot->flags=TASK_LOOKUP_PRLIMIT_IDENTITY_KIND;
            identity_slot->dirfd=(int32_t)(uint32_t)a0;
        }
#endif
        return KERNEL_SYSCALL_SWAP_CONTENDED;
    }
    int limit_result;
    if (setting)
        limit_result = sched_task_rlimit_set(target, resource, &next,
                                             cap_sys_resource, &previous);
    else if (old_pointer || number == LINUX_SYS_GETRLIMIT)
        limit_result = sched_task_rlimit_get(target, resource, &previous);
    else
        limit_result = 0;
    if (limit_result) return limit_result;
    if (old_pointer || number == LINUX_SYS_GETRLIMIT) {
        if (!user_range_writable(old_pointer, sizeof(previous))) return -LINUX_EFAULT;
        for (uint32_t i = 0; i < sizeof(previous); ++i)
            ((uint8_t *)(uintptr_t)old_pointer)[i] = ((const uint8_t *)&previous)[i];
    }
    return 0;
}

/** @brief Check the ownership rule used by Linux priority operations.
 * @param caller Borrowed credentials supplying the effective UID.
 * @param target Borrowed credentials supplying the real and effective UIDs.
 * @return True if the caller's effective UID matches either target UID.
 */
static bool process_same_owner(const struct task *caller, const struct task *target)
{
    return caller->euid == target->uid || caller->euid == target->euid;
}

/** @brief Read or update one task's Linux nice value.
 * @param caller Execution-owned caller with stable credentials.
 * @param target Borrowed task or NULL for a missing PID.
 * @param value Requested nice value for an update.
 * @param set True to update, false to query.
 * @return Zero on update, 20 minus the nice value on query, or negative errno.
 */
static int process_priority_one(struct task *caller,struct task *target,int32_t value,bool set)
{
    if (!target || target->kind != TASK_KIND_USER ||
        (target->state == TASK_EXITED && !(target->flags & TASK_FLAG_WAITABLE_CHILD)))
        return -LINUX_ESRCH;
    if (!set) return 20-target->priority;
    if (!process_same_owner(caller,target) &&
        !task_ns_capable(caller,target->user_ns,CAP_SYS_NICE)) return -LINUX_EPERM;
    return sched_task_priority_set(target->pid,value,caller,NULL);
}

/** @brief Apply Linux process, process-group or real-UID nice selection.
 * @param caller Execution-owned caller whose namespaces scope the lookup.
 * @param which Native PRIO_PROCESS, PRIO_PGRP or PRIO_USER selector.
 * @param who Namespace-relative ID or zero to select the caller's ID.
 * @param value Requested nice value for an update.
 * @param set True to update, false to query.
 * @return Zero on update, 20 minus the lowest nice value on query, or negative errno.
 * Group updates continue through permission failures and keep successful changes.
 */
static int process_priority(struct task *caller,int32_t which,uint32_t who,int32_t value,bool set)
{
    if (which < LINUX_PRIO_PROCESS || which > LINUX_PRIO_USER) return -LINUX_EINVAL;
    if (!caller) return -LINUX_ESRCH;
    if (which == LINUX_PRIO_PROCESS)
        return process_priority_one(caller,process_find_pid(caller,who,true),value,set);
    uint32_t id;
    if (which == LINUX_PRIO_PGRP) {
        id=who ? pid_namespace_group_global(caller->pid_ns,who) : caller->process_group;
        if (!id) return -LINUX_ESRCH;
    } else {
        id=who ? user_namespace_id_to_kernel(caller->user_ns,false,who) : caller->uid;
        if (id == UINT32_MAX) return -LINUX_ESRCH;
    }
    int result=-LINUX_ESRCH;
    for (uint32_t i=0;; ++i) {
        struct task *target=sched_task_at(i);
        if (!target) break;
        uint32_t task_id=which == LINUX_PRIO_PGRP ? target->process_group : target->uid;
        if (task_id != id || !pid_namespace_task_nr(target,caller->pid_ns)) continue;
        int rc=process_priority_one(caller,target,value,set);
        if (rc == -LINUX_ESRCH) continue;
        if ((set && (rc < 0 || result == -LINUX_ESRCH)) || (!set && rc > result))
            result=rc;
    }
    return result;
}

/** @brief Commit global UIDs with namespace-root capability transitions.
 * @param task Execution-owned caller retaining its user namespace.
 * @param real Next global real UID. @param effective Next global effective UID.
 * @param saved Next global saved UID.
 * Filesystem UID follows the effective UID. securebits govern capability
 * changes, while process-count accounting retains global real-UID identity.
 */
static void process_commit_uids(struct task *task, uint32_t real, uint32_t effective,
                                 uint32_t saved)
{
    uint64_t permitted = task->cap_permitted;
    uint64_t caps = task->cap_effective;
    uint32_t root = user_namespace_id_to_kernel(task->user_ns, false, 0);
    if (!(task->securebits & SECBIT_NO_SETUID_FIXUP)) {
        if ((task->uid == root || task->euid == root || task->suid == root) &&
            real != root && effective != root && saved != root) {
            if (!(task->securebits & SECBIT_KEEP_CAPS)) permitted = caps = 0;
            task->cap_ambient = 0;
        }
        if (task->euid == root && effective != root) caps = 0;
        if (task->euid != root && effective == root) caps = permitted;
    }
    if (task->uid != real)
        task->nproc_exceeded = real && sched_user_task_count(real) > sched_task_limits(task)->nproc.rlim_cur;
    task_credentials_prepare(task, effective, task->egid, effective, task->fsgid, permitted);
    task->uid = real;
    task->euid = task->fsuid = effective;
    task->suid = saved;
    task->cap_permitted = permitted;
    task->cap_effective = caps;
}

/** @brief Commit validated global GIDs and reset filesystem GID.
 * @param task Execution-owned caller. @param real Next global real GID.
 * @param effective Next global effective GID. @param saved Next global saved GID.
 * Credential preparation clears dumpability and parent-death signals as needed.
 */
static void process_commit_gids(struct task *task, uint32_t real, uint32_t effective,
                                 uint32_t saved)
{
    task_credentials_prepare(task, task->euid, effective, task->fsuid, effective,
                              task->cap_permitted);
    task->gid = real;
    task->egid = task->fsgid = effective;
    task->sgid = saved;
}

int64_t syscall_linux_signal(uint64_t number, uint64_t signal_number,
                             uint64_t action_ptr, uint64_t old_action_ptr,
                             uint64_t mask_ptr, uint64_t sigset_size)
{
    struct task *task = sched_current_task();
    (void)sigset_size;
    if (!task) return -RELIEFOS_EPERM;

    if (number == LINUX_SYS_SIGALTSTACK) {
        struct linux_sigaltstack old = {task->signal_stack_base, 2, 0, task->signal_stack_size};
        bool on_stack = task->signal_stack_size && task->frame.rsp >= task->signal_stack_base &&
            task->frame.rsp - task->signal_stack_base < task->signal_stack_size;
        if (task->signal_stack_size) old.flags = task->signal_stack_flags | (on_stack ? 1 : 0);
        struct linux_sigaltstack requested;
        if (signal_number) {
            int prep = process_prepare_user(task, signal_number, sizeof(requested), false);
            if (prep) return prep;
            if (!user_range_ok(signal_number, sizeof(requested))) return -RELIEFOS_EFAULT;
            requested = *(const struct linux_sigaltstack *)(uintptr_t)signal_number;
            if (on_stack) return -RELIEFOS_EPERM;
            if ((uint32_t)requested.flags & ~(2u | 0x80000000u)) return -RELIEFOS_EINVAL;
            if (!(requested.flags & 2)) {
                if (requested.size < 2048) return -RELIEFOS_ENOMEM;
                if (requested.sp >= RELIEFNT_USER_TOP || requested.size > RELIEFNT_USER_TOP - requested.sp)
                    return -RELIEFOS_EINVAL;
            }
        }
        if (action_ptr) {
            int prep = process_prepare_user(task, action_ptr, sizeof(old), true);
            if (prep) return prep;
        }
        if (action_ptr && !user_range_writable(action_ptr, sizeof(old))) return -RELIEFOS_EFAULT;
        if (signal_number) {
            task->signal_stack_base = requested.flags & 2 ? 0 : requested.sp;
            task->signal_stack_size = requested.flags & 2 ? 0 : requested.size;
            task->signal_stack_flags = (uint32_t)requested.flags & 0x80000000u;
        }
        if (action_ptr) *(struct linux_sigaltstack *)(uintptr_t)action_ptr = old;
        return 0;
    }
    if (number == LINUX_SYS_RT_SIGPENDING) {
        if (action_ptr != 8) return -RELIEFOS_EINVAL;
        int prep = process_prepare_user(task, signal_number, 8, true);
        if (prep) return prep;
        if (!user_range_writable(signal_number, 8)) return -RELIEFOS_EFAULT;
        *(uint64_t *)(uintptr_t)signal_number = sched_task_pending(task) & task->blocked_signals;
        return 0;
    }
    if (number == LINUX_SYS_RT_SIGSUSPEND) {
        uint64_t requested_mask;
        if (action_ptr != sizeof(uint64_t)) return -RELIEFOS_EINVAL;
        if (signal_number) {
            int prep = process_prepare_user(task, signal_number, sizeof(uint64_t), false);
            if (prep) return prep;
        }
        if (!signal_number || !user_range_ok(signal_number, sizeof(uint64_t))) {
            return -RELIEFOS_EFAULT;
        }
        requested_mask = *(const uint64_t *)(uintptr_t)signal_number;
        task->sigsuspend_saved_mask = task->blocked_signals;
        task->sigsuspend_active = 1;
        task->blocked_signals = requested_mask;
        task->blocked_signals &= ~((1ULL << 8) | (1ULL << 18));
        if (!(sched_task_pending(task) & ~task->blocked_signals)) sched_block_current();
        return -RELIEFOS_EINTR;
    }

    if (number == LINUX_SYS_RT_SIGPROCMASK) {
        uint64_t set = 0;
        uint64_t old = task->blocked_signals;
        if (mask_ptr != sizeof(uint64_t)) return -RELIEFOS_EINVAL;
        if (action_ptr) {
#ifdef CONFIG_SWAP
            if(task->lookup_scope.armed) {
                struct task_user_text snapshot={0};
                int prep=task_lookup_user_bytes(task,action_ptr,sizeof(set),&snapshot);
                if(prep)return prep;
                __builtin_memcpy(&set,snapshot.text,sizeof(set));
            } else
#endif
            {
            int prep = process_prepare_user(task, action_ptr, sizeof(uint64_t), false);
            if (prep) return prep;
            if (!user_range_ok(action_ptr, sizeof(uint64_t))) return -RELIEFOS_EFAULT;
            __builtin_memcpy(&set,(const void *)(uintptr_t)action_ptr,sizeof(set));
            }
        }
        if (old_action_ptr) {
            int prep = process_prepare_user(task, old_action_ptr, sizeof(uint64_t), true);
            if (prep) return prep;
            if (!user_range_writable(old_action_ptr, sizeof(uint64_t))) return -RELIEFOS_EFAULT;
            __builtin_memcpy((void *)(uintptr_t)old_action_ptr,&old,sizeof(old));
        }
        /* Linux: SIG_BLOCK=0, SIG_UNBLOCK=1, SIG_SETMASK=2. */
        if (!action_ptr) return 0;
        if (signal_number == 0) task->blocked_signals |= set;
        else if (signal_number == 1) task->blocked_signals &= ~set;
        else if (signal_number == 2) task->blocked_signals = set;
        else return -RELIEFOS_EINVAL;
        task->blocked_signals &= ~((1ULL << 8) | (1ULL << 18));
        return 0;
    }

    if (number == LINUX_SYS_RT_SIGACTION) {
        struct reliefos_linux_sigaction request = {0};
        struct kernel_signal_action previous = {0};
        struct reliefos_linux_sigaction *old_action;
        int ret;

        if (signal_number == 0 || signal_number >= LINUX_NSIG || signal_number == 9 ||
            signal_number == 19) return -RELIEFOS_EINVAL;
        if (mask_ptr != sizeof(uint64_t)) return -RELIEFOS_EINVAL;
        if (action_ptr) {
            int prep = process_prepare_user(task, action_ptr, sizeof(request), false);
            if (prep) return prep;
        }
        if (old_action_ptr) {
            int prep = process_prepare_user(task, old_action_ptr, sizeof(request), true);
            if (prep) return prep;
        }
        if (action_ptr && !user_range_ok(action_ptr, sizeof(request))) return -RELIEFOS_EFAULT;
        if (old_action_ptr && !user_range_writable(old_action_ptr, sizeof(request))) return -RELIEFOS_EFAULT;
        if (action_ptr) {
            request = *(const struct reliefos_linux_sigaction *)(uintptr_t)action_ptr;
            if (request.handler != 0 && request.handler != 1 &&
                !request.restorer) return -RELIEFOS_EFAULT;
        }
        previous = sched_task_actions(task)[signal_number];
        ret = action_ptr ? kernel_signal_set_action(task, (int)signal_number,
                                       request.handler, request.mask, request.flags,
                                       request.restorer, NULL) : 0;
        if (ret < 0) return -RELIEFOS_EINVAL;
        if (old_action_ptr) {
            old_action = (struct reliefos_linux_sigaction *)(uintptr_t)old_action_ptr;
            old_action->handler = previous.handler;
            old_action->mask = previous.mask;
            old_action->flags = previous.flags;
            old_action->restorer = previous.restorer;
        }
        return 0;
    }
    return -RELIEFOS_ENOSYS;
}

/**
 * @brief Apply a process-control operation to the execution-owned calling task.
 * @param option Linux or ReliefNT prctl selector, narrowed to unsigned int.
 * @param arg2 Selector-specific value or validated user address.
 * @param arg3 Selector-specific value; reserved for uname selection.
 * @param arg4 Selector-specific value; reserved for uname selection.
 * @param arg5 Selector-specific value; reserved for uname selection.
 * @return Operation result or negative errno. Uname selection needs no
 * capability and affects only this task and subsequently created descendants.
 * Child subreaper selection is unprivileged and shared by the thread group.
 */
int64_t syscall_process_prctl(uint64_t option, uint64_t arg2, uint64_t arg3,
                              uint64_t arg4, uint64_t arg5)
{
    struct task *task = sched_current_task();
    if (!task) return -LINUX_ESRCH;
    switch ((uint32_t)option) {
    case RELIEFOS_PR_SET_UNAME_LINUX:
        if (arg2 > 1 || arg3 || arg4 || arg5) return -LINUX_EINVAL;
        task->uname_linux = arg2 != 0;
        return 0;
    case RELIEFOS_PR_GET_UNAME_LINUX:
        if (arg2 || arg3 || arg4 || arg5) return -LINUX_EINVAL;
        return task->uname_linux;
    case LINUX_PR_SET_PDEATHSIG:
        /* Linux valid_signal() admits 0 (clear) through _NSIG. */
        if (arg2 > LINUX_NSIG) return -LINUX_EINVAL;
        task->pdeath_signal = (uint32_t)arg2;
        return 0;
    case LINUX_PR_GET_PDEATHSIG:
        { int prep=process_prepare_user(task,arg2,sizeof(int),true);if(prep)return prep; }
        if (!user_range_writable(arg2, sizeof(int))) return -RELIEFOS_EFAULT;
        *(int *)(uintptr_t)arg2 = (int)task->pdeath_signal;
        return 0;
    case LINUX_PR_SET_NAME: {
        char name[16] = {0};
        for (unsigned i = 0; i < sizeof(name) - 1; ++i) {
            if (arg2 > UINT64_MAX - i) return -RELIEFOS_EFAULT;
            int prep=process_prepare_user(task,arg2+i,1,false);if(prep)return prep;
            if (!user_range_ok(arg2 + i, 1)) return -RELIEFOS_EFAULT;
            name[i] = *(const char *)(uintptr_t)(arg2 + i);
            if (!name[i]) break;
        }
        __builtin_memset(task->name_storage, 0, sizeof(task->name_storage));
        __builtin_memcpy(task->name_storage, name, sizeof(name));
        task->name = task->name_storage;
        return 0;
    }
    case LINUX_PR_GET_NAME:
        { int prep=process_prepare_user(task,arg2,16,true);if(prep)return prep; }
        if (!user_range_writable(arg2, 16)) return -RELIEFOS_EFAULT;
        __builtin_memcpy((void *)(uintptr_t)arg2, task->name_storage, 16);
        return 0;
    case LINUX_PR_GET_DUMPABLE:
        return !sched_task_mm(task)->nondumpable;
    case LINUX_PR_SET_DUMPABLE:
        if (arg2 > 1) return -RELIEFOS_EINVAL;
        sched_task_mm(task)->nondumpable = !arg2;
        return 0;
    case LINUX_PR_SET_CHILD_SUBREAPER:
    case LINUX_PR_GET_CHILD_SUBREAPER: {
        /* Execution ownership pins this process's group leader, even if its
         * own thread has exited; adoption can sample the flag under scheduler_lock. */
        struct task *leader = sched_find(sched_task_tgid(task));
        if (!leader) return -LINUX_ESRCH;
        if ((uint32_t)option == LINUX_PR_SET_CHILD_SUBREAPER) {
            __atomic_store_n(&leader->child_subreaper, arg2 != 0, __ATOMIC_RELAXED);
            return 0;
        }
        int prep = process_prepare_user(task, arg2, sizeof(int), true);
        if (prep) return prep;
        if (!user_range_writable(arg2, sizeof(int))) return -LINUX_EFAULT;
        int active = __atomic_load_n(&leader->child_subreaper, __ATOMIC_RELAXED);
        __builtin_memcpy((void *)(uintptr_t)arg2, &active, sizeof(active));
        return 0;
    }
    case LINUX_PR_SET_NO_NEW_PRIVS:
        if (arg2 != 1 || arg3 || arg4 || arg5) return -RELIEFOS_EINVAL;
        task->no_new_privs = true;
        return 0;
    case LINUX_PR_GET_NO_NEW_PRIVS:
        if (arg2 || arg3 || arg4 || arg5) return -RELIEFOS_EINVAL;
        return task->no_new_privs;
#ifdef CONFIG_SECCOMP_FILTER
    case LINUX_PR_GET_SECCOMP:
        return seccomp_active(task) ? SECCOMP_MODE_FILTER : SECCOMP_MODE_DISABLED;
    case LINUX_PR_SET_SECCOMP:
        if (arg2 != SECCOMP_MODE_FILTER) return -LINUX_EINVAL;
        return seccomp_syscall(task, SECCOMP_SET_MODE_FILTER, 0, arg3);
#endif
    case LINUX_PR_CAPBSET_READ:
        if (arg2 > CAP_LAST_CAP) return -LINUX_EINVAL;
        return !!(task->cap_bset & (1ULL << arg2));
    case LINUX_PR_CAPBSET_DROP:
        if (!(task->cap_effective & (1ULL << CAP_SETPCAP))) return -LINUX_EPERM;
        if (arg2 > CAP_LAST_CAP) return -LINUX_EINVAL;
        task->cap_bset &= ~(1ULL << arg2);
        return 0;
    case LINUX_PR_GET_SECUREBITS:
        return task->securebits;
    case LINUX_PR_SET_SECUREBITS:
        if ((((task->securebits & SECURE_ALL_LOCKS) >> 1) & (task->securebits ^ arg2)) ||
            (task->securebits & SECURE_ALL_LOCKS & ~arg2) ||
            (arg2 & ~(uint64_t)(SECURE_ALL_BITS | SECURE_ALL_LOCKS)) ||
            !(task->cap_effective & (1ULL << CAP_SETPCAP))) return -LINUX_EPERM;
        task->securebits = (uint32_t)arg2;
        return 0;
    case LINUX_PR_GET_KEEPCAPS:
        return !!(task->securebits & SECBIT_KEEP_CAPS);
    case LINUX_PR_SET_KEEPCAPS:
        if (arg2 > 1) return -LINUX_EINVAL;
        if (task->securebits & SECBIT_KEEP_CAPS_LOCKED) return -LINUX_EPERM;
        if (arg2) task->securebits |= SECBIT_KEEP_CAPS;
        else task->securebits &= ~SECBIT_KEEP_CAPS;
        return 0;
    case LINUX_PR_CAP_AMBIENT:
        if (arg2 == LINUX_PR_CAP_AMBIENT_CLEAR_ALL) {
            if (arg3 || arg4 || arg5) return -LINUX_EINVAL;
            task->cap_ambient = 0;
            return 0;
        }
        if (arg3 > CAP_LAST_CAP || arg4 || arg5) return -LINUX_EINVAL;
        if (arg2 == LINUX_PR_CAP_AMBIENT_IS_SET) return !!(task->cap_ambient & (1ULL << arg3));
        if (arg2 == LINUX_PR_CAP_AMBIENT_LOWER) {
            task->cap_ambient &= ~(1ULL << arg3);
            return 0;
        }
        if (arg2 != LINUX_PR_CAP_AMBIENT_RAISE) return -LINUX_EINVAL;
        if (!(task->cap_permitted & task->cap_inheritable & (1ULL << arg3)) ||
            (task->securebits & SECBIT_NO_CAP_AMBIENT_RAISE)) return -LINUX_EPERM;
        task->cap_ambient |= 1ULL << arg3;
        return 0;
    default:
        return -RELIEFOS_EINVAL;
    }
}

/** @copydoc syscall_process_control */
int64_t syscall_process_control(uint64_t number, uint64_t a0,
                                       uint64_t a1, uint64_t a2, uint64_t a3)
{
    if (number == LINUX_SYS_CAPGET || number == LINUX_SYS_CAPSET) {
        struct task *caller = sched_current_task();
        struct task *task = caller;
        struct __user_cap_header_struct header;
        struct __user_cap_data_struct data[2] = {{0}};
        uint32_t words;
        uint64_t requested;
        if (!caller || !a0) return -LINUX_EFAULT;
        int prep=process_prepare_user(task,a0,sizeof(header),false);if(prep)return prep;
        if (!user_range_ok(a0, sizeof(header))) return -LINUX_EFAULT;
        __builtin_memcpy(&header, (const void *)(uintptr_t)a0, sizeof(header));
        if (header.version == _LINUX_CAPABILITY_VERSION_1) words = 1;
        else if (header.version == _LINUX_CAPABILITY_VERSION_2 ||
                 header.version == _LINUX_CAPABILITY_VERSION_3) words = 2;
        else {
            prep=process_prepare_user(task,a0,sizeof(header.version),true);if(prep)return prep;
            if (!user_range_writable(a0, sizeof(header.version))) return -LINUX_EFAULT;
            header.version = _LINUX_CAPABILITY_VERSION_3;
            __builtin_memcpy((void *)(uintptr_t)a0, &header.version, sizeof(header.version));
            if (number == LINUX_SYS_CAPGET && !a1) return 0;
            return -LINUX_EINVAL;
        }
        if (number == LINUX_SYS_CAPGET) {
            if (!a1) return 0;
            if (header.pid < 0) return -LINUX_EINVAL;
            if (header.pid) {
                task = process_find_pid(caller, (uint32_t)header.pid, true);
                if (!task) return -LINUX_ESRCH;
            }
            prep=process_prepare_user(caller,a1,words*sizeof(data[0]),true);if(prep)return prep;
            if (!user_range_writable(a1, words * sizeof(data[0]))) return -LINUX_EFAULT;
            data[0].effective = (uint32_t)task->cap_effective;
            data[0].permitted = (uint32_t)task->cap_permitted;
            data[0].inheritable = (uint32_t)task->cap_inheritable;
            if (words == 2) {
                data[1].effective = (uint32_t)(task->cap_effective >> 32);
                data[1].permitted = (uint32_t)(task->cap_permitted >> 32);
                data[1].inheritable = (uint32_t)(task->cap_inheritable >> 32);
            }
            __builtin_memcpy((void *)(uintptr_t)a1, data, words * sizeof(data[0]));
            return 0;
        }
        if (header.pid < 0) return -LINUX_EINVAL;
        if (header.pid && process_find_pid(caller, (uint32_t)header.pid, true) != caller)
            return -LINUX_EPERM;
        prep=process_prepare_user(caller,a1,words*sizeof(data[0]),false);if(prep)return prep;
        if (!user_range_ok(a1, words * sizeof(data[0]))) return -LINUX_EFAULT;
        __builtin_memcpy(data, (const void *)(uintptr_t)a1, words * sizeof(data[0]));
        requested = (uint64_t)data[0].permitted | ((uint64_t)data[1].permitted << 32);
        uint64_t effective = (uint64_t)data[0].effective | ((uint64_t)data[1].effective << 32);
        uint64_t inheritable = (uint64_t)data[0].inheritable | ((uint64_t)data[1].inheritable << 32);
        const uint64_t supported = (UINT64_C(1) << (CAP_LAST_CAP + 1)) - 1;
        requested &= supported;
        effective &= supported;
        inheritable &= supported;
        /* Linux applies these subset checks to UID 0 too. CAP_SETPCAP only
         * relaxes the inheritable check; it cannot restore permitted bits. */
        if ((requested & ~task->cap_permitted) || (effective & ~requested) ||
            (inheritable & ~(task->cap_inheritable | task->cap_bset)) ||
            (!(task->cap_effective & (1ULL << CAP_SETPCAP)) &&
             (inheritable & ~(task->cap_inheritable | task->cap_permitted))))
            return -LINUX_EPERM;
        task_credentials_prepare(task, task->euid, task->egid, task->fsuid, task->fsgid, requested);
        task->cap_permitted = requested;
        task->cap_effective = effective;
        task->cap_inheritable = inheritable;
        task->cap_ambient &= requested & inheritable;
        return 0;
    }
    if (number == LINUX_SYS_RSEQ) {
        struct task *task = sched_current_task();
        const uint32_t flags = (uint32_t)a2;
        const uint32_t length = (uint32_t)a1;
        const uint32_t signature = (uint32_t)a3;
        if (!task) return -LINUX_ESRCH;
        if (flags & RSEQ_FLAG_UNREGISTER) {
            if (flags & ~RSEQ_FLAG_UNREGISTER) return -LINUX_EINVAL;
            if (!task->rseq_area || task->rseq_area != a0 || task->rseq_len != length)
                return -LINUX_EINVAL;
            if (task->rseq_sig != signature) return -LINUX_EPERM;
            int prep = process_prepare_user(task, task->rseq_area, sizeof(struct rseq), true);
            if (prep) return prep;
            if (!user_range_writable(task->rseq_area, sizeof(struct rseq)))
                return -LINUX_EFAULT;
            struct rseq *area = (struct rseq *)(uintptr_t)task->rseq_area;
            area->cpu_id_start = 0;
            area->cpu_id = RSEQ_CPU_ID_UNINITIALIZED;
            area->node_id = 0;
            area->mm_cid = 0;
            task->rseq_area = 0;
            task->rseq_len = 0;
            task->rseq_sig = 0;
            return 0;
        }
        if (flags) return -LINUX_EINVAL;
        if (task->rseq_area) {
            if (task->rseq_area != a0 || task->rseq_len != length)
                return -LINUX_EINVAL;
            if (task->rseq_sig != signature) return -LINUX_EPERM;
            return -LINUX_EBUSY;
        }
        if (length < RSEQ_SIZE ||
            (length == RSEQ_SIZE ? (a0 & (RSEQ_SIZE - 1U)) != 0 :
                                   ((a0 & 31U) != 0 || length < sizeof(struct rseq))))
            return -LINUX_EINVAL;
        int prep = process_prepare_user(task, a0, sizeof(struct rseq), true);
        if (prep) return prep;
        if (!user_range_writable(a0, length)) return -LINUX_EFAULT;
        struct rseq *area = (struct rseq *)(uintptr_t)a0;
        task->rseq_area = a0;
        task->rseq_len = length;
        task->rseq_sig = signature;
        /* Publish the CPU that owns the registration.  glibc's
         * sched_getcpu() fast path reads these fields directly instead of
         * issuing getcpu(2), so a hard-coded zero becomes stale as soon as
         * the task is scheduled on another CPU. */
        uint32_t cpu = smp_current_cpu();
        area->cpu_id_start = cpu;
        area->cpu_id = cpu;
        area->node_id = 0;
        area->mm_cid = cpu;
        return 0;
    }
    (void)a3;
    if (number == LINUX_SYS_GETUID) {
        struct task *task = sched_current_task();
        return task ? user_namespace_id_from_kernel_munged(task->user_ns, false, task->uid) : 0;
    }
    if (number == LINUX_SYS_GETEUID) {
        struct task *task = sched_current_task();
        return task ? user_namespace_id_from_kernel_munged(task->user_ns, false, task->euid) : 0;
    }
    if (number == LINUX_SYS_GETGID) {
        struct task *task = sched_current_task();
        return task ? user_namespace_id_from_kernel_munged(task->user_ns, true, task->gid) : 0;
    }
    if (number == LINUX_SYS_GETEGID) {
        struct task *task = sched_current_task();
        return task ? user_namespace_id_from_kernel_munged(task->user_ns, true, task->egid) : 0;
    }
    if (number == LINUX_SYS_SETUID) {
        struct task *task = sched_current_task();
        uint32_t target = user_namespace_id_to_kernel(task ? task->user_ns : NULL, false, (uint32_t)a0);
        if (target == UINT32_MAX) return -RELIEFOS_EINVAL;
        if (!task) return -RELIEFOS_EPERM;
        bool privileged = (task->cap_effective & (1ULL << CAP_SETUID)) != 0;
        if (!privileged && target != task->uid && target != task->suid) return -RELIEFOS_EPERM;
        process_commit_uids(task, privileged ? target : task->uid, target,
                            privileged ? target : task->suid);
        return 0;
    }
    if (number == LINUX_SYS_SETGID) {
        struct task *task = sched_current_task();
        uint32_t target = user_namespace_id_to_kernel(task ? task->user_ns : NULL, true, (uint32_t)a0);
        if (target == UINT32_MAX) return -RELIEFOS_EINVAL;
        if (!task) return -RELIEFOS_EPERM;
        bool privileged = (task->cap_effective & (1ULL << CAP_SETGID)) != 0;
        if (!privileged && target != task->gid && target != task->sgid) return -RELIEFOS_EPERM;
        process_commit_gids(task, privileged ? target : task->gid, target,
                            privileged ? target : task->sgid);
        return 0;
    }
    if (number == LINUX_SYS_GETRESUID || number == LINUX_SYS_GETRESGID) {
        struct task *task = sched_current_task();
        uint32_t values[3];
        if (!task) return -LINUX_ESRCH;
        int prep=process_prepare_user(task,a0,sizeof(uint32_t),true);if(prep)return prep;
        prep=process_prepare_user(task,a1,sizeof(uint32_t),true);if(prep)return prep;
        prep=process_prepare_user(task,a2,sizeof(uint32_t),true);if(prep)return prep;
        if (!user_range_writable(a0, sizeof(uint32_t)) ||
            !user_range_writable(a1, sizeof(uint32_t)) ||
            !user_range_writable(a2, sizeof(uint32_t))) return -RELIEFOS_EFAULT;
        if (number == LINUX_SYS_GETRESUID) {
            values[0] = task->uid;
            values[1] = task->euid;
            values[2] = task->suid;
        } else {
            values[0] = task->gid;
            values[1] = task->egid;
            values[2] = task->sgid;
        }
        for (unsigned i = 0; i < 3; ++i)
            values[i] = user_namespace_id_from_kernel_munged(task->user_ns,
                number == LINUX_SYS_GETRESGID, values[i]);
        __builtin_memcpy((void *)(uintptr_t)a0, &values[0], sizeof(values[0]));
        __builtin_memcpy((void *)(uintptr_t)a1, &values[1], sizeof(values[1]));
        __builtin_memcpy((void *)(uintptr_t)a2, &values[2], sizeof(values[2]));
        return 0;
    }
    if (number == LINUX_SYS_SETREUID || number == LINUX_SYS_SETREGID) {
        struct task *task = sched_current_task();
        uint32_t current_real, current_effective, saved;
        if (!task) return -LINUX_ESRCH;
        bool group = number == LINUX_SYS_SETREGID;
        uint32_t real = user_namespace_id_to_kernel(task->user_ns, group, (uint32_t)a0);
        uint32_t effective = user_namespace_id_to_kernel(task->user_ns, group, (uint32_t)a1);
        if (((uint32_t)a0 != UINT32_MAX && real == UINT32_MAX) ||
            ((uint32_t)a1 != UINT32_MAX && effective == UINT32_MAX)) return -LINUX_EINVAL;
        if (number == LINUX_SYS_SETREUID) {
            current_real = task->uid;
            current_effective = task->euid;
            saved = task->suid;
        } else {
            current_real = task->gid;
            current_effective = task->egid;
            saved = task->sgid;
        }
        bool privileged = (task->cap_effective & (1ULL <<
            (number == LINUX_SYS_SETREUID ? CAP_SETUID : CAP_SETGID))) != 0;
        if (real != UINT32_MAX && real != current_real && real != current_effective &&
            !privileged) return -RELIEFOS_EPERM;
        if (effective != UINT32_MAX && effective != current_real &&
            effective != current_effective && effective != saved &&
            !privileged) return -RELIEFOS_EPERM;
        bool save = real != UINT32_MAX || (effective != UINT32_MAX && effective != current_real);
        if (real != UINT32_MAX) current_real = real;
        if (effective != UINT32_MAX) current_effective = effective;
        if (number == LINUX_SYS_SETREUID) {
            process_commit_uids(task, current_real, current_effective, save ? current_effective : saved);
        } else {
            process_commit_gids(task, current_real, current_effective, save ? current_effective : saved);
        }
        return 0;
    }
    if (number == LINUX_SYS_SETRESUID || number == LINUX_SYS_SETRESGID) {
        struct task *task = sched_current_task();
        uint32_t values[3] = {(uint32_t)a0, (uint32_t)a1, (uint32_t)a2};
        uint32_t current[3];
        if (!task) return -LINUX_ESRCH;
        for (unsigned i = 0; i < 3; ++i) {
            uint32_t requested = values[i];
            values[i] = user_namespace_id_to_kernel(task->user_ns,
                number == LINUX_SYS_SETRESGID, requested);
            if (requested != UINT32_MAX && values[i] == UINT32_MAX) return -LINUX_EINVAL;
        }
        if (number == LINUX_SYS_SETRESUID) {
            current[0] = task->uid; current[1] = task->euid; current[2] = task->suid;
        } else {
            current[0] = task->gid; current[1] = task->egid; current[2] = task->sgid;
        }
        uint32_t fs = number == LINUX_SYS_SETRESUID ? task->fsuid : task->fsgid;
        if ((values[0] == UINT32_MAX || values[0] == current[0]) &&
            (values[1] == UINT32_MAX || (values[1] == current[1] && values[1] == fs)) &&
            (values[2] == UINT32_MAX || values[2] == current[2])) return 0;
        if (!(task->cap_effective & (1ULL <<
                (number == LINUX_SYS_SETRESUID ? CAP_SETUID : CAP_SETGID)))) {
            for (uint32_t i = 0; i < 3; ++i)
                if (values[i] != UINT32_MAX && values[i] != current[0] &&
                    values[i] != current[1] && values[i] != current[2]) return -RELIEFOS_EPERM;
        }
        for (uint32_t i = 0; i < 3; ++i)
            if (values[i] != UINT32_MAX) current[i] = values[i];
        if (number == LINUX_SYS_SETRESUID) {
            process_commit_uids(task, current[0], current[1], current[2]);
        } else {
            process_commit_gids(task, current[0], current[1], current[2]);
        }
        return 0;
    }
    if (number == LINUX_SYS_SETFSUID || number == LINUX_SYS_SETFSGID) {
        struct task *task = sched_current_task();
        uint32_t old;
        if (!task) return -LINUX_ESRCH;
        uint32_t requested = user_namespace_id_to_kernel(task->user_ns,
            number == LINUX_SYS_SETFSGID, (uint32_t)a0);
        if (number == LINUX_SYS_SETFSUID) {
            old = task->fsuid;
            if (requested != UINT32_MAX && ((task->cap_effective & (1ULL << CAP_SETUID)) || requested == task->uid ||
                requested == task->euid || requested == task->suid || requested == old)) {
                task_credentials_prepare(task, task->euid, task->egid, requested,
                                          task->fsgid, task->cap_permitted);
                const uint64_t fs_caps = (1ULL << CAP_CHOWN) | (1ULL << CAP_MKNOD) |
                    (1ULL << CAP_DAC_OVERRIDE) | (1ULL << CAP_DAC_READ_SEARCH) |
                    (1ULL << CAP_FOWNER) | (1ULL << CAP_FSETID) |
                    (1ULL << CAP_MAC_OVERRIDE) | (1ULL << CAP_LINUX_IMMUTABLE);
                if (!(task->securebits & SECBIT_NO_SETUID_FIXUP)) {
                    uint32_t root = user_namespace_id_to_kernel(task->user_ns, false, 0);
                    if (old == root && requested != root) task->cap_effective &= ~fs_caps;
                    if (old != root && requested == root) task->cap_effective |= task->cap_permitted & fs_caps;
                }
                task->fsuid = requested;
            }
        } else {
            old = task->fsgid;
            if (requested != UINT32_MAX && ((task->cap_effective & (1ULL << CAP_SETGID)) || requested == task->gid ||
                requested == task->egid || requested == task->sgid || requested == old)) {
                task_credentials_prepare(task, task->euid, task->egid, task->fsuid,
                                          requested, task->cap_permitted);
                task->fsgid = requested;
            }
        }
        return user_namespace_id_from_kernel_munged(task->user_ns,
            number == LINUX_SYS_SETFSGID, old);
    }
    if (number == LINUX_SYS_SCHED_GET_PRIORITY_MAX ||
        number == LINUX_SYS_SCHED_GET_PRIORITY_MIN) {
        int32_t policy = (int32_t)a0;
        if (policy != SCHED_OTHER && policy != SCHED_FIFO && policy != SCHED_RR &&
            policy != SCHED_BATCH && policy != SCHED_IDLE) return -RELIEFOS_EINVAL;
        if (policy == SCHED_FIFO || policy == SCHED_RR)
            return number == LINUX_SYS_SCHED_GET_PRIORITY_MAX ? 99 : 1;
        return 0;
    }
    if (number == LINUX_SYS_SCHED_GETPARAM || number == LINUX_SYS_SCHED_GETSCHEDULER) {
        struct task *current = sched_current_task();
        struct task *target = process_find_pid(current, (uint32_t)a0, true);
        if (!target || target->state == TASK_EXITED) return -LINUX_ESRCH;
        if (number == LINUX_SYS_SCHED_GETSCHEDULER) return SCHED_OTHER;
        int prep=process_prepare_user(current,a1,sizeof(int32_t),true);if(prep)return prep;
        if (!user_range_writable(a1, sizeof(int32_t))) return -LINUX_EFAULT;
        *(int32_t *)(uintptr_t)a1 = 0;
        return 0;
    }
    if (number == LINUX_SYS_SCHED_SETPARAM || number == LINUX_SYS_SCHED_SETSCHEDULER) {
        struct task *current = sched_current_task();
        uint32_t pid = (uint32_t)a0;
        struct task *target = process_find_pid(current, pid, true);
        uint64_t param_ptr = number == LINUX_SYS_SCHED_SETPARAM ? a1 : a2;
        int32_t policy = number == LINUX_SYS_SCHED_SETSCHEDULER ? (int32_t)a1 : SCHED_OTHER;
        int32_t priority;
        if (!current || !target || target->state == TASK_EXITED) return -LINUX_ESRCH;
        if (policy != SCHED_OTHER) return -RELIEFOS_EINVAL;
        if (current->euid && current != target && current->euid != target->uid &&
            current->euid != target->euid) return -RELIEFOS_EPERM;
        int prep=process_prepare_user(current,param_ptr,sizeof(priority),false);if(prep)return prep;
        if (!user_range_ok(param_ptr, sizeof(priority))) return -RELIEFOS_EFAULT;
        priority = *(const int32_t *)(uintptr_t)param_ptr;
        if (priority != 0) return -RELIEFOS_EINVAL;
        /* ReliefOS currently schedules every task as SCHED_OTHER.  The native
         * Linux contract for this policy is a zero realtime priority. */
        return number == LINUX_SYS_SCHED_SETSCHEDULER ? SCHED_OTHER : 0;
    }
    if (number == LINUX_SYS_SCHED_RR_GET_INTERVAL) {
        struct task *current = sched_current_task();
        struct task *target = process_find_pid(current, (uint32_t)a0, true);
        uint64_t tick_ns = 1000000000ULL / RELIEFNT_TICK_HZ;
        if (!current || !target || target->state == TASK_EXITED) return -LINUX_ESRCH;
        int prep=process_prepare_user(current,a1,sizeof(struct linux_timespec),true);if(prep)return prep;
        if (!user_range_writable(a1, sizeof(struct linux_timespec))) return -RELIEFOS_EFAULT;
        ((struct linux_timespec *)(uintptr_t)a1)->tv_sec = 0;
        ((struct linux_timespec *)(uintptr_t)a1)->tv_nsec = (int64_t)tick_ns;
        return 0;
    }
    if (number == LINUX_SYS_SCHED_GETATTR) {
        struct task *current = sched_current_task();
        struct task *target = process_find_pid(current, (uint32_t)a0, true);
        struct sched_attr attr = {0};
        uint32_t user_size = (uint32_t)a2;
        uint32_t copy_size;
        if (!current || !target || target->state == TASK_EXITED) return -LINUX_ESRCH;
        if (a3 != 0) return -RELIEFOS_EINVAL;
        if (user_size < SCHED_ATTR_SIZE_VER0) return -RELIEFOS_EINVAL;
        if (user_size > 4096U) return -RELIEFOS_E2BIG;
        int prep=process_prepare_user(current,a1,user_size,true);if(prep)return prep;
        if (!user_range_writable(a1, user_size)) return -RELIEFOS_EFAULT;
        attr.size = sizeof(attr);
        attr.sched_policy = SCHED_OTHER;
        attr.sched_nice = target->priority;
        copy_size = user_size < sizeof(attr) ? user_size : sizeof(attr);
        for (uint32_t i = 0; i < copy_size; ++i)
            ((uint8_t *)(uintptr_t)a1)[i] = ((const uint8_t *)&attr)[i];
        /* Linux zero-fills forward-compatible fields when userspace passes a
         * larger buffer. Never expose uninitialized kernel bytes. */
        for (uint32_t i = copy_size; i < user_size; ++i)
            ((uint8_t *)(uintptr_t)a1)[i] = 0;
        return 0;
    }
    if (number == LINUX_SYS_SCHED_SETATTR) {
        struct task *current = sched_current_task();
        struct task *target = process_find_pid(current, (uint32_t)a0, true);
        struct sched_attr attr = {0};
        uint32_t user_size = 0;
        uint32_t copy_size;
        if (!current || !target || target->state == TASK_EXITED) return -LINUX_ESRCH;
        if (a2 != 0) return -RELIEFOS_EINVAL;
        int prep=process_prepare_user(current,a1,SCHED_ATTR_SIZE_VER0,false);if(prep)return prep;
        if (!user_range_ok(a1, SCHED_ATTR_SIZE_VER0)) return -RELIEFOS_EFAULT;
        for (uint32_t i = 0; i < SCHED_ATTR_SIZE_VER0; ++i)
            ((uint8_t *)&attr)[i] = ((const uint8_t *)(uintptr_t)a1)[i];
        user_size = attr.size;
        if (user_size < SCHED_ATTR_SIZE_VER0) return -RELIEFOS_EINVAL;
        if (user_size > 4096U) return -RELIEFOS_E2BIG;
        prep=process_prepare_user(current,a1,user_size,false);if(prep)return prep;
        if (!user_range_ok(a1, user_size)) return -RELIEFOS_EFAULT;
        copy_size = user_size < sizeof(attr) ? user_size : sizeof(attr);
        for (uint32_t i = SCHED_ATTR_SIZE_VER0; i < copy_size; ++i)
            ((uint8_t *)&attr)[i] = ((const uint8_t *)(uintptr_t)a1)[i];
        if (attr.size < SCHED_ATTR_SIZE_VER0 || attr.size > user_size ||
            attr.size > sizeof(attr)) return -RELIEFOS_E2BIG;
        if (attr.sched_policy != SCHED_OTHER || attr.sched_flags != 0 ||
            attr.sched_priority != 0 || attr.sched_runtime != 0 ||
            attr.sched_deadline != 0 || attr.sched_period != 0 ||
            attr.sched_util_min != 0 || attr.sched_util_max != 0) {
            return -RELIEFOS_EINVAL;
        }
        if (!process_same_owner(current, target) &&
            !task_ns_capable(current, NULL, CAP_SYS_NICE))
            return -LINUX_EPERM;
        int rc = sched_task_priority_set(target->pid, attr.sched_nice, current, NULL);
        return rc == -LINUX_EACCES ? -LINUX_EPERM : rc;
    }
    if (number == LINUX_SYS_PERSONALITY) {
        /* ReliefOS implements the native x86-64 Linux personality only.  The
         * all-ones query is distinct from setting an unsupported persona. */
        if ((uint32_t)a0 == UINT32_MAX) return 0;
        return (uint32_t)a0 == 0 ? 0 : -RELIEFOS_EINVAL;
    }
    if (number == LINUX_SYS_PRCTL) {
        return syscall_process_prctl(a0, a1, a2, a3, 0);
    }
    if (number == LINUX_SYS_UNAME) {
        struct utsname info = {0};
        const struct task *task = sched_current_task();
        const struct reliefos_system_info *system = reliefnt_system_info();
        if (a0) { int prep=process_prepare_user(sched_current_task(),a0,sizeof(info),true);if(prep)return prep; }
        if (!a0 || !user_range_writable(a0, sizeof(info))) return -RELIEFOS_EFAULT;
        {
            uint32_t i;
            if (task && task->uname_linux)
                __builtin_memcpy(info.sysname, "Linux", sizeof("Linux"));
            else
                __builtin_memcpy(info.sysname, LINUX_UTS_SYSNAME, sizeof(LINUX_UTS_SYSNAME));
            if (system) {
                for (i = 0; i < sizeof(info.release) - 1u && system->kernel_version[i]; ++i) {
                    info.release[i] = system->kernel_version[i];
                }
                for (i = 0; i < sizeof(info.version) - 1u && system->build_time[i]; ++i) {
                    info.version[i] = system->build_time[i];
                }
            }
            for (i = 0; i < sizeof(info.machine) - 1u && "x86_64"[i]; ++i) {
                info.machine[i] = "x86_64"[i];
            }
            linux_uts_names(info.nodename, info.domainname);
        }
        *(struct utsname *)(uintptr_t)a0 = info;
        return 0;
    }
    if (number == LINUX_SYS_SETHOSTNAME || number == LINUX_SYS_SETDOMAINNAME) {
        struct task *task = sched_current_task();
        char captured[RELIEFOS_UTSNAME_LEN] = {0};
        int32_t length = (int32_t)a1; /* native syscall takes int, not size_t */
        if (!task || !task_ns_capable(task, task->uts_ns ? task->uts_ns->user_ns : NULL,
                                      CAP_SYS_ADMIN)) return -RELIEFOS_EPERM;
        if (length < 0 || length >= (int32_t)RELIEFOS_UTSNAME_LEN) return -RELIEFOS_EINVAL;
        if (length) { int prep=process_prepare_user(task,a0,(uint32_t)length,false);if(prep)return prep; }
        if (length && !user_range_ok(a0, (uint32_t)length)) return -RELIEFOS_EFAULT;
        if (length) __builtin_memcpy(captured, (const void *)(uintptr_t)a0, (uint32_t)length);
        return linux_uts_set(captured, (uint32_t)length, number == LINUX_SYS_SETDOMAINNAME);
    }
    if (number == LINUX_SYS_MEMBARRIER) {
        struct task *task = sched_current_task();
        struct task_address_space_state *mm = task ? sched_task_mm(task) : NULL;
        uint32_t command = (uint32_t)a0;
        uint32_t flags = (uint32_t)a1;
        if (!task || !mm) return -LINUX_ESRCH;
        if (command == MEMBARRIER_CMD_QUERY) {
            if (flags) return -RELIEFOS_EINVAL;
            return RELIEFOS_MEMBARRIER_SUPPORTED;
        }
        if (command == MEMBARRIER_CMD_GET_REGISTRATIONS) {
            if (flags) return -RELIEFOS_EINVAL;
            return (int64_t)mm->membarrier_registrations;
        }
        if (flags || (command & ~RELIEFOS_MEMBARRIER_SUPPORTED) ||
            (command & (command - 1u))) return -RELIEFOS_EINVAL;
        switch (command) {
        case MEMBARRIER_CMD_GLOBAL:
        case MEMBARRIER_CMD_GLOBAL_EXPEDITED:
            smp_membarrier(false);
            return 0;
        case MEMBARRIER_CMD_REGISTER_GLOBAL_EXPEDITED:
            smp_membarrier(false);
            mm->membarrier_registrations |= MEMBARRIER_CMD_REGISTER_GLOBAL_EXPEDITED;
            return 0;
        case MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED:
            smp_membarrier(false);
            mm->membarrier_registrations |= MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED;
            return 0;
        case MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE:
            smp_membarrier(true);
            mm->membarrier_registrations |= MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE;
            return 0;
        case MEMBARRIER_CMD_PRIVATE_EXPEDITED:
            if (!(mm->membarrier_registrations & MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED))
                return -RELIEFOS_EPERM;
            smp_membarrier(false);
            return 0;
        case MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE:
            if (!(mm->membarrier_registrations & MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE))
                return -RELIEFOS_EPERM;
            smp_membarrier(true);
            return 0;
        default:
            return -RELIEFOS_EINVAL;
        }
    }
    if (number == LINUX_SYS_GETTIMEOFDAY) {
        struct linux_timespec value;
        if (a0) { int prep=process_prepare_user(sched_current_task(),a0,16,true);if(prep)return prep; }
        if (a1) { int prep=process_prepare_user(sched_current_task(),a1,8,true);if(prep)return prep; }
        if (a0 && !user_range_writable(a0, 16u)) return -RELIEFOS_EFAULT;
        if (a1 && !user_range_writable(a1, 8u)) return -RELIEFOS_EFAULT;
        int ret = time_clock_get(LINUX_CLOCK_REALTIME, &value);
        if (ret < 0) return ret;
        if (a0) {
            ((int64_t *)(uintptr_t)a0)[0] = value.tv_sec;
            ((int64_t *)(uintptr_t)a0)[1] = value.tv_nsec / 1000;
        }
        if (a1) {
            ((int32_t *)(uintptr_t)a1)[0] = 0;
            ((int32_t *)(uintptr_t)a1)[1] = 0;
        }
        return 0;
    }
    if (number == LINUX_SYS_SETTIMEOFDAY) {
        struct task *task = sched_current_task();
        if (!task || !(task_initial_capabilities(task) & (1ULL << CAP_SYS_TIME))) return -RELIEFOS_EPERM;
        if (a0) { int prep=process_prepare_user(task,a0,16,false);if(prep)return prep; }
        if (!a0 || !user_range_ok(a0, 16u)) return -RELIEFOS_EFAULT;
        int64_t sec = ((const int64_t *)(uintptr_t)a0)[0], usec = ((const int64_t *)(uintptr_t)a0)[1];
        if (sec < 0 || usec < 0 || usec >= 1000000 || time_set_wall_clock_ns((uint64_t)sec, (uint32_t)usec * 1000) < 0) {
            return -RELIEFOS_EINVAL;
        }
        return 0;
    }
    if (number == LINUX_SYS_CLOCK_SETTIME) {
        struct task *task = sched_current_task();
        struct linux_timespec value;
        if (!task || !(task_initial_capabilities(task) & (1ULL << CAP_SYS_TIME))) return -RELIEFOS_EPERM;
        if ((int32_t)a0 != LINUX_CLOCK_REALTIME) return -RELIEFOS_EINVAL;
        if (a1) { int prep=process_prepare_user(task,a1,sizeof(value),false);if(prep)return prep; }
        if (!a1 || !user_range_ok(a1, sizeof(value))) return -RELIEFOS_EFAULT;
        value = *(const struct linux_timespec *)(uintptr_t)a1;
        if (value.tv_nsec < 0 || value.tv_nsec >= 1000000000LL || value.tv_sec < 0)
            return -RELIEFOS_EINVAL;
        return time_set_wall_clock_ns((uint64_t)value.tv_sec, (uint32_t)value.tv_nsec) < 0 ? -RELIEFOS_EINVAL : 0;
    }
    if (number == LINUX_SYS_SCHED_GETAFFINITY || number == LINUX_SYS_SCHED_SETAFFINITY) {
        struct task *current = sched_current_task();
        uint64_t mask = 0;
        uint32_t length = (uint32_t)a1;
        uint32_t pid = (uint32_t)a0;
        uint32_t global_pid = pid ? pid_namespace_translate_pid(current ? current->pid_ns : NULL,
            pid, true) : 0;
        int ret;
        if (!current) return -LINUX_ESRCH;
        if (number == LINUX_SYS_SCHED_GETAFFINITY) {
            /* The kernel supports at most 64 CPUs. Linux requires a whole
             * native unsigned-long buffer, then returns the bytes copied;
             * libc is responsible for clearing any larger userspace tail. */
            if (length < sizeof(mask) || (length & (sizeof(mask) - 1)) || !(length * 8u))
                return -RELIEFOS_EINVAL;
            ret = pid && !global_pid ? -2 : sched_get_task_affinity(global_pid, &mask);
            if (ret < 0) return ret == -2 ? -LINUX_ESRCH : -RELIEFOS_EINVAL;
            int prep=process_prepare_user(current,a2,sizeof(mask),true);if(prep)return prep;
            if (!user_range_writable(a2, sizeof(mask))) return -RELIEFOS_EFAULT;
            *(uint64_t *)(uintptr_t)a2 = mask;
            return sizeof(mask);
        }
        /* Short input masks are zero-extended; oversized inputs only copy
         * the kernel mask. In particular, len=0 need not dereference ptr. */
        uint32_t copied = length < sizeof(mask) ? length : sizeof(mask);
        if (copied) { int prep=process_prepare_user(current,a2,copied,false);if(prep)return prep; }
        if (copied && !user_range_ok(a2, copied)) return -RELIEFOS_EFAULT;
        for (uint32_t i = 0; i < copied; ++i)
            ((uint8_t *)&mask)[i] = ((const uint8_t *)(uintptr_t)a2)[i];
        struct task *target = pid ? sched_find(global_pid) : current;
        if (!target || target->state == TASK_EXITED) return -LINUX_ESRCH;
        if (current->euid && current->euid != target->uid && current->euid != target->euid)
            return -RELIEFOS_EPERM;
        ret = sched_set_task_affinity(global_pid, mask);
        if (ret < 0) return ret == -2 ? -LINUX_ESRCH : -RELIEFOS_EINVAL;
        return 0;
    }
    if (number == LINUX_SYS_CLOCK_GETTIME) {
        struct linux_timespec value;
        int ret = time_clock_get((int32_t)a0, &value);
        if (ret < 0) return ret;
        int prep=process_prepare_user(sched_current_task(),a1,sizeof(value),true);if(prep)return prep;
        if (!user_range_writable(a1, sizeof(value))) return -RELIEFOS_EFAULT;
        *(struct linux_timespec *)(uintptr_t)a1 = value;
        return 0;
    }
    if (number == LINUX_SYS_CLOCK_GETRES) {
        struct linux_timespec resolution;
        int32_t clock_id = (int32_t)a0;
        int ret = time_clock_getres(clock_id, &resolution);
        if (ret < 0) return ret;
        if (!a1) return 0;
        int prep=process_prepare_user(sched_current_task(),a1,sizeof(resolution),true);if(prep)return prep;
        if (!user_range_writable(a1, sizeof(resolution))) return -RELIEFOS_EFAULT;
        *(struct linux_timespec *)(uintptr_t)a1 = resolution;
        return 0;
    }
    if (number == LINUX_SYS_GETTID) {
        struct task *task = sched_current_task();
        return task ? (int64_t)pid_namespace_task_nr(task, task->pid_ns) : 0;
    }
    if (number == LINUX_SYS_SET_ROBUST_LIST) {
        struct task *task = sched_current_task();
        if (!task) return -LINUX_ESRCH;
        if (a1 != sizeof(struct linux_robust_list_head)) return -LINUX_EINVAL;
        task->robust_list = a0;
        return 0;
    }
    if (number == LINUX_SYS_GET_ROBUST_LIST) {
        struct task *caller = sched_current_task();
        struct task *target = process_find_pid(caller, (uint32_t)a0, true);
        if (!target || target->state == TASK_EXITED) return -LINUX_ESRCH;
        if (!caller || (caller->euid && caller->euid != target->uid)) return -LINUX_EPERM;
        int prep=process_prepare_user(caller,a1,8,true);if(prep)return prep;
        prep=process_prepare_user(caller,a2,8,true);if(prep)return prep;
        if (!user_range_writable(a1, 8) || !user_range_writable(a2, 8)) return -LINUX_EFAULT;
        *(uint64_t *)(uintptr_t)a1 = target->robust_list;
        *(uint64_t *)(uintptr_t)a2 = sizeof(struct linux_robust_list_head);
        return 0;
    }
    if (number == LINUX_SYS_SET_TID_ADDRESS) {
        struct task *task = sched_current_task();
        if (!task) return -RELIEFOS_EPERM;
        /* Linux only registers this pointer. Exit performs a fault-tolerant write. */
        task->clear_child_tid = a0;
        return (int64_t)pid_namespace_task_nr(task, task->pid_ns);
    }
    if (number == LINUX_SYS_ARCH_PRCTL) {
        struct task *task = sched_current_task();
        if (!task) return -RELIEFOS_EPERM;
        uint32_t option = (uint32_t)a0;
        if (option == LINUX_ARCH_SET_FS) {
            if (a1 >= RELIEFNT_USER_TLS_LIMIT) return -RELIEFOS_EPERM;
            task->fs_base = a1;
            arch_set_user_fs(a1);
            return 0;
        }
        if (option == LINUX_ARCH_GET_FS) {
            if (!user_range_writable(a1, sizeof(uint64_t))) return -RELIEFOS_EFAULT;
            *(uint64_t *)(uintptr_t)a1 = task->fs_base;
            return 0;
        }
        return -RELIEFOS_EINVAL;
    }
    if (number == LINUX_SYS_REBOOT) {
        struct task *task = sched_current_task();
        if (!task || !(task_initial_capabilities(task) & (1ULL << CAP_SYS_BOOT))) return -RELIEFOS_EPERM;
        /* Linux reboot(int magic1, int magic2, unsigned int cmd, void *arg). */
        uint32_t magic1 = (uint32_t)a0;
        uint32_t magic2 = (uint32_t)a1;
        uint32_t command = (uint32_t)a2;
        if (magic1 != LINUX_REBOOT_MAGIC1 ||
            (magic2 != LINUX_REBOOT_MAGIC2 && magic2 != LINUX_REBOOT_MAGIC2A &&
             magic2 != LINUX_REBOOT_MAGIC2B && magic2 != LINUX_REBOOT_MAGIC2C))
            return -RELIEFOS_EINVAL;
        if (command != RB_AUTOBOOT && command != RB_HALT_SYSTEM &&
            command != RB_POWER_OFF) {
            return -RELIEFOS_EINVAL;
        }
        console_info("[reliefnt] reboot(2) requested by pid=%u command=0x%x\n",
                       task->pid, command);
        if (command == RB_AUTOBOOT) power_reboot();
        power_shutdown();
    }
    if (number == LINUX_SYS_GETPID) {
        struct task *task = sched_current_task();
        return task ? (int64_t)pid_namespace_tgid_nr(task, task->pid_ns) : 0;
    }
    if (number == LINUX_SYS_GETPPID) {
        struct task *task = sched_current_task();
        return task ? (int64_t)pid_namespace_parent_nr(task, task->pid_ns) : 0;
    }
    if (number == LINUX_SYS_GETPGRP) {
        struct task *task = sched_current_task();
        int64_t group = sched_get_process_group(0);
        return group < 0 || !task ? group : pid_namespace_group_nr(task->pid_ns, (uint32_t)group);
    }
    if (number == LINUX_SYS_GETPGID) {
        struct task *caller = sched_current_task();
        int32_t requested = (int32_t)a0;
        if (requested < 0 || !caller) return -LINUX_ESRCH;
        uint32_t target_pid = requested ? pid_namespace_translate_pid(caller->pid_ns,
            (uint32_t)requested, false) : 0;
        if (requested && !target_pid) return -LINUX_ESRCH;
        int64_t group = sched_get_process_group(target_pid);
        return group < 0 ? group : pid_namespace_group_nr(caller->pid_ns, (uint32_t)group);
    }
    if (number == LINUX_SYS_GETSID) {
        struct task *caller = sched_current_task();
        int32_t requested = (int32_t)a0;
        if (requested < 0 || !caller) return -LINUX_ESRCH;
        uint32_t target_pid = requested ? pid_namespace_translate_pid(caller->pid_ns,
            (uint32_t)requested, false) : 0;
        if (requested && !target_pid) return -LINUX_ESRCH;
        int64_t session = sched_get_process_session(target_pid);
        return session < 0 ? session : pid_namespace_group_nr(caller->pid_ns, (uint32_t)session);
    }
    if (number == LINUX_SYS_SETPGID) {
        struct task *caller = sched_current_task();
        if (!caller || (int32_t)a0 < 0 || (int32_t)a1 < 0) return -LINUX_EINVAL;
        uint32_t requested_pid = (uint32_t)a0;
        uint32_t requested_group = (uint32_t)a1;
        uint32_t target_pid = requested_pid ? pid_namespace_translate_pid(caller->pid_ns,
            requested_pid, false) : 0;
        uint32_t target_global_pid = target_pid ? target_pid : sched_task_tgid(caller);
        if (requested_pid && !target_pid) return -LINUX_ESRCH;
        uint32_t global_group = 0;
        if (requested_group) {
            uint32_t target_visible = requested_pid ? requested_pid :
                pid_namespace_tgid_nr(caller, caller->pid_ns);
            global_group = requested_group == target_visible &&
                (target_pid || !requested_pid)
                ? target_global_pid : pid_namespace_group_global(caller->pid_ns, requested_group);
            if (!global_group) return -LINUX_ESRCH;
        }
        return sched_set_process_group(sched_current_pid(), target_pid, global_group);
    }
    if (number == LINUX_SYS_SETSID) {
        int64_t result = sched_create_process_session(sched_current_pid());
        struct task *task = sched_current_task();
        return result > 0 && task ? pid_namespace_group_nr(task->pid_ns, (uint32_t)result) :
            result == -LINUX_EPERM ? result : -LINUX_ESRCH;
    }
    if (number == LINUX_SYS_RT_SIGQUEUEINFO)
        return kernel_signal_queueinfo((int32_t)a0, 0, (int32_t)a1, a2, false);
    if (number == LINUX_SYS_RT_TGSIGQUEUEINFO)
        return kernel_signal_queueinfo((int32_t)a0, (int32_t)a1, (int32_t)a2, a3, true);
    if (number == LINUX_SYS_TKILL || number == LINUX_SYS_TGKILL) {
        int32_t tid = (int32_t)(number == LINUX_SYS_TKILL ? a0 : a1);
        int32_t sig = (int32_t)(number == LINUX_SYS_TKILL ? a1 : a2);
        if (tid <= 0 || sig < 0 || sig >= LINUX_NSIG ||
            (number == LINUX_SYS_TGKILL && (int32_t)a0 <= 0)) return -RELIEFOS_EINVAL;
        struct task *sender = sched_current_task();
        struct task *target = sender ? pid_namespace_find_task(sender->pid_ns,
            (uint32_t)tid, true) : NULL;
        struct task *group = number == LINUX_SYS_TGKILL && sender
            ? pid_namespace_find_task(sender->pid_ns, (uint32_t)a0, false) : target;
        if (!target || target->state == TASK_EXITED ||
            (number == LINUX_SYS_TGKILL && (!group ||
             sched_task_tgid(target) != sched_task_tgid(group))))
            return -LINUX_ESRCH;
        if (!kernel_signal_may_send(sender, target, sig))
            return -RELIEFOS_EPERM;
        struct linux_siginfo info = {.signo = sig, .code = LINUX_SI_TKILL,
            .fields.sender = {.pid = (int32_t)sched_task_tgid(sender),
                .uid = user_namespace_id_from_kernel_munged(target->user_ns, false, sender->uid)}};
        kernel_signal_translate_user_info(sender, target, &info);
        return kernel_signal_queue_task_info(target, sig, &info);
    }
    if (number == LINUX_SYS_KILL) {
        int signal_number = (int)a1;
        struct task *current = sched_current_task();
        int32_t requested_pid = (int32_t)a0;
        struct task *target;
        if (signal_number < 0 || signal_number >= LINUX_NSIG) return -RELIEFOS_EINVAL;
        if (!current) return -LINUX_ESRCH;
        if (requested_pid == -1) return sched_signal_broadcast(current, signal_number);
        if (requested_pid <= 0) {
            uint32_t process_group = requested_pid == 0 ? current->process_group :
                pid_namespace_group_global(current->pid_ns, (uint32_t)(-(int64_t)requested_pid));
            if (requested_pid < 0 && !process_group) return -LINUX_ESRCH;
            int result = sched_signal_process_group(current->pid, process_group,
                                                    signal_number);
            return result >= 0 ? 0 : result;
        }
        target = pid_namespace_find_task(current->pid_ns, (uint32_t)requested_pid, false);
        if (!target || target->kind != TASK_KIND_USER || target->pid != sched_task_tgid(target))
            return -LINUX_ESRCH;
        if (!kernel_signal_may_send(current, target, signal_number)) return -RELIEFOS_EPERM;
        struct linux_siginfo info = {.signo = signal_number, .code = LINUX_SI_USER,
            .fields.sender = {.pid = (int32_t)sched_task_tgid(current),
                .uid = user_namespace_id_from_kernel_munged(target->user_ns, false, current->uid)}};
        kernel_signal_translate_user_info(current, target, &info);
        return sched_signal_user_process_info(target->pid, signal_number, &info);
    }
    if (number == RELIEFOS_SYS_NICE) {
        struct task *task = sched_current_task();
        if (!task) return -LINUX_ESRCH;
        int increment = (int32_t)a0;
        if (increment < -40) increment = -40;
        if (increment > 40) increment = 40;
        int priority;
        int result = sched_task_priority_set(task->pid, task->priority + increment,
                                             task, &priority);
        if (result) return result == -LINUX_EACCES ? -LINUX_EPERM : result;
        return 20 - priority;
    }
    if (number == LINUX_SYS_GETPRIORITY || number == LINUX_SYS_SETPRIORITY)
        return process_priority(sched_current_task(),(int32_t)a0,(uint32_t)a1,(int32_t)a2,
                                number == LINUX_SYS_SETPRIORITY);
    if (number == LINUX_SYS_GETRLIMIT || number == LINUX_SYS_SETRLIMIT || number == LINUX_SYS_PRLIMIT64)
        return process_resource_limit(number, a0, a1, a2, a3);
    return -RELIEFOS_ENOSYS;
}
