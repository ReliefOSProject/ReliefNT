#include <reliefnt/syscall_internal.h>
#include <reliefnt/time.h>
#include <reliefnt/usercopy.h>
#include <linux/futex.h>
#include <reliefnt/swap.h>
#include <linux/time.h>
#include <linux/timex.h>
#include <linux/capability.h>
#include <linux/errno.h>
#include <linux/signal.h>

struct linux_kernel_sigevent {
    uint64_t value;
    int32_t signo;
    int32_t notify;
    int32_t notify_thread_id;
    uint8_t padding[44];
};

/** @brief Prepare a bounded time/signal operand at the outer syscall gate.
 * @param task Current task, nullable. @param address User operand.
 * @param size Byte count. @param writing True for output.
 * @param late Preserve an existing late-EFAULT side-effect order.
 * @return Zero, EFAULT for an input, or the private contention marker.
 */
static int time_prepare_user(struct task_struct *task, uint64_t address, uint64_t size,
                             bool writing, bool late)
{
    if (!task) return 0;
    int ret = swap_prepare_user_range(task, address, size, writing);
    if (ret == SWAP_STORAGE_CONTENDED) return KERNEL_SYSCALL_SWAP_CONTENDED;
    return ret < 0 && !late ? -LINUX_EFAULT : 0;
}

/** @brief Copy and apply a native process interval timer request.
 * @param setting True for setitimer. @param which Linux ITIMER selector.
 * @param value User input for setitimer or output for getitimer.
 * @param old_value Optional user output for setitimer.
 * @return Zero, a negative errno, or the prefault retry marker.
 */
int64_t syscall_itimer(bool setting, int32_t which, uint64_t value, uint64_t old_value)
{
    struct linux_itimerval requested = {0}, old;
    if (setting && value) {
        int prep=time_prepare_user(sched_current_task(),value,sizeof(requested),false,false);
        if(prep)return prep;
        if (!user_range_ok(value, sizeof(requested))) return -LINUX_EFAULT;
        requested = *(const struct linux_itimerval *)(uintptr_t)value;
        if (requested.it_value.tv_sec < 0 || requested.it_interval.tv_sec < 0 ||
            (uint64_t)requested.it_value.tv_usec >= 1000000 ||
            (uint64_t)requested.it_interval.tv_usec >= 1000000) return -LINUX_EINVAL;
    }
    if (which < LINUX_ITIMER_REAL || which > LINUX_ITIMER_PROF) return -LINUX_EINVAL;
    struct task_struct *task = sched_current_task();
    if (!task) return -LINUX_ESRCH;
    uint64_t output = setting ? old_value : value;
    if (!setting || output) {
        int prep=time_prepare_user(task,output,sizeof(old),true,true);
        if(prep)return prep;
    }
    if (which == LINUX_ITIMER_REAL) sched_itimer_task(task, setting ? &requested : NULL, &old);
    else sched_cpu_itimer_task(task, which, setting ? &requested : NULL, &old);
    /* Linux commits setitimer before attempting the optional old-value copy. */
    if (!setting || output) {
        if (!user_range_writable(output, sizeof(old))) return -LINUX_EFAULT;
        *(struct linux_itimerval *)(uintptr_t)output = old;
    }
    return 0;
}

/** @brief Sleep until a retained nanosecond deadline in the selected clock.
 * @param clock Linux clock ID. @param flags Zero or TIMER_ABSTIME.
 * @param request Borrowed user timespec. @param remaining Optional user remainder.
 * @return Zero, errno, or the blocked-syscall marker. Task context; no locks held.
 * Raw scheduler ticks determine when to check again. Only the selected clock
 * can complete the sleep. Relative realtime sleeps follow monotonic time.
 */
