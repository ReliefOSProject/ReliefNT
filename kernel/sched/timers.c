#include <linux/spinlock.h>
#include "internal.h"
#include <linux/pid_namespace.h>

#define TIMER_NS_PER_SEC 1000000000ULL
#define TIMER_TICK_NS (TIMER_NS_PER_SEC / RELIEFNT_TICK_HZ)
#define TIMER_CLOCK_TAI 11
#define TIMER_CPU_VIRT 1u

enum timer_notify_mode {
    TIMER_NOTIFY_DEFAULT = -1,
    TIMER_NOTIFY_SIGNAL = 0,
    TIMER_NOTIFY_NONE = 1,
    TIMER_NOTIFY_THREAD = 2,
    TIMER_NOTIFY_THREAD_ID = 4,
};

struct task_posix_timer {
    struct task_posix_timer *next, *active_next, **active_link;
    struct task_struct *owner;
    struct pid *recipient;
    struct pid *cpu_target;
    struct kernel_sigqueue_entry *signal;
    int32_t id, clockid, deadline_clock, notify, signo;
    unsigned cpu_kind;
    bool cpu_process;
    uint64_t expiry_ns, interval_ns;
};

static struct task_posix_timer *active_timers;
static uint64_t active_cpu_itimers;

static uint64_t timeval_ns(struct linux_timeval value);

static uint64_t timeval_ns(struct linux_timeval value)
{
    if ((uint64_t)value.tv_sec > INT64_MAX / 1000000000ULL) return INT64_MAX;
    uint64_t ns = (uint64_t)value.tv_sec * 1000000000ULL;
    uint64_t fraction = (uint64_t)value.tv_usec * 1000;
    return fraction > INT64_MAX - ns ? INT64_MAX : ns + fraction;
}

void sched_itimer_task(struct task_struct *task, const struct linux_itimerval *value, struct linux_itimerval *old)
{
    struct task_struct *leader = sched_find(sched_task_tgid(task));
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    uint64_t remaining = leader->alarm_deadline > scheduler_ticks ? leader->alarm_deadline - scheduler_ticks : 0;
    if (old) {
        old->it_value = (struct linux_timeval){remaining / RELIEFNT_TICK_HZ,
            (remaining % RELIEFNT_TICK_HZ) * (1000000 / RELIEFNT_TICK_HZ)};
        old->it_interval = (struct linux_timeval){leader->alarm_interval_ns / 1000000000,
            (leader->alarm_interval_ns % 1000000000) / 1000};
    }
    if (value) {
        const uint64_t tick_ns = 1000000000ULL / RELIEFNT_TICK_HZ;
        uint64_t ns = timeval_ns(value->it_value);
        uint64_t duration = (ns + tick_ns - 1) / tick_ns;
        const uint64_t maximum = (INT64_MAX + tick_ns - 1) / tick_ns;
        leader->alarm_deadline = !duration ? 0 : duration > maximum - scheduler_ticks
            ? maximum : scheduler_ticks + duration;
        leader->alarm_interval_ns = duration ? timeval_ns(value->it_interval) : 0;
        leader->alarm_last_expiry = leader->alarm_deadline;
        sched_deadline_include(&scheduler_next_alarm_tick, leader->alarm_deadline);
    }
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
}

uint32_t sched_alarm_task(struct task_struct *task, uint32_t seconds)
{
    struct linux_itimerval value = {.it_value.tv_sec = seconds}, old;
    sched_itimer_task(task, &value, &old);
    uint64_t result = (uint64_t)old.it_value.tv_sec;
    uint64_t fraction = (uint64_t)old.it_value.tv_usec;
    /* Native Linux alarm rounds to nearest second, with a minimum of one while armed. */
    if ((!result && fraction) || fraction >= 500000) ++result;
    return (uint32_t)result;
}

void sched_alarm_rearm(struct task_struct *task)
{
    struct task_struct *leader = sched_find(sched_task_tgid(task));
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    if (leader && !leader->alarm_deadline && leader->alarm_interval_ns) {
        const uint64_t tick_ns = 1000000000ULL / RELIEFNT_TICK_HZ;
        uint64_t interval = (leader->alarm_interval_ns + tick_ns - 1) / tick_ns;
        uint64_t expired = leader->alarm_last_expiry;
        uint64_t periods = scheduler_ticks >= expired ? (scheduler_ticks - expired) / interval + 1 : 1;
        leader->alarm_deadline = expired + periods * interval;
        leader->alarm_last_expiry = leader->alarm_deadline;
        sched_deadline_include(&scheduler_next_alarm_tick, leader->alarm_deadline);
    }
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
}

