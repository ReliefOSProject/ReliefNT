/* SPDX-License-Identifier: Apache-2.0 */
#include "../internal.h"
#include <reliefnt/kmsg.h>
#include <reliefnt/swap.h>
#include <reliefnt/user_namespace.h>
#include <linux/capability.h>

/** @brief Dispatch Linux syslog(2) with initial-namespace capability checks.
 * @param action Linux SYSLOG_ACTION_* selector.
 * @param address Destination virtual address for a read operation.
 * @param length Signed byte count, or log level for CONSOLE_LEVEL.
 * @return Byte count, zero, negative errno or an interruptible wait marker.
 */
static int64_t syscall_syslog(int action, uint64_t address, int length)
{
    struct task *task = sched_current_task();
    if ((printk_dmesg_restricted() ||
         (action != SYSLOG_ACTION_READ_ALL && action != SYSLOG_ACTION_SIZE_BUFFER)) &&
        !task_ns_capable(task, NULL, CAP_SYSLOG)) return -LINUX_EPERM;
    if (action < SYSLOG_ACTION_CLOSE || action > SYSLOG_ACTION_SIZE_BUFFER) return -LINUX_EINVAL;

    switch (action) {
    case SYSLOG_ACTION_CLOSE:
    case SYSLOG_ACTION_OPEN:
        return 0;
    case SYSLOG_ACTION_SIZE_BUFFER:
        return PRINTK_BUFFER_SIZE;
    case SYSLOG_ACTION_CONSOLE_OFF:
    case SYSLOG_ACTION_CONSOLE_ON:
    case SYSLOG_ACTION_CONSOLE_LEVEL:
        return printk_console_control((enum syslog_action)action, length);
    case SYSLOG_ACTION_CLEAR:
    case SYSLOG_ACTION_SIZE_UNREAD:
        return printk_syslog((enum syslog_action)action, NULL, 0);
    default:
        break;
    }

    if (!address || length < 0) return -LINUX_EINVAL;
    if (!length) return 0;
    /* A record can add a prefix per newline, but never expand by more than
     * PRINTK_PREFIX_MAX per stored byte plus one prefix per descriptor. */
    size_t capacity = (size_t)length;
    if (capacity > PRINTK_SYSLOG_MAX) capacity = PRINTK_SYSLOG_MAX;
    if (action == SYSLOG_ACTION_READ) {
        if (address < RELIEFNT_USER_BASE || address >= RELIEFNT_USER_TOP ||
            capacity > RELIEFNT_USER_TOP - address) return -LINUX_EFAULT;
        return printk_stream_read_user(task, address, capacity, false);
    }
    int status = swap_prepare_user_range(task, address, capacity, true);
    if (status == SWAP_STORAGE_CONTENDED) return KERNEL_SYSCALL_SWAP_CONTENDED;
    if (status < 0 || !user_range_writable(address, capacity)) return -LINUX_EFAULT;

    return printk_syslog((enum syslog_action)action, (void *)(uintptr_t)address, capacity);
}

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
 */