int64_t syscall_nanosleep(int32_t clock, uint32_t flags, uint64_t request, uint64_t remaining)
{
    struct task_struct *task = sched_current_task();
    if (!task) return -LINUX_ESRCH;
    if (clock == LINUX_CLOCK_MONOTONIC_RAW || clock == LINUX_CLOCK_REALTIME_COARSE ||
        clock == LINUX_CLOCK_MONOTONIC_COARSE) return -LINUX_EOPNOTSUPP;
    if (clock != LINUX_CLOCK_REALTIME && clock != LINUX_CLOCK_MONOTONIC &&
        clock != LINUX_CLOCK_BOOTTIME) return -LINUX_EINVAL;
    if (flags & ~LINUX_TIMER_ABSTIME) return -LINUX_EINVAL;
    bool absolute = flags & LINUX_TIMER_ABSTIME;
    int32_t selected_clock = task->nanosleep_clock;
    uint64_t deadline = task->nanosleep_deadline_ns;
    uint64_t requested_ns = 0;
    if (!deadline) {
        struct linux_timespec value;
        int prep = time_prepare_user(task, request, sizeof(value), false, false);
        if (prep) return prep;
        if (!user_range_ok(request, sizeof(value))) return -LINUX_EFAULT;
        __builtin_memcpy(&value, (const void *)(uintptr_t)request, sizeof(value));
        if (value.tv_sec < 0 || (uint64_t)value.tv_nsec >= RELIEFNT_NSEC_PER_SEC)
            return -LINUX_EINVAL;
        requested_ns = time_timespec_ns(value.tv_sec, value.tv_nsec);
        if (!requested_ns) return 0;
        selected_clock = !absolute && clock == LINUX_CLOCK_REALTIME ?
            LINUX_CLOCK_MONOTONIC : clock;
    }

    struct linux_timespec clock_value;
    int ret = time_clock_get(selected_clock, &clock_value);
    if (ret < 0) {
        task->nanosleep_deadline_ns = task->nanosleep_remaining = 0;
        return ret;
    }
    uint64_t now = time_timespec_ns(clock_value.tv_sec, clock_value.tv_nsec);
    if (!deadline) {
        deadline = absolute ? requested_ns : now + requested_ns;
        if (deadline > INT64_MAX) deadline = INT64_MAX;
        task->nanosleep_clock = selected_clock;
        task->nanosleep_deadline_ns = deadline;
        task->nanosleep_remaining = absolute ? 0 : remaining;
    }
    if (now >= deadline) {
        task->nanosleep_deadline_ns = task->nanosleep_remaining = 0;
        return 0;
    }
    if (!(sched_task_pending(task) & ~task->blocked_signals)) {
        const uint64_t tick_ns = RELIEFNT_NSEC_PER_SEC / RELIEFNT_TICK_HZ;
        uint64_t left = deadline - now;
        uint64_t delay = left / tick_ns + (left % tick_ns != 0);
        /* Reevaluate an absolute realtime sleep after a clock step. */
        if (selected_clock == LINUX_CLOCK_REALTIME) delay = 1;
        sched_sleep_current_until(time_ticks() + delay);
    }
    return KERNEL_SYSCALL_BLOCKED;
}

/** @brief Import a native sigevent and publish one process-local timer ID.
 * @param clockid Linux clock selector. @param sevp Optional 64-byte native sigevent.
 * @param timerid User pointer to the resulting signed 32-bit ID.
 * @return Zero, a negative errno, or the prefault retry marker.
 */
int64_t syscall_timer_create(uint64_t clockid, uint64_t sevp, uint64_t timerid)
{
    struct task_struct *task = sched_current_task();
    struct linux_kernel_sigevent event = {.signo = 14, .notify = -1};
    int32_t id;
    int prep=time_prepare_user(task,timerid,sizeof(id),true,false);
    if(prep)return prep;
    if (!task || !user_range_writable(timerid, sizeof(id))) return -LINUX_EFAULT;
    if (sevp) {
        prep=time_prepare_user(task,sevp,sizeof(event),false,false);
        if(prep)return prep;
        if (!user_range_ok(sevp, sizeof(event))) return -LINUX_EFAULT;
        event = *(const struct linux_kernel_sigevent *)(uintptr_t)sevp;
        if (event.notify < 0) return -LINUX_EINVAL;
    }
    if (event.notify == 1) event.signo = 0;
    int ret = sched_timer_create(task, (int32_t)clockid, event.notify,
                                 event.signo, event.notify_thread_id,
                                 event.value, &id);
    if (ret < 0) return ret;
    *(int32_t *)(uintptr_t)timerid = id;
    return 0;
}