/**
 * @brief Expire due process alarms and remember the next possible deadline.
 * Caller holds scheduler_lock. Lazy cancellation can cause one unnecessary
 * scan; new alarms tighten the hint before publication and cannot expire late.
 * No allocation or user callback occurs; existing signal wake rules apply.
 */
void sched_alarm_expire(void)
{
    if (scheduler_ticks < scheduler_next_alarm_tick) return;
    scheduler_next_alarm_tick = UINT64_MAX;
    const uint64_t bit = 1ULL << 13;
    for (uint32_t i = 0; i < task_count; ++i) {
        struct task_struct *leader = tasks[i];
        if (leader->pid != sched_task_tgid(leader) || !leader->alarm_deadline) continue;
        if (leader->alarm_deadline > scheduler_ticks) {
            sched_deadline_include(&scheduler_next_alarm_tick, leader->alarm_deadline);
            continue;
        }
        leader->alarm_deadline = 0;
        for (uint32_t j = 0; j < task_count; ++j) {
            struct task_struct *live = tasks[j];
            if (sched_task_tgid(live) != leader->pid || live->state == TASK_EXITED) continue;
            if (sched_task_actions(live)[14].handler != 1) {
                __atomic_fetch_or(sched_task_process_pending(live), bit, __ATOMIC_SEQ_CST);
                sched_wake_process_signal(leader->pid, bit);
            }
            break;
        }
    }
}

/** @brief Convert settled process CPU ticks into a bounded nanosecond sample.
 * @param user User ticks. @param system System ticks, or zero for a virtual clock.
 * @return CPU time in nanoseconds, saturating at INT64_MAX.
 */
static uint64_t timer_cpu_ns(uint64_t user, uint64_t system)
{
    uint64_t maximum = INT64_MAX / TIMER_TICK_NS;
    if (system > maximum || user > maximum - system) return INT64_MAX;
    return (user + system) * TIMER_TICK_NS;
}

/** @brief Add two nonnegative timer values without exceeding the native time range.
 * @param start Starting time. @param duration Interval to add.
 * @return Sum, capped at INT64_MAX.
 */
static uint64_t timer_add_ns(uint64_t start, uint64_t duration)
{
    return duration > INT64_MAX - start ? INT64_MAX : start + duration;
}

/** @brief Update an interval deadline and the scheduler's active-timer count.
 * @param timer CPU interval timer held under scheduler_lock.
 * @param expiry Absolute time in its CPU clock, or zero to disarm.
 */
static void cpu_itimer_set_expiry(struct task_cpu_itimer *timer, uint64_t expiry)
{
    if (timer->expiry_ns && !expiry) --active_cpu_itimers;
    if (!timer->expiry_ns && expiry) ++active_cpu_itimers;
    timer->expiry_ns = expiry;
}

/** @brief Convert a nanosecond timer value to the native timeval format.
 * @param ns Nonnegative timer value. @return Seconds and whole microseconds.
 */
static struct linux_timeval timer_timeval(uint64_t ns)
{
    return (struct linux_timeval){ns / TIMER_NS_PER_SEC, (ns % TIMER_NS_PER_SEC) / 1000};
}

/** @copydoc sched_cpu_itimer_task */
void sched_cpu_itimer_task(struct task_struct *task, int32_t which,
                           const struct linux_itimerval *value, struct linux_itimerval *old)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    struct task_struct *leader = sched_find(sched_task_tgid(task));
    struct task_cpu_itimer *timer = &leader->cpu_itimers[which - LINUX_ITIMER_VIRTUAL];
    uint64_t user, system;
    cpu_accounting_task_times_locked(leader, true, &user, &system);
    uint64_t now = timer_cpu_ns(user, which == LINUX_ITIMER_VIRTUAL ? 0 : system);
    if (old) {
        uint64_t left = 0;
        if (timer->expiry_ns) {
            if (timer->expiry_ns < now || (value && timer->expiry_ns == now)) left = TIMER_TICK_NS;
            else left = timer->expiry_ns - now;
        }
        *old = (struct linux_itimerval){.it_value = timer_timeval(left),
                                       .it_interval = timer_timeval(timer->interval_ns)};
    }
    if (value) {
        uint64_t initial = timeval_ns(value->it_value);
        uint64_t expiry = initial ? timer_add_ns(timer_add_ns(now, initial), TIMER_TICK_NS) : 0;
        cpu_itimer_set_expiry(timer, expiry);
        timer->interval_ns = timeval_ns(value->it_interval);
    }
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
}

