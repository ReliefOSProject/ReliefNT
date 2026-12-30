#include "../internal.h"
#include <reliefnt/swap.h>
#include <reliefnt/lock.h>
#include <reliefnt/pidfd.h>
#include <linux/wait.h>

#ifdef CONFIG_SWAP
/** @brief Prepare an output only after a wait result is known to need it.
 * @param address User status or siginfo destination.
 * @param size Size of that fixed result.
 * @return The private contention marker or zero. Permanent failures are left
 * to the original late writable check, after a consuming wait has taken its
 * event. Only the outer execution-writer boundary may perform slot I/O.
 */
static int wait_prepare_output(uint64_t address,uint64_t size)
{
    struct task_struct *task=sched_current_task();
    if(task && kernel_execution_is_outermost() &&
       swap_prepare_user_range(task,address,size,true)==SWAP_STORAGE_CONTENDED)
        return KERNEL_SYSCALL_SWAP_CONTENDED;
    return 0;
}
#endif




/**
 * @brief Dispatch an already-normalised syscall within this ABI category.
 * @param number Linux or ReliefOS syscall number selected by the common dispatcher.
 * @param a0 First native ABI argument; pointers remain subject to the original checks.
 * @param a1 Second native ABI argument.
 * @param a2 Third native ABI argument.
 * @param a3 Fourth native ABI argument.
 * @param a4 Fifth native ABI argument.
 * @param a5 Sixth native ABI argument.
 * @return Original result, negative errno, or internal blocking/retry status.
 * @note The caller retains the kernel execution transaction and descriptor pins.
 * Wait snapshots hold global UIDs through retries. Final waitid copyout maps
 * actual event UIDs into the caller's namespace and preserves no-event zeros.
 */