int64_t syscall_timer_delete(uint64_t timerid)
{
    struct task_struct *task = sched_current_task();
    return task ? sched_timer_delete(task, (int32_t)timerid) : -LINUX_ESRCH;
}

int64_t syscall_timer_settime(uint64_t timerid, uint64_t flags, uint64_t value, uint64_t old_value)
{
    struct task_struct *task = sched_current_task();
    struct linux_itimerspec requested, old;
    int prep=time_prepare_user(task,value,sizeof(requested),false,false);
    if(prep)return prep;
    if (!task || !user_range_ok(value, sizeof(requested))) return -LINUX_EFAULT;
    requested = *(const struct linux_itimerspec *)(uintptr_t)value;
    if(old_value) {prep=time_prepare_user(task,old_value,sizeof(old),true,true);if(prep)return prep;}
    int ret = sched_timer_settime(task, (int32_t)timerid, (uint32_t)flags,
                                  &requested, old_value ? &old : NULL);
    if (ret < 0) return ret;
    if (old_value) {
        if (!user_range_writable(old_value, sizeof(old))) return -LINUX_EFAULT;
        *(struct linux_itimerspec *)(uintptr_t)old_value = old;
    }
    return 0;
}

int64_t syscall_timer_gettime(uint64_t timerid, uint64_t value)
{
    struct task_struct *task = sched_current_task();
    struct linux_itimerspec result;
    int prep=time_prepare_user(task,value,sizeof(result),true,false);
    if(prep)return prep;
    if (!task || !user_range_writable(value, sizeof(result))) return -LINUX_EFAULT;
    int ret = sched_timer_gettime(task, (int32_t)timerid, &result);
    if (ret < 0) return ret;
    *(struct linux_itimerspec *)(uintptr_t)value = result;
    return 0;
}

int64_t syscall_timer_getoverrun(uint64_t timerid)
{
    struct task_struct *task = sched_current_task();
    return task ? sched_timer_getoverrun(task, (int32_t)timerid) : -LINUX_ESRCH;
}