/** @brief Find an eligible thread to receive a signal sent to the group.
 * @param tgid Process ID. @param bit Signal's bit in the pending mask.
 * @return Live thread under scheduler_lock, or NULL after group exit.
 */
static struct task_struct *timer_process_recipient(uint32_t tgid, uint64_t bit)
{
    struct task_struct *first = NULL;
    for (uint32_t i = 0; i < task_count; ++i) {
        struct task_struct *task = tasks[i];
        if (sched_task_tgid(task) != tgid || task->state == TASK_EXITED) continue;
        if (!first) first = task;
        if ((~task->blocked_signals | task->sigwait_mask) & bit) return task;
    }
    return first;
}

/** @brief Expire one CPU interval and post its non-realtime signal.
 * @param leader Group leader. @param timer CPU interval timer.
 * @param now Settled CPU time. @param sig SIGVTALRM or SIGPROF.
 */
static void cpu_itimer_expire(struct task_struct *leader, struct task_cpu_itimer *timer,
                             uint64_t now, int sig)
{
    if (!timer->expiry_ns || now < timer->expiry_ns) return;
    uint64_t next = 0;
    if (timer->interval_ns && now != INT64_MAX)
        next = timer_add_ns(timer->expiry_ns, timer->interval_ns);
    cpu_itimer_set_expiry(timer, next);
    uint64_t bit = 1ULL << (sig - 1);
    struct task_struct *target = timer_process_recipient(leader->pid, bit);
    if (!target) return;
    if (!((target->blocked_signals | target->sigwait_mask) & bit) &&
        sched_task_actions(target)[sig].handler == 1) return;
    if (!kernel_signal_enqueue(target, true, sig, NULL))
        sched_wake_process_signal(leader->pid, bit);
}

/** @copydoc sched_cpu_itimers_expire */
void sched_cpu_itimers_expire(void)
{
    if (!active_cpu_itimers) return;
    for (uint32_t cpu = 0; cpu < SMP_MAX_CPUS; ++cpu) {
        struct task_struct *running = current_task[cpu];
        if (!running || running->kind != TASK_KIND_USER) continue;
        uint32_t tgid = sched_task_tgid(running);
        bool checked = false;
        for (uint32_t earlier = 0; earlier < cpu; ++earlier) {
            if (current_task[earlier] && sched_task_tgid(current_task[earlier]) == tgid) {
                checked = true;
                break;
            }
        }
        if (checked) continue;
        struct task_struct *leader = sched_find(tgid);
        if (!leader || (!leader->cpu_itimers[0].expiry_ns && !leader->cpu_itimers[1].expiry_ns))
            continue;
        uint64_t user, system;
        cpu_accounting_task_times_cached_locked(leader, true, &user, &system);
        cpu_itimer_expire(leader, &leader->cpu_itimers[0], timer_cpu_ns(user, 0), LINUX_SIGVTALRM);
        cpu_itimer_expire(leader, &leader->cpu_itimers[1], timer_cpu_ns(user, system), LINUX_SIGPROF);
    }
}

/** @copydoc sched_cpu_itimers_exit */
void sched_cpu_itimers_exit(struct task_struct *task)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    struct task_struct *leader = sched_find(sched_task_tgid(task));
    if (leader) {
        cpu_itimer_set_expiry(&leader->cpu_itimers[0], 0);
        cpu_itimer_set_expiry(&leader->cpu_itimers[1], 0);
    }
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
}

/** @brief Convert a nonnegative native time to Linux's saturated duration. */
static uint64_t timer_timespec_ns(struct linux_timespec value)
{
    if (value.tv_sec < 0) return 0;
    if ((uint64_t)value.tv_sec > INT64_MAX / TIMER_NS_PER_SEC) return INT64_MAX;
    uint64_t ns = (uint64_t)value.tv_sec * TIMER_NS_PER_SEC;
    return (uint64_t)value.tv_nsec > INT64_MAX - ns ? INT64_MAX : ns + value.tv_nsec;
}