int64_t syscall_legacy_system(uint64_t number, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)
{
    (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    if (number == LINUX_SYS_GETUID || number == LINUX_SYS_GETGID ||
        number == LINUX_SYS_GETEUID || number == LINUX_SYS_GETEGID ||
        number == LINUX_SYS_SETUID || number == LINUX_SYS_SETGID ||
        number == LINUX_SYS_SETREUID || number == LINUX_SYS_SETREGID ||
        number == LINUX_SYS_SETRESUID || number == LINUX_SYS_GETRESUID ||
        number == LINUX_SYS_SETRESGID || number == LINUX_SYS_GETRESGID ||
        number == LINUX_SYS_SETFSUID || number == LINUX_SYS_SETFSGID ||
        number == LINUX_SYS_CAPGET || number == LINUX_SYS_CAPSET ||
        number == LINUX_SYS_SCHED_GET_PRIORITY_MAX ||
        number == LINUX_SYS_SCHED_GET_PRIORITY_MIN ||
        number == LINUX_SYS_SCHED_GETPARAM ||
        number == LINUX_SYS_SCHED_GETSCHEDULER ||
        number == LINUX_SYS_SCHED_SETPARAM ||
        number == LINUX_SYS_SCHED_SETSCHEDULER ||
        number == LINUX_SYS_SCHED_RR_GET_INTERVAL ||
        number == LINUX_SYS_SCHED_SETATTR || number == LINUX_SYS_SCHED_GETATTR ||
        number == LINUX_SYS_PERSONALITY ||
        number == LINUX_SYS_UNAME || number == LINUX_SYS_SETHOSTNAME ||
        number == LINUX_SYS_SETDOMAINNAME || number == LINUX_SYS_MEMBARRIER ||
        number == LINUX_SYS_RSEQ ||
        number == LINUX_SYS_GETTIMEOFDAY ||
        number == LINUX_SYS_CLOCK_SETTIME ||
        number == LINUX_SYS_SETTIMEOFDAY || number == LINUX_SYS_CLOCK_GETTIME ||
        number == LINUX_SYS_SCHED_SETAFFINITY ||
        number == LINUX_SYS_SCHED_GETAFFINITY || number == LINUX_SYS_REBOOT) {
        return syscall_process_control(number, a0, a1, a2, a3);
    }

    if (number == __NR_adjtimex || number == __NR_clock_adjtime)
        return syscall_adjtimex(number == __NR_adjtimex ? 0 : (int32_t)a0,
                               number == __NR_adjtimex ? a0 : a1);

    if (number == LINUX_SYS_GETRUSAGE) {
        return syscall_getrusage(a0, a1);
    }

    if (number == LINUX_SYS_SYSLOG)
        return syscall_syslog((int32_t)a0, a1, (int32_t)a2);

    if (number == LINUX_SYS_SYSINFO) {
        return syscall_sysinfo(a0);
    }

    if (number == LINUX_SYS_TIMES) {
        return syscall_times(a0);
    }

    if (number == LINUX_SYS_TIME) {
        struct linux_timespec now;
        int ret;
        /* Match the whole seconds published for vDSO time(). */
        ret = time_clock_get(LINUX_CLOCK_REALTIME_COARSE, &now);
        if (ret < 0) return ret;
        if (a0) {
            if (!user_range_writable(a0, sizeof(int64_t))) return -RELIEFOS_EFAULT;
            *(int64_t *)(uintptr_t)a0 = now.tv_sec;
        }
        return now.tv_sec;
    }

    if (number == LINUX_SYS_GETCPU) {
        uint32_t cpu = smp_current_cpu();
        uint32_t node = 0;
        if (a0 && !user_range_writable(a0, sizeof(uint32_t))) return -RELIEFOS_EFAULT;
        if (a1 && !user_range_writable(a1, sizeof(uint32_t))) return -RELIEFOS_EFAULT;
        if (a0) *(uint32_t *)(uintptr_t)a0 = cpu;
        if (a1) *(uint32_t *)(uintptr_t)a1 = node;
        return 0;
    }

    if (number == LINUX_SYS_NANOSLEEP) {
        return syscall_nanosleep(1, 0, a0, a1);
    }

    if (number == LINUX_SYS_ALARM) {
        struct task *task = sched_current_task();
        return task ? (int64_t)sched_alarm_task(task, (uint32_t)a0) : -LINUX_ESRCH;
    }

    if (number == LINUX_SYS_GETITIMER || number == LINUX_SYS_SETITIMER) {
        return syscall_itimer(number == LINUX_SYS_SETITIMER, (int32_t)a0, a1, a2);
    }

    if (number == LINUX_SYS_TIMER_CREATE)
        return syscall_timer_create(a0, a1, a2);

    if (number == LINUX_SYS_TIMER_SETTIME)
        return syscall_timer_settime(a0, a1, a2, a3);

    if (number == LINUX_SYS_TIMER_GETTIME)
        return syscall_timer_gettime(a0, a1);

    if (number == LINUX_SYS_TIMER_GETOVERRUN)
        return syscall_timer_getoverrun(a0);

    if (number == LINUX_SYS_TIMER_DELETE)
        return syscall_timer_delete(a0);

    if (number == LINUX_SYS_RT_SIGTIMEDWAIT)
        return syscall_rt_sigtimedwait(a0, a1, a2, a3);

    if (number == LINUX_SYS_CLOCK_NANOSLEEP) {
        return syscall_nanosleep((int32_t)a0, (uint32_t)a1, a2, a3);
    }

    if (number == LINUX_SYS_GETRANDOM) {
        enum { GRND_NONBLOCK = 1, GRND_RANDOM = 2, GRND_INSECURE = 4 };
        uint32_t flags = (uint32_t)a2;
        const uint32_t valid = GRND_NONBLOCK | GRND_RANDOM | GRND_INSECURE;
        if ((flags & ~valid) || (flags & (GRND_RANDOM | GRND_INSECURE)) ==
                                (GRND_RANDOM | GRND_INSECURE)) return -RELIEFOS_EINVAL;
        if (!(flags & GRND_INSECURE)) {
            int status = kernel_random_wait((flags & GRND_NONBLOCK) != 0);
            if (status) return status;
        }
        uint64_t length = a1 > 0x7ffff000ULL ? 0x7ffff000ULL : a1;
        if (length) {
            int status = swap_prepare_user_range(sched_current_task(), a0, length, true);
            if (status == SWAP_STORAGE_CONTENDED) return KERNEL_SYSCALL_SWAP_CONTENDED;
            if (status < 0 || !user_range_writable(a0, length)) return -RELIEFOS_EFAULT;
        }
        int ret = kernel_random_fill((void *)(uintptr_t)a0, (size_t)length);
        return ret < 0 ? ret : (int64_t)length;
    }

    return -RELIEFOS_ENOSYS;
}