int64_t syscall_rt_sigtimedwait(uint64_t mask, uint64_t info, uint64_t timeout,
                                uint64_t sigset_size)
{
    struct task_struct *task = sched_current_task();
    uint64_t requested, ticks = 0;
    bool resuming = task && task->sigwait_active;
    if (sigset_size != sizeof(uint64_t)) return -LINUX_EINVAL;
    if (!task) return -LINUX_EFAULT;
    if (!resuming) {
        int prep=time_prepare_user(task,mask,sizeof(requested),false,false);
        if(prep)return prep;
        if (!user_range_ok(mask, sizeof(requested))) return -LINUX_EFAULT;
        __builtin_memcpy(&requested, (const void *)(uintptr_t)mask, sizeof(requested));
        requested &= ~((1ULL << 8) | (1ULL << 18));
        task->sigwait_mask = task->sigwait_deadline = 0;
        if (timeout) {
            struct linux_timespec value;
            prep=time_prepare_user(task,timeout,sizeof(value),false,false);
            if(prep)return prep;
            if (!user_range_ok(timeout, sizeof(value))) return -LINUX_EFAULT;
            __builtin_memcpy(&value, (const void *)(uintptr_t)timeout, sizeof(value));
            if (value.tv_sec < 0 || value.tv_nsec < 0 || value.tv_nsec >= 1000000000LL)
                return -LINUX_EINVAL;
            /* timespec64_to_ktime saturates at KTIME_MAX on Linux. */
            uint64_t seconds = (uint64_t)value.tv_sec;
            uint64_t ns = seconds > INT64_MAX / 1000000000ULL ? INT64_MAX :
                seconds * 1000000000ULL + (uint64_t)value.tv_nsec;
            if (ns > INT64_MAX) ns = INT64_MAX;
            const uint64_t tick_ns = 1000000000ULL / RELIEFNT_TICK_HZ;
            ticks = ns / tick_ns + (ns % tick_ns != 0);
        }
    } else requested = task->sigwait_mask;
    struct linux_siginfo result;
    if (info && kernel_signal_peek(task, requested)) {
        int prep=time_prepare_user(task,info,48,true,true);
        if(prep)return prep;
        if(info<=UINT64_MAX-sizeof(result)) {
            prep=time_prepare_user(task,info+48,sizeof(result)-48,true,true);
            if(prep)return prep;
        }
    }
    int signal = kernel_signal_dequeue(task, requested, &result);
    if (signal) {
        task->sigwait_deadline = task->sigwait_mask = 0;
        task->sigwait_active = 0;
        if (info) {
            /* Linux copies kernel_siginfo before clearing the expansion.
             * A fault in the latter leaves the first 48 bytes visible. */
            if (!user_range_writable(info, 48)) return -LINUX_EFAULT;
            __builtin_memcpy((void *)(uintptr_t)info, &result, 48);
            if (info > UINT64_MAX - sizeof(result) ||
                !user_range_writable(info + 48, sizeof(result) - 48)) return -LINUX_EFAULT;
            __builtin_memset((void *)(uintptr_t)(info + 48), 0, sizeof(result) - 48);
        }
        return signal;
    }
    if ((!resuming && timeout && !ticks) ||
        (resuming && task->sigwait_deadline && time_ticks() >= task->sigwait_deadline)) {
        task->sigwait_deadline = task->sigwait_mask = 0;
        task->sigwait_active = 0;
        return -LINUX_EAGAIN;
    }
    if (sched_task_pending(task) & ~task->blocked_signals & ~requested) {
        task->sigwait_deadline = task->sigwait_mask = 0;
        task->sigwait_active = 0;
        return -LINUX_EINTR;
    }
    task->sigwait_mask = requested;
    task->sigwait_active = 1;
    if (!resuming && timeout) {
        uint64_t now = time_ticks();
        task->sigwait_deadline = ticks > UINT64_MAX - now ? UINT64_MAX : now + ticks;
    }
    sched_signal_wait_current(task->sigwait_deadline);
    return KERNEL_SYSCALL_BLOCKED;
}

/** @brief Implement native adjtimex/clock_adjtime for the system realtime clock.
 * Adjusting the system clock requires initial user namespace CAP_SYS_TIME.
 */
int64_t syscall_adjtimex(int32_t clock, uint64_t address)
{
    if (clock != LINUX_CLOCK_REALTIME) return -LINUX_EOPNOTSUPP;
    struct linux_timex value;
    struct task_struct *task = sched_current_task();
    int prep=time_prepare_user(task,address,sizeof(value),false,false);
    if(prep)return prep;
    if (!user_range_ok(address, sizeof(value))) return -LINUX_EFAULT;
    __builtin_memcpy(&value, (void *)(uintptr_t)address, sizeof(value));
    prep=time_prepare_user(task,address,sizeof(value),true,true);
    if(prep)return prep;
    int result = time_adjust(&value, task && (task_initial_capabilities(task) & (1ULL << CAP_SYS_TIME)));
    if (result < 0) return result;
    /* Like Linux, mutation precedes the output copy; a late EFAULT does not undo it. */
    if (!user_range_writable(address, sizeof(value))) return -LINUX_EFAULT;
    __builtin_memcpy((void *)(uintptr_t)address, &value, sizeof(value));
    return result;
}