/** @brief Check native itimerspec values before changing timer state. */
static bool timer_valid_time(struct linux_timespec value)
{
    return value.tv_sec >= 0 && value.tv_nsec >= 0 && (uint64_t)value.tv_nsec < TIMER_NS_PER_SEC;
}

/** @brief Resolve the pinned CPU clock target while its lifetime is serialized.
 * @param timer Timer with a CPU clock. @return Live thread or group leader, or NULL.
 */
static struct task_struct *timer_cpu_task(const struct task_posix_timer *timer)
{
    struct task_struct *task = sched_task_identity_task(timer->cpu_target);
    if (task && (task->state != TASK_EXITED ||
        (timer->cpu_process && thread_group_pending(task->pid, task)))) return task;
    return NULL;
}

/** @brief Sample a timer's clock under scheduler_lock, after settling CPU time.
 * @param timer Timer to sample. @param cpu_task Resolved CPU target for a CPU clock.
 * @return Current time in nanoseconds, limited to the signed time range.
 */
static uint64_t timer_now(const struct task_posix_timer *timer, const struct task_struct *cpu_task)
{
    if (timer->cpu_target) {
        uint64_t user, system;
        cpu_accounting_task_times_cached_locked(cpu_task, timer->cpu_process, &user, &system);
        return timer_cpu_ns(user, timer->cpu_kind == TIMER_CPU_VIRT ? 0 : system);
    }
    struct linux_timespec now = {0};
    time_clock_get(timer->deadline_clock, &now);
    return timer_timespec_ns(now);
}

/** @brief Look up a timer through its thread group's retained leader. */
static struct task_posix_timer **timer_slot(struct task_struct *leader, int32_t id)
{
    struct task_posix_timer **link = &leader->timers;
    while (*link && (*link)->id < id) link = &(*link)->next;
    return link;
}

/** @brief Borrow the identified POSIX timer under scheduler_lock. */
static struct task_posix_timer *task_timer(struct task_struct *task, int32_t id)
{
    struct task_struct *leader = task ? sched_find(sched_task_tgid(task)) : NULL;
    if (!leader || id < 0) return NULL;
    struct task_posix_timer *timer = *timer_slot(leader, id);
    return timer && timer->id == id ? timer : NULL;
}

/** @brief Unlink an armed timer from tick processing without changing its specification. */
static void timer_unlink_active(struct task_posix_timer *timer)
{
    if (!timer->active_link) return;
    *timer->active_link = timer->active_next;
    if (timer->active_next) timer->active_next->active_link = timer->active_link;
    timer->active_link = NULL;
}

/** @brief Schedule the next expiry scan, including checks on stepped clocks. */
static void timer_include_deadline(const struct task_posix_timer *timer, uint64_t now)
{
    uint64_t remaining = timer->expiry_ns > now ? timer->expiry_ns - now : 0;
    uint64_t ticks = (remaining + TIMER_TICK_NS - 1) / TIMER_TICK_NS;
    if (timer->cpu_target || timer->deadline_clock == LINUX_CLOCK_REALTIME ||
        timer->deadline_clock == TIMER_CLOCK_TAI)
        ticks = 1;
    sched_deadline_include(&scheduler_next_posix_timer_tick, scheduler_ticks + (ticks ? ticks : 1));
}

/** @brief Link a notifying armed timer for expiry processing. */
static void timer_activate(struct task_posix_timer *timer, uint64_t now)
{
    if (!timer->expiry_ns || timer->notify == TIMER_NOTIFY_NONE) return;
    timer->active_next = active_timers;
    timer->active_link = &active_timers;
    if (active_timers) active_timers->active_link = &timer->active_next;
    active_timers = timer;
    timer_include_deadline(timer, now);
}