int64_t syscall_legacy_process(uint64_t number, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)
{
    (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    if (number == LINUX_SYS_PRCTL)
        return syscall_process_prctl(a0, a1, a2, a3, a4);

    if (number == LINUX_SYS_RT_SIGACTION || number == LINUX_SYS_RT_SIGPROCMASK ||
        number == LINUX_SYS_RT_SIGSUSPEND || number == LINUX_SYS_RT_SIGPENDING ||
        number == LINUX_SYS_SIGALTSTACK) {
        return syscall_linux_signal(number, a0, a1, a2, a3, a4);
    }

    if (number == LINUX_SYS_CLOCK_GETRES || number == LINUX_SYS_GETTID ||
        number == LINUX_SYS_SET_TID_ADDRESS || number == LINUX_SYS_ARCH_PRCTL ||
        number == LINUX_SYS_SET_ROBUST_LIST || number == LINUX_SYS_GET_ROBUST_LIST) {
        return syscall_process_control(number, a0, a1, a2, a3);
    }

    if (number == LINUX_SYS_PAUSE) {
        sched_block_current();
        return -RELIEFOS_EINTR;
    }

    if (number == LINUX_SYS_PROCESS_VM_READV || number == LINUX_SYS_PROCESS_VM_WRITEV)
        return syscall_process_vm((int32_t)a0, a1, a2, a3, a4, a5, number == LINUX_SYS_PROCESS_VM_WRITEV);

    if (number == LINUX_SYS_EXIT || number == LINUX_SYS_EXIT_GROUP) {
        struct task_struct *task = sched_current_task();
        if (number == LINUX_SYS_EXIT_GROUP && task) {
            uint32_t tgid = sched_task_tgid(task);
            struct task_struct *leader = sched_find(tgid);
            /* A normal group exit overrides a previously retired leader's
             * private status, for example after a seccomp KILL_THREAD. */
            if (leader) leader->exit_signal = 0;
            sched_exit_group(tgid, a0 & 255);
        }
        userland_process_exit(a0 & 255);
        return 0;
    }

    if(number==LINUX_SYS_EXECVE || number==LINUX_SYS_EXECVEAT) {
        struct task_struct *task=sched_current_task();bool at=number==LINUX_SYS_EXECVEAT;
        uint32_t flags=at ? (uint32_t)a4 : 0;
        if(flags&~(LINUX_AT_EMPTY_PATH|LINUX_AT_SYMLINK_NOFOLLOW))return -RELIEFOS_EINVAL;
        int32_t dirfd=at ? (int32_t)a0 : LINUX_AT_FDCWD;
        struct task_user_text raw={0};struct vfs_lookup_result found={0};
        int rc=task_lookup_user_text(task,at ? a1 : a0,VFS_PATH_MAX,false,&raw);if(rc)return rc;
        rc=resolve_kernel_object_at_flags(task_lookup_namespace(task), task,dirfd,raw.text,
            (flags&LINUX_AT_EMPTY_PATH)!=0,false,flags&LINUX_AT_SYMLINK_NOFOLLOW ? 0 : VFS_LOOKUP_FOLLOW,&found);
        if(!rc && vfs_path_node(&found.path)->type==RELIEFOS_FS_TYPE_SYMLINK)rc=-LINUX_ELOOP;
        char *execfn=NULL;
        if(!rc){execfn=kernel_malloc(VFS_PATH_MAX+32);if(!execfn)rc=-RELIEFOS_ENOMEM;}
        if(!rc) {
            uint32_t position=0;execfn[0]=0;
            if(at && raw.text[0]!='/' && dirfd!=LINUX_AT_FDCWD) {
                path_append_text(execfn,&position,VFS_PATH_MAX+32,"/dev/fd/");
                path_append_u64(execfn,&position,VFS_PATH_MAX+32,(uint32_t)dirfd);
                if(raw.text[0])path_append_char(execfn,&position,VFS_PATH_MAX+32,'/');
                path_append_text(execfn,&position,VFS_PATH_MAX+32,raw.text);
            } else copy_text(execfn,VFS_PATH_MAX+32,raw.text);
            struct exec_params_kernel params;
            /* Successful lookup completed its provider call; release only
             * that completed reservation before preparing user arguments. */
            storage_release_task_io(task->pid);
            rc=copy_exec_params_from_user(at ? a2 : a1,at ? a3 : a2,&params);
            if(!rc) {
                bool inaccessible=at && raw.text[0]!='/' && dirfd!=LINUX_AT_FDCWD &&
                    (task_fd_descriptor_flags(task,dirfd)&RELIEFOS_FD_CLOEXEC);
                rc=exec_resolve_scripts(task,&found.path,execfn,inaccessible,&params);
                if(!rc)rc=userland_exec_current_path(&found.path,execfn,params.argc,params.argv,
                    params.envc,params.envp,params.data,params.data_len);
                free_exec_params(&params);
            }
        }
        kernel_free(execfn);vfs_path_put(&found.path);kernel_free(raw.allocation);return rc;
    }

    if (number == LINUX_SYS_FORK) {
        struct task_struct *task = sched_current_task();
        return sched_fork_current(task ? &task->frame : NULL);
    }

    if (number == LINUX_SYS_VFORK) {
        struct task_struct *task = sched_current_task();
        return sched_vfork_current(task ? &task->frame : NULL);
    }

    if (number == LINUX_SYS_GETPID || number == LINUX_SYS_GETPPID ||
        number == LINUX_SYS_SETPGID || number == LINUX_SYS_GETPGRP ||
        number == LINUX_SYS_SETSID || number == LINUX_SYS_GETPGID || number == LINUX_SYS_GETSID ||
        number == LINUX_SYS_KILL || number == LINUX_SYS_TKILL ||
        number == LINUX_SYS_TGKILL ||
        number == LINUX_SYS_RT_SIGQUEUEINFO || number == LINUX_SYS_RT_TGSIGQUEUEINFO ||
        number == LINUX_SYS_GETPRIORITY || number == LINUX_SYS_SETPRIORITY) {
        return syscall_process_control(number, a0, a1, a2, a3);
    }

    if (number == LINUX_SYS_GETRLIMIT || number == LINUX_SYS_SETRLIMIT || number == LINUX_SYS_PRLIMIT64) {
        return syscall_process_control(number, a0, a1, a2, a3);
    }

    if (number == LINUX_SYS_SCHED_YIELD) {
        sched_yield_current();
        return 0;
    }

    if (number == LINUX_SYS_WAIT4) {
        int32_t requested_pid = (int32_t)a0;
        int status = 0;
        int64_t pid;
        if ((uint32_t)a2 & ~(LINUX_WNOHANG | LINUX_WSTOPPED | LINUX_WCONTINUED |
                             LINUX_WNOTHREAD | LINUX_WALL | LINUX_WCLONE))
            return -RELIEFOS_EINVAL;
        uint32_t options = (uint32_t)a2 | LINUX_WEXITED | SCHED_WAIT_BLOCK;
#ifdef CONFIG_SWAP
        if(a1) {
            /* Observe without consuming so a prerequisite wait leaves the
             * event available. Cleanup readiness is checked by the real wait
             * implementation, including for this non-consuming pass. */
            pid = sched_wait_reap(sched_current_pid(), requested_pid,
                                 options | LINUX_WNOWAIT, &status, NULL);
            if(pid>0) {
                int prep=wait_prepare_output(a1,sizeof(status));
                if(prep)return prep;
                pid = sched_wait_reap(sched_current_pid(), requested_pid, options, &status, NULL);
            }
        } else
#endif
        pid = sched_wait_reap(sched_current_pid(), requested_pid, options,
                              a1 ? &status : NULL, NULL);
        if (pid == KERNEL_SYSCALL_BLOCKED) return pid;
        if (pid == -RELIEFOS_EAGAIN) {
            return options & LINUX_WNOHANG ? 0 : pid;
        }
        if (pid <= 0) {
            return -RELIEFOS_ECHILD;
        }
        if (a1) {
            if (!user_range_writable(a1, sizeof(int))) return -RELIEFOS_EFAULT;
            *(int *)(uintptr_t)a1 = status;
        }
        return pid;
    }

    if (number == LINUX_SYS_WAITID) {
        /* waitid(2) reports the same child state as wait4, but writes a
         * fixed 128-byte siginfo_t and always returns zero on success. */
        uint32_t idtype = (uint32_t)a0;
        uint32_t options = (uint32_t)a3;
        if (idtype == LINUX_P_PIDFD)
            return syscall_pidfd_waitid(sched_current_task(), (int32_t)a1, a2, a4, options);
        int32_t wanted = -1;
        int status = 0;
        int64_t pid;
        if (idtype == LINUX_P_PID) {
            if ((int32_t)a1 <= 0) return -RELIEFOS_EINVAL;
            wanted = (int32_t)a1;
        }
        else if (idtype == LINUX_P_PGID) {
            if ((int32_t)a1 < 0) return -RELIEFOS_EINVAL;
            wanted = (int32_t)a1 ? -(int32_t)a1 : 0;
        } else if (idtype != LINUX_P_ALL) return -RELIEFOS_EINVAL;
        if (!(options & (LINUX_WEXITED | LINUX_WSTOPPED | LINUX_WCONTINUED)) ||
            options & ~(LINUX_WNOHANG | LINUX_WSTOPPED | LINUX_WEXITED | LINUX_WCONTINUED |
                        LINUX_WNOWAIT | LINUX_WNOTHREAD | LINUX_WALL | LINUX_WCLONE)) {
            return -RELIEFOS_EINVAL;
        }
        options |= SCHED_WAIT_BLOCK;
        struct linux_siginfo info = {0};
#ifdef CONFIG_SWAP
        if(a2) {
            pid=sched_wait_reap(sched_current_pid(),wanted,options|LINUX_WNOWAIT,&status,&info);
            if (pid == KERNEL_SYSCALL_BLOCKED) return pid;
            /* waitid also writes a zero siginfo for WNOHANG without an event,
             * and performs its output check before returning ECHILD. */
            if(pid!=-RELIEFOS_EAGAIN || (options&LINUX_WNOHANG)) {
                int prep=wait_prepare_output(a2,sizeof(info));
                if(prep)return prep;
                if(pid>0 && !(options&LINUX_WNOWAIT))
                    pid=sched_wait_reap(sched_current_pid(),wanted,options,&status,&info);
            }
        } else
#endif
        pid = sched_wait_reap(sched_current_pid(), wanted, options, &status, &info);
        if (pid == KERNEL_SYSCALL_BLOCKED) return pid;
        if (pid == -RELIEFOS_EAGAIN) {
            if (!(options & LINUX_WNOHANG)) return pid;
            pid = 0;
            /* Cleanup can have inspected a zombie before reporting that its
             * deferred resources are still pending. That is no event yet. */
            info = (struct linux_siginfo){0};
        } else if (pid <= 0) pid = -RELIEFOS_ECHILD;
        if (a2) {
            if (!user_range_writable(a2, sizeof(info))) return -RELIEFOS_EFAULT;
            if (pid > 0)
                info.fields.child.uid = user_namespace_id_from_kernel_munged(
                    sched_current_task()->user_ns, false, info.fields.child.uid);
            *(struct linux_siginfo *)(uintptr_t)a2 = info;
        }
        return pid < 0 ? pid : 0;
    }

    return -RELIEFOS_ENOSYS;
}
