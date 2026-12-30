/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/syscall.h>
#include <reliefnt/syscall_internal.h>
#include <reliefnt/sched.h>
#include <reliefnt/usercopy.h>
#include <reliefnt/object.h>
#include <reliefnt/heap.h>
#include <reliefnt/pipe.h>
#include <reliefnt/paging.h>
#include <reliefnt/mm.h>
#include <reliefnt/wait.h>
#include <linux/futex.h>
#include <reliefnt/sysv_shm.h>
#include <reliefnt/proc_stats.h>
#include <reliefnt/mount.h>
#include <reliefnt/text_stream.h>
#include <reliefos/fs_abi.h>
#include <linux/errno.h>
#include <linux/stat.h>
#include <linux/statfs.h>
#ifdef CONFIG_SWAP
#include <reliefnt/swap.h>
#endif

int syscall_ipc_owns(uint64_t number)
{
    switch (number) {
    case __NR_shmget:
    case __NR_shmat:
    case __NR_shmdt:
    case __NR_shmctl:
        return 1;
    case LINUX_SYS_MSGGET:
    case LINUX_SYS_SEMGET:
    case LINUX_SYS_SEMOP:
    case LINUX_SYS_SEMCTL:
    case LINUX_SYS_SEMTIMEDOP:
    case LINUX_SYS_MSGSND:
    case LINUX_SYS_MSGRCV:
    case LINUX_SYS_MSGCTL:
    case LINUX_SYS_PIPE:
    case LINUX_SYS_PIPE2:
    case LINUX_SYS_DUP:
    case LINUX_SYS_DUP2:
    case LINUX_SYS_FORK:
    case LINUX_SYS_VFORK:
    case LINUX_SYS_EXECVE:
    case LINUX_SYS_EXIT:
    case LINUX_SYS_WAIT4:
        return 1;
    default:
        return 0;
    }
}

int64_t syscall_ipc_dispatch(uint64_t number, uint64_t a0, uint64_t a1,
                             uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)
{
    if (number == __NR_shmget || number == __NR_shmat ||
        number == __NR_shmdt || number == __NR_shmctl)
        return syscall_sysv_shm(number, a0, a1, a2);
    if (number == LINUX_SYS_PIPE2) return syscall_ipc_pipe2(a0, a1);
    if ((number >= LINUX_SYS_SEMGET && number <= LINUX_SYS_SEMCTL) || number == LINUX_SYS_SEMTIMEDOP)
        return syscall_sysv_sem(number, a0, a1, a2, a3);
    if (number >= LINUX_SYS_MSGGET && number <= LINUX_SYS_MSGCTL)
        return syscall_sysv_msg(number, a0, a1, a2, a3, a4);
    return syscall_dispatch_regs_legacy(number, a0, a1, a2, a3, a4, a5);
}