/** @brief Advance past all elapsed periods and return the number of expiries. */
static uint64_t timer_forward(struct task_posix_timer *timer, uint64_t now)
{
    if (!timer->expiry_ns || timer->expiry_ns > now) return 0;
    if (!timer->interval_ns) {
        timer->expiry_ns = 0;
        return 1;
    }
    uint64_t elapsed = now - timer->expiry_ns;
    uint64_t count = elapsed / timer->interval_ns + 1;
    uint64_t left = timer->interval_ns - elapsed % timer->interval_ns;
    timer->expiry_ns = now == INT64_MAX ? 0 : timer_add_ns(now, left);
    return count;
}

/** @brief Create a POSIX timer with a reserved notification charged to RLIMIT_SIGPENDING.
 * @param task Creator. @param clockid Linux clock ID. @param notify Sigevent mode.
 * @param signo Signal number. @param target_pid Namespace-local notification TID.
 * @param value Native sigval. @param timerid Receives the process-local ID.
 * @return Zero or negative errno. Values with notify=-1 use the default sigevent.
 */
int sched_timer_create(struct task_struct *task, int32_t clockid, int32_t notify,
                       int32_t signo, int32_t target_pid, uint64_t value,
                       int32_t *timerid)
{
    bool default_event = notify == TIMER_NOTIFY_DEFAULT;
    if (default_event) notify = TIMER_NOTIFY_SIGNAL;
    if (!task || !timerid || task->state == TASK_EXITED ||
        (notify != TIMER_NOTIFY_SIGNAL && notify != TIMER_NOTIFY_NONE &&
         notify != TIMER_NOTIFY_THREAD && notify != TIMER_NOTIFY_THREAD_ID) ||
        (notify != TIMER_NOTIFY_NONE && (signo <= 0 || signo >= LINUX_NSIG)))
        return -LINUX_EINVAL;
    if (clockid == LINUX_CLOCK_MONOTONIC_RAW || clockid == LINUX_CLOCK_REALTIME_COARSE ||
        clockid == LINUX_CLOCK_MONOTONIC_COARSE) return -LINUX_EOPNOTSUPP;
    bool cpu_clock = clockid < 0 || clockid == LINUX_CLOCK_PROCESS_CPUTIME_ID ||
        clockid == LINUX_CLOCK_THREAD_CPUTIME_ID;
    if (!cpu_clock && clockid != LINUX_CLOCK_REALTIME && clockid != LINUX_CLOCK_MONOTONIC &&
        clockid != LINUX_CLOCK_BOOTTIME && clockid != TIMER_CLOCK_TAI) return -LINUX_EINVAL;

    struct task_struct *owner = sched_find(sched_task_tgid(task));
    if (!owner) return -LINUX_ESRCH;
    struct task_struct *recipient = NULL, *cpu_task = NULL;
    bool cpu_process = false;
    unsigned cpu_kind = 0;
    uint64_t flags;
    if (notify == TIMER_NOTIFY_THREAD_ID) {
        recipient = pid_namespace_find_task(task->pid_ns, (uint32_t)target_pid, true);
        if (!recipient || recipient->state == TASK_EXITED ||
            sched_task_tgid(recipient) != owner->pid) return -LINUX_EINVAL;
    }
    if (cpu_clock) {
        raw_spin_lock_irqsave(&scheduler_lock, flags);
        cpu_task = cpu_clock_task_locked(task, clockid, true, &cpu_process, &cpu_kind);
        raw_spin_unlock_irqrestore(&scheduler_lock, flags);
        if (!cpu_task) return -LINUX_EINVAL;
    }
    struct task_posix_timer *timer = kernel_malloc(sizeof(*timer));
    if (!timer) return -LINUX_EAGAIN;
    *timer = (struct task_posix_timer){
        .owner = owner, .clockid = clockid, .deadline_clock = clockid,
        .notify = notify, .signo = signo, .cpu_kind = cpu_kind, .cpu_process = cpu_process,
    };
    if ((recipient && sched_task_identity_get(recipient, &timer->recipient)) ||
        (cpu_task && sched_task_identity_get(cpu_task, &timer->cpu_target))) goto fail;

    raw_spin_lock_irqsave(&scheduler_lock, flags);
    int32_t id = (int32_t)owner->next_posix_timer_id;
    struct task_posix_timer **link = timer_slot(owner, id);
    while (*link && (*link)->id == id) {
        id = id == INT32_MAX ? 0 : id + 1;
        if ((uint32_t)id == owner->next_posix_timer_id) break;
        link = id ? &(*link)->next : &owner->timers;
    }
    if (!*link || (*link)->id != id) {
        struct linux_siginfo info = {
            .signo = signo, .code = LINUX_SI_TIMER,
            .fields.timer = {.id = id, .value = default_event ? (uint64_t)id : value},
        };
        timer->signal = kernel_signal_timer_reserve(task, &info);
    }
    if (timer->signal) {
        timer->id = id;
        timer->next = *link;
        *link = timer;
        owner->next_posix_timer_id = id == INT32_MAX ? 0 : (uint32_t)id + 1;
        *timerid = id;
    }
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    if (timer->signal) return 0;
fail:
    sched_task_identity_put(timer->recipient);
    sched_task_identity_put(timer->cpu_target);
    kernel_free(timer);
    return -LINUX_EAGAIN;
}

/** @brief Drop one timer and retire its reservation under scheduler_lock. */
static void timer_destroy(struct task_posix_timer *timer, bool discard)
{
    timer_unlink_active(timer);
    kernel_signal_timer_release(timer->signal, discard);
    sched_task_identity_put(timer->recipient);
    sched_task_identity_put(timer->cpu_target);
    kernel_free(timer);
}

/** @brief Delete a process-local timer, preserving a signal already queued by it. */
int sched_timer_delete(struct task_struct *task, int32_t timerid)
{
    struct task_struct *leader = task ? sched_find(sched_task_tgid(task)) : NULL;
    if (!leader || timerid < 0) return -LINUX_EINVAL;
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    struct task_posix_timer **link = timer_slot(leader, timerid);
    struct task_posix_timer *timer = *link;
    int result = -LINUX_EINVAL;
    if (timer && timer->id == timerid) {
        *link = timer->next;
        timer_destroy(timer, false);
        result = 0;
    }
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    return result;
}

/** @copydoc sched_timer_clear */
void sched_timer_clear(struct task_struct *task)
{
    struct task_struct *leader = task ? sched_find(sched_task_tgid(task)) : NULL;
    if (!leader) return;
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    while (leader->timers) {
        struct task_posix_timer *timer = leader->timers;
        leader->timers = timer->next;
        timer_destroy(timer, true);
    }
    leader->next_posix_timer_id = 0;
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
}

/** @brief Return the native interval and remaining time at the sampled clock value. */
static void timer_remaining(struct task_posix_timer *timer, uint64_t now,
                            struct linux_itimerspec *out)
{
    if (timer->notify == TIMER_NOTIFY_NONE) timer_forward(timer, now);
    uint64_t ns = timer->expiry_ns > now ? timer->expiry_ns - now : 0;
    if (!ns && timer->expiry_ns) ns = 1;
    out->it_value = (struct linux_timespec){ns / TIMER_NS_PER_SEC, ns % TIMER_NS_PER_SEC};
    ns = timer->interval_ns;
    out->it_interval = (struct linux_timespec){ns / TIMER_NS_PER_SEC, ns % TIMER_NS_PER_SEC};
}

/** @brief Arm, disarm or replace a timer against its selected clock. */
int sched_timer_settime(struct task_struct *task, int32_t timerid, uint32_t flags,
                        const struct linux_itimerspec *value, struct linux_itimerspec *old)
{
    if (!task || !value || (flags & ~LINUX_TIMER_ABSTIME) ||
        !timer_valid_time(value->it_value) || !timer_valid_time(value->it_interval))
        return -LINUX_EINVAL;
    uint64_t lock_flags;
    raw_spin_lock_irqsave(&scheduler_lock, lock_flags);
    struct task_posix_timer *timer = task_timer(task, timerid);
    if (!timer) {
        raw_spin_unlock_irqrestore(&scheduler_lock, lock_flags);
        return -LINUX_EINVAL;
    }
    struct task_struct *cpu_task = NULL;
    if (timer->cpu_target) {
        cpu_task = timer_cpu_task(timer);
        if (!cpu_task) {
            raw_spin_unlock_irqrestore(&scheduler_lock, lock_flags);
            return -LINUX_ESRCH;
        }
        sched_cpu_accounting_sync_locked();
    }
    if (old) timer_remaining(timer, timer_now(timer, cpu_task), old);
    timer_unlink_active(timer);
    bool absolute = (flags & LINUX_TIMER_ABSTIME) != 0;
    timer->deadline_clock = !absolute && timer->clockid == LINUX_CLOCK_REALTIME
        ? LINUX_CLOCK_MONOTONIC : timer->clockid;
    uint64_t now = timer_now(timer, cpu_task);
    uint64_t initial = timer_timespec_ns(value->it_value);
    if (initial && !absolute) initial = timer_add_ns(now, initial);
    timer->expiry_ns = initial;
    timer->interval_ns = initial ? timer_timespec_ns(value->it_interval) : 0;
    kernel_signal_timer_reset(timer->signal);
    timer_activate(timer, now);
    raw_spin_unlock_irqrestore(&scheduler_lock, lock_flags);
    return 0;
}

/** @brief Read the current interval and remaining time of one POSIX timer. */
int sched_timer_gettime(struct task_struct *task, int32_t timerid, struct linux_itimerspec *value)
{
    uint64_t flags;
    if (!task || !value) return -LINUX_EINVAL;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    struct task_posix_timer *timer = task_timer(task, timerid);
    if (timer) {
        *value = (struct linux_itimerspec){0};
        struct task_struct *cpu_task = timer->cpu_target ? timer_cpu_task(timer) : NULL;
        if (!timer->cpu_target || cpu_task) {
            if (cpu_task) sched_cpu_accounting_sync_locked();
            timer_remaining(timer, timer_now(timer, cpu_task), value);
        }
    }
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    return timer ? 0 : -LINUX_EINVAL;
}

/** @brief Return the overrun count associated with the last delivered signal. */
int sched_timer_getoverrun(struct task_struct *task, int32_t timerid)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    struct task_posix_timer *timer = task_timer(task, timerid);
    int result = timer ? kernel_signal_timer_overrun(timer->signal) : -LINUX_EINVAL;
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    return result;
}

/** @brief Choose a live timer recipient, even after a process leader exits. */
static struct task_struct *timer_recipient(const struct task_posix_timer *timer)
{
    if (timer->recipient) {
        struct task_struct *task = sched_task_identity_task(timer->recipient);
        return task && task->state != TASK_EXITED ? task : NULL;
    }
    return timer_process_recipient(timer->owner->pid, 1ULL << (timer->signo - 1));
}

/** @brief Queue a reserved timer signal and wake its eligible recipient. */
static void timer_notify(struct task_posix_timer *timer, uint64_t periods)
{
    struct task_struct *target = timer_recipient(timer);
    if (!target) return;
    int sig = timer->signo;
    uint64_t bit = 1ULL << (sig - 1);
    uint64_t handler = sched_task_actions(target)[sig].handler;
    if (!((target->blocked_signals | target->sigwait_mask) & bit) &&
        (handler == 1 || (!handler && (kernel_signal_default_ignored(sig) ||
                                      sched_task_tgid(target) == 1)))) return;
    kernel_signal_timer_queue(target, !timer->recipient, timer->signal, periods);
    if (!timer->recipient) {
        sched_wake_process_signal(timer->owner->pid, bit);
    } else if (target->state == TASK_BLOCKED &&
               (((~target->blocked_signals | target->sigwait_mask) & bit) || target->signalfd_waiting) &&
               (!target->vfork_child || kernel_signal_fatal_pending(target))) {
        target->wake_tick = 0;
        sched_task_set_state_locked(target, TASK_READY);
        sched_request_reschedule_all_online();
    }
}

/** @brief Process due timers under scheduler_lock after settling current CPU time. */
void sched_posix_timer_expire(void)
{
    if (scheduler_ticks < scheduler_next_posix_timer_tick) return;
    scheduler_next_posix_timer_tick = UINT64_MAX;
    for (struct task_posix_timer *timer = active_timers, *next; timer; timer = next) {
        next = timer->active_next;
        struct task_struct *cpu_task = timer->cpu_target ? timer_cpu_task(timer) : NULL;
        if (timer->cpu_target && !cpu_task) {
            timer->expiry_ns = timer->interval_ns = 0;
            timer_unlink_active(timer);
            continue;
        }
        uint64_t now = timer_now(timer, cpu_task);
        uint64_t expirations = timer_forward(timer, now);
        if (expirations) timer_notify(timer, expirations);
        if (timer->expiry_ns) timer_include_deadline(timer, now);
        else timer_unlink_active(timer);
    }
}
