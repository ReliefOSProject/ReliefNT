#include <linux/spinlock.h>
#include "internal.h"
#include <asm/apic.h>
#include <reliefnt/cgroup.h>
#include <linux/pid_namespace.h>
#include <reliefnt/proc_stats.h>

static uint64_t cpu_accounting_add(uint64_t value, uint64_t delta);

/**
 * @brief Bounded, always-NUL-terminated copy for task snapshot string fields.
 */
static void snapshot_name(char *dst, size_t dst_len, const char *src);


static uint64_t cpu_accounting_add(uint64_t value, uint64_t delta)
{
    return delta > UINT64_MAX - value ? UINT64_MAX : value + delta;
}

/** @brief Queue a CPU-limit signal in the process's shared pending queue.
 * @param task Live thread used to access the queue under scheduler_lock.
 * @param signal_number SIGXCPU or SIGKILL.
 */
static void cpu_accounting_signal_process(struct task_struct *task, int signal_number)
{
    uint64_t bit = 1ULL << (signal_number - 1);
    if (__atomic_load_n(sched_task_process_pending(task), __ATOMIC_RELAXED) & bit) return;
    if (signal_number != LINUX_SIGKILL &&
        !((task->blocked_signals | task->sigwait_mask) & bit) &&
        sched_task_actions(task)[signal_number].handler == 1) return;
    if (!kernel_signal_enqueue(task, true, signal_number, NULL))
        sched_wake_process_signal(sched_task_tgid(task), bit);
}

/** @brief Enforce process CPU soft/hard limits from accumulated CPU ticks.
 * @param task CPU owner under scheduler_lock. @param delta Elapsed ticks.
 * Caller holds scheduler_lock. Thread tasks share one resource state, so CPU
 * usage across all CPUs and threads contributes to the same limit.
 */
static void cpu_accounting_rlimit(struct task_struct *task, uint64_t delta)
{
    if (task->kind != TASK_KIND_USER || !delta) return;
    struct task_rlimit_state *limits = sched_task_limits(task);
    limits->cpu_ticks = cpu_accounting_add(limits->cpu_ticks, delta);
    if (rt_task(task) && task->state != TASK_EXITED) {
        task->rt.timeout = cpu_accounting_add(task->rt.timeout, delta);
        u64 usec = task->rt.timeout * (1000000ULL / HZ);
        if (usec > limits->rttime.rlim_max) {
            cpu_accounting_signal_process(task, LINUX_SIGKILL);
        } else if (usec > limits->rttime.rlim_cur) {
            cpu_accounting_signal_process(task, LINUX_SIGXCPU);
            u64 raised = cpu_accounting_add(limits->rttime.rlim_cur, 1000000);
            limits->rttime.rlim_cur = raised > limits->rttime.rlim_max ? limits->rttime.rlim_max : raised;
        }
    }
    /* Exiting threads can still own a CPU until the final handoff. */
    if (task->state == TASK_EXITED) return;
    uint64_t seconds = limits->cpu_ticks / RELIEFNT_TICK_HZ;
    if (seconds >= limits->cpu.rlim_max) {
        cpu_accounting_signal_process(task, LINUX_SIGKILL);
    } else if (seconds >= limits->cpu.rlim_cur) {
        cpu_accounting_signal_process(task, LINUX_SIGXCPU);
        ++limits->cpu.rlim_cur;
    }
}

/** @brief Settle elapsed ticks and microseconds to the reserved CPU owner.
 * @param cpu Online CPU index below SMP_MAX_CPUS.
 * @param now Current shared scheduler time in microseconds.
 * Caller holds scheduler_lock. Keeps billing blocked, ready and exited owners
 * until reservation retirement. Crossing a CPU limit can queue a signal. */
static void cpu_accounting_settle_at(uint32_t cpu, uint64_t now)
{
    if (!smp_cpu_online(cpu)) {
        cpu_accounting[cpu].started = false;
        return;
    }
    if (!cpu_accounting[cpu].started) {
        cpu_accounting[cpu].last_tick = scheduler_ticks;
        cpu_accounting[cpu].last_usec = now;
        cpu_accounting[cpu].started = true;
        return;
    }
    uint64_t delta = scheduler_ticks - cpu_accounting[cpu].last_tick;
    uint64_t start = cpu_accounting[cpu].last_usec;
    cpu_accounting[cpu].last_tick = scheduler_ticks;
    cpu_accounting[cpu].last_usec = now;
    struct task_struct *owner = current_task[cpu];
    /* BLOCKED/READY/EXITED can still own the live CPU until its syscall or
     * interrupt handoff retires the reservation. Bill that interval to the
     * owner, not idle time, and settle it before publishing another owner. */
    if (owner && owner->pid && owner->pid == current_pid[cpu] && owner->running_cpu == cpu) {
        cpu_accounting[cpu].busy_ticks = cpu_accounting_add(cpu_accounting[cpu].busy_ticks, delta);
        owner->cpu_ticks = cpu_accounting_add(owner->cpu_ticks, delta);
        cpu_accounting_rlimit(owner, delta);
        if (!cpu_accounting[cpu].dispatching && now > start && cgroup2_account_cpu)
            cgroup2_account_cpu(owner, start, now, cpu_accounting[cpu].kernel_mode);
        if (cpu_accounting[cpu].kernel_mode) {
            cpu_accounting[cpu].system_ticks =
                cpu_accounting_add(cpu_accounting[cpu].system_ticks, delta);
            owner->cpu_system_ticks = cpu_accounting_add(owner->cpu_system_ticks, delta);
        } else {
            cpu_accounting[cpu].user_ticks =
                cpu_accounting_add(cpu_accounting[cpu].user_ticks, delta);
            owner->cpu_user_ticks = cpu_accounting_add(owner->cpu_user_ticks, delta);
        }
    } else {
        cpu_accounting[cpu].idle_ticks = cpu_accounting_add(cpu_accounting[cpu].idle_ticks, delta);
    }
}

/** @copydoc cpu_accounting_settle */
uint64_t cpu_accounting_settle(uint32_t cpu)
{
    uint64_t now = cgroup2_account_cpu || cgroup2_cpu_budget ? fair_now() : 0;
    cpu_accounting_settle_at(cpu, now);
    return now;
}

/** @copydoc sched_cpu_accounting_sync_locked */
void sched_cpu_accounting_sync_locked(void)
{
    uint32_t count = smp_cpu_count();
    if (count > SMP_MAX_CPUS) count = SMP_MAX_CPUS;
    uint64_t now = cgroup2_account_cpu ? fair_now() : 0;
    for (uint32_t cpu = 0; cpu < count; ++cpu) cpu_accounting_settle_at(cpu, now);
}

/** @copydoc cpu_accounting_user_return_locked */
bool cpu_accounting_user_return_locked(uint32_t cpu, uint64_t now)
{
    if (cgroup2_cpu_budget) {
        struct task_struct *task = current_task[cpu];
        uint64_t budget = cgroup2_cpu_budget(task, now, NULL, 0, NULL);
        if (budget != UINT64_MAX) {
            uint32_t cpus = smp_cpu_count();
            if (cpus > SMP_MAX_CPUS) cpus = SMP_MAX_CPUS;
            struct task_struct *running[SMP_MAX_CPUS];
            for (uint32_t i = 0; i < cpus; ++i) {
                cpu_accounting_settle_at(i, now);
                running[i] = smp_cpu_online(i) && (!cpu_accounting[i].dispatching || i == cpu) ?
                    current_task[i] : NULL;
            }
            budget = cgroup2_cpu_budget(task, now, running, cpus, NULL);
            if (!budget) return false;
            if (apic_timer_advance) apic_timer_advance(budget);
        }
    }
    cpu_accounting[cpu].dispatching = false;
    cpu_accounting[cpu].kernel_mode = false;
    return true;
}

/**
 * @brief Return the total number of scheduler ticks since init.
 */
uint64_t sched_tick_count(void)
{
    return scheduler_ticks;
}

/**
 * @brief Read a consistent snapshot of the Linux Q16 load averages.
 * @param loads Output array of three 1/5/15-minute averages; must not be NULL.
 * @return None. The scheduler lock serializes readers with BSP tick sampling.
 */
void sched_load_averages(uint64_t loads[3])
{
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    for (unsigned i = 0; i < 3; ++i) loads[i] = scheduler_loads[i];
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
}

/**
 * @brief Write the accumulated busy and idle tick counters into the caller's outputs.
 */
void sched_cpu_ticks(uint64_t *busy_ticks, uint64_t *idle_ticks)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    sched_cpu_accounting_sync_locked();
    uint64_t busy = 0, idle = 0;
    for (uint32_t cpu = 0; cpu < SMP_MAX_CPUS; ++cpu) {
        busy = cpu_accounting_add(busy, cpu_accounting[cpu].busy_ticks);
        idle = cpu_accounting_add(idle, cpu_accounting[cpu].idle_ticks);
    }
    if (busy_ticks) {
        *busy_ticks = busy;
    }
    if (idle_ticks) {
        *idle_ticks = idle;
    }
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
}

void sched_cpu_ticks_per_cpu(uint64_t *busy_ticks, uint64_t *idle_ticks,
                             uint32_t capacity)
{
    uint64_t flags;
    uint32_t count = capacity < SMP_MAX_CPUS ? capacity : SMP_MAX_CPUS;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    sched_cpu_accounting_sync_locked();
    for (uint32_t i = 0; i < count; ++i) {
        if (busy_ticks) {
            busy_ticks[i] = cpu_accounting[i].busy_ticks;
        }
        if (idle_ticks) {
            idle_ticks[i] = cpu_accounting[i].idle_ticks;
        }
    }
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
}

void sched_cpu_runtime_snapshot(uint64_t *busy_ticks, uint64_t *idle_ticks,
                                uint32_t *current_pids, uint32_t *ready_counts,
                                uint32_t capacity)
{
    uint64_t flags;
    uint32_t count = capacity < SMP_MAX_CPUS ? capacity : SMP_MAX_CPUS;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    sched_cpu_accounting_sync_locked();
    for (uint32_t cpu = 0; cpu < count; ++cpu) {
        if (busy_ticks) {
            busy_ticks[cpu] = cpu_accounting[cpu].busy_ticks;
        }
        if (idle_ticks) {
            idle_ticks[cpu] = cpu_accounting[cpu].idle_ticks;
        }
        if (current_pids) {
            current_pids[cpu] = current_pid[cpu];
        }
        if (ready_counts) {
            uint32_t ready = 0;
            for (uint32_t i = 0; i < task_count; ++i) {
                if (tasks[i]->state == TASK_READY && task_cpu_allowed(tasks[i], cpu)) {
                    ++ready;
                }
            }
            ready_counts[cpu] = ready;
        }
    }
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
}

uint64_t sched_task_cpu_ticks(const struct task_struct *task, bool process)
{
    uint64_t flags, result = 0;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    sched_cpu_accounting_sync_locked();
    if (task && !process) result = task->cpu_ticks;
    else if (task) {
        uint32_t group = sched_task_tgid(task);
        for (uint32_t i = 0; i < task_count; ++i)
            if (sched_task_tgid(tasks[i]) == group)
                result = cpu_accounting_add(result, tasks[i]->cpu_ticks);
    }
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    return result;
}

/**
 * @brief Count tasks by RUNNING/READY/BLOCKED state and report each plus the total count.
 */
void sched_task_counts(uint32_t *out_task_count, uint32_t *running_tasks,
                       uint32_t *ready_tasks, uint32_t *sleeping_tasks)
{
    uint32_t running = 0;
    uint32_t ready = 0;
    uint32_t sleeping = 0;
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    for (uint32_t i = 0; i < task_count; ++i) {
        if (tasks[i]->state == TASK_RUNNING) {
            ++running;
        } else if (tasks[i]->state == TASK_READY) {
            ++ready;
        } else if (tasks[i]->state == TASK_BLOCKED) {
            ++sleeping;
        }
    }
    if (out_task_count) {
        *out_task_count = task_count;
    }
    if (running_tasks) {
        *running_tasks = running;
    }
    if (ready_tasks) {
        *ready_tasks = ready;
    }
    if (sleeping_tasks) {
        *sleeping_tasks = sleeping;
    }
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
}

/**
 * @brief Bounded, always-NUL-terminated copy for task snapshot string fields.
 */
static void snapshot_name(char *dst, size_t dst_len, const char *src)
{
    size_t i = 0;
    if (!dst || dst_len == 0) {
        return;
    }
    if (src) {
        while (i + 1 < dst_len && src[i]) {
            dst[i] = src[i];
            ++i;
        }
    }
    dst[i] = 0;
}

/**
 * @brief Fill out[] with up to capacity task snapshots, storing the tick count via tick.
 */
uint32_t sched_snapshot(struct task_snapshot_info *out, uint32_t capacity, uint64_t *tick)
{
    uint64_t flags;
    uint32_t result;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    sched_cpu_accounting_sync_locked();
    if (tick) {
        *tick = scheduler_ticks;
    }
    if (!out || capacity == 0) {
        result = task_count;
        raw_spin_unlock_irqrestore(&scheduler_lock, flags);
        return result;
    }
    uint32_t n = task_count < capacity ? task_count : capacity;
    for (uint32_t i = 0; i < n; ++i) {
        struct task_snapshot_info *dst = &out[i];
        dst->pid = tasks[i]->pid;
        dst->parent_pid = tasks[i]->parent_pid;
        dst->state = (uint32_t)tasks[i]->state;
        dst->kind = (uint32_t)tasks[i]->kind;
        dst->flags = tasks[i]->flags;
        dst->uid = tasks[i]->uid;
        dst->role = tasks[i]->role;
        dst->session_id = tasks[i]->session_id;
        dst->memory_kib = address_space_user_memory_kib(sched_task_as(tasks[i]));
        dst->cpu_ticks = tasks[i]->cpu_ticks;
        dst->priority = task_nice(tasks[i]);
        dst->pending_signals = tasks[i]->pending_signals;
        dst->wake_tick = tasks[i]->wake_tick;
        dst->entry = tasks[i]->entry;
        dst->cr3 = (*sched_task_as(tasks[i])).cr3;
        dst->affinity_mask = tasks[i]->affinity_mask;
        snapshot_name(dst->name, sizeof(dst->name), tasks[i]->name);
        snapshot_name(dst->username, sizeof(dst->username), tasks[i]->username);
    }
    result = n;
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    return result;
}

/** @brief Snapshot scheduler lifetime counters and live runnable tasks.
 * @param out Required output. Caller owns execution; scheduler lock is short.
 * No allocation, callbacks or references escape the snapshot.
 */
void sched_proc_snapshot(struct sched_proc_stats *out)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    *out = (struct sched_proc_stats){
        .created = proc_created, .switches = proc_switches, .last_pid = proc_last_pid};
    for (uint32_t i = 0; i < task_count; ++i) {
        struct task_struct *t = tasks[i];
        if (!t || !t->pid)
            continue;
        ++out->tasks;
        if (t->state == TASK_RUNNING || t->state == TASK_READY)
            ++out->running;
        /* All current waits are interruptible, so none is Linux D state. */
    }
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
}

/** @brief Settle the local CPU before changing syscall privilege attribution.
 * @param kernel True on entry, false immediately before direct user return.
 * Uses the IRQ-safe scheduler lock to settle usage and check CPU limits.
 */
void sched_account_mode(bool kernel)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    uint32_t cpu = scheduler_cpu_index();
    cpu_accounting_settle(cpu);
    cpu_accounting[cpu].kernel_mode = kernel;
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
}

/** @copydoc sched_account_schedule */
void sched_account_schedule(void)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    uint32_t cpu = scheduler_cpu_index();
    cpu_accounting_settle(cpu);
    cpu_accounting[cpu].kernel_mode = true;
    cpu_accounting[cpu].dispatching = true;
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
}

/** @copydoc sched_account_user_return */
bool sched_account_user_return(void)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    uint32_t cpu = scheduler_cpu_index();
    uint64_t now = cpu_accounting_settle(cpu);
    bool allowed = cpu_accounting_user_return_locked(cpu, now);
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    return allowed;
}
/** @brief Snapshot actual user/system/idle scheduler ticks per CPU.
 * @param user User output. @param system Kernel output. @param idle Idle output.
 * @param capacity Array capacity. IRQ-safe; no retained references.
 */
void sched_cpu_times(uint64_t *user, uint64_t *system, uint64_t *idle, uint32_t capacity)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    sched_cpu_accounting_sync_locked();
    for (uint32_t i = 0; i < capacity && i < SMP_MAX_CPUS; ++i) {
        user[i] = cpu_accounting[i].user_ticks;
        system[i] = cpu_accounting[i].system_ticks;
        idle[i] = cpu_accounting[i].idle_ticks;
    }
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
}
/** @brief Preserve a retired nonleader's CPU time before its slot is recycled.
 * @param task Fully retired task whose counters will be cleared, borrowed.
 * Caller holds scheduler_lock and has checked that its group is quiescent.
 * Transfers and clears CPU counters only while the original leader is still
 * published; no allocation, I/O, locking or ownership transfer occurs.
 */
void cpu_accounting_retire_thread(struct task_struct *task)
{
    if (!task || !task->pid || task->pid == sched_task_tgid(task)) return;
    struct task_struct *leader = sched_find(sched_task_tgid(task));
    if (!leader) return;
    leader->retired_user_ticks =
        cpu_accounting_add(leader->retired_user_ticks, task->cpu_user_ticks);
    leader->retired_system_ticks =
        cpu_accounting_add(leader->retired_system_ticks, task->cpu_system_ticks);
    task->cpu_user_ticks = task->cpu_system_ticks = 0;
}

/** @brief Snapshot thread or group CPU time, including recycled group members.
 * @param task Borrowed published target, or NULL for a zero result.
 * @param process Include all group members and retained CPU time when true.
 * @param user Required kernel output receiving user-mode ticks.
 * @param system Required kernel output receiving kernel-mode ticks.
 * Caller holds scheduler_lock. Settles per-CPU accounting without allocation,
 * additional locking or retaining task references.
 */
void cpu_accounting_task_times_cached_locked(const struct task_struct *task, bool process,
                                             uint64_t *user, uint64_t *system)
{
    *user = *system = 0;
    for (uint32_t i = 0; task && task->pid && i < task_count; ++i) {
        const struct task_struct *t = tasks[i];
        if (t->pid && ((!process && t == task) ||
            (process && sched_task_tgid(t) == sched_task_tgid(task)))) {
            *user = cpu_accounting_add(*user, t->cpu_user_ticks);
            *system = cpu_accounting_add(*system, t->cpu_system_ticks);
            if (process) {
                *user = cpu_accounting_add(*user, t->retired_user_ticks);
                *system = cpu_accounting_add(*system, t->retired_system_ticks);
            }
        }
    }
}

/** @copydoc cpu_accounting_task_times_locked */
void cpu_accounting_task_times_locked(const struct task_struct *task, bool process,
                                      uint64_t *user, uint64_t *system)
{
    sched_cpu_accounting_sync_locked();
    cpu_accounting_task_times_cached_locked(task, process, user, system);
}

/** @brief Snapshot a thread's CPU time or its group's full retained CPU time.
 * @param task Borrowed published target, or NULL for a zero result.
 * @param process Include group members and recycled-thread CPU time when true.
 * @param user Required kernel output receiving user-mode ticks.
 * @param system Required kernel output receiving kernel-mode ticks.
 * Takes the IRQ-safe scheduler lock; callers must not already hold it.
 * No allocation, I/O or ownership transfer occurs.
 */
void sched_task_cpu_times(const struct task_struct *task, bool process, uint64_t *user, uint64_t *system)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    cpu_accounting_task_times_locked(task, process, user, system);
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
}

/** @brief Resolve a Linux CPU clock while the scheduler table is locked.
 * @param caller Calling thread, with its active PID namespace.
 * @param clock Fixed POSIX selector or Linux encoded process/thread selector.
 * @param resolution Select Linux getres target-validation rules.
 * @param process Receives whether to aggregate a thread group.
 * @param kind Receives PROF (0), VIRT (1), or SCHED (2).
 * @return Borrowed published task, or NULL for an invalid clock/target.
 * No references escape scheduler_lock and no userspace memory is accessed.
 */
struct task_struct *cpu_clock_task_locked(struct task_struct *caller, int32_t clock, bool resolution,
                                   bool *process, unsigned *kind)
{
    if (!caller || !caller->pid) return NULL;
    *kind = 2;
    if (clock == LINUX_CLOCK_PROCESS_CPUTIME_ID ||
        clock == LINUX_CLOCK_THREAD_CPUTIME_ID) {
        *process = clock == LINUX_CLOCK_PROCESS_CPUTIME_ID;
        return *process ? sched_find(sched_task_tgid(caller)) : caller;
    }
    if (clock >= 0 || ((uint32_t)clock & 3U) == 3U) return NULL;
    *kind = (uint32_t)clock & 3U;
    *process = !((uint32_t)clock & 4U);
    uint32_t pid = (uint32_t)~clock >> 3;
    if (!pid) return *process ? sched_find(sched_task_tgid(caller)) : caller;
    struct task_struct *target = caller->pid_ns ? pid_namespace_find_task(caller->pid_ns, pid, true) :
        sched_find(pid);
    if (!target || target->kind != TASK_KIND_USER) return NULL;
    if (!*process)
        return sched_task_tgid(target) == sched_task_tgid(caller) ? target : NULL;
    if (target->pid == sched_task_tgid(target)) return target;
    if (!resolution && target == caller) return sched_find(sched_task_tgid(target));
    return NULL;
}

/** @brief Query fixed or Linux encoded CPU clocks under scheduler_lock.
 * @param clock Linux clock ID. @param resolution Query actual tick precision.
 * @param value Kernel output, optional for resolution queries.
 * @return Zero or negative EINVAL, preserving output on failure.
 * No allocation, I/O or ownership transfer occurs. PROF/SCHED report total
 * user+system runtime and VIRT reports user runtime at the real tick precision.
 */
int sched_cpu_clock_get(int32_t clock, bool resolution, struct linux_timespec *value)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    bool process;
    unsigned kind;
    const struct task_struct *task = cpu_clock_task_locked(sched_current_task(), clock, resolution,
                                                    &process, &kind);
    if (!task) {
        raw_spin_unlock_irqrestore(&scheduler_lock, flags);
        return -LINUX_EINVAL;
    }
    if (resolution) {
        if (value) {
            value->tv_sec = 0;
            value->tv_nsec = 1000000000ULL / RELIEFNT_TICK_HZ;
        }
    } else {
        uint64_t user, system;
        cpu_accounting_task_times_locked(task, process, &user, &system);
        uint64_t total = kind == 1 ? user : cpu_accounting_add(user, system);
        value->tv_sec = (int64_t)(total / RELIEFNT_TICK_HZ);
        value->tv_nsec = (int64_t)((total % RELIEFNT_TICK_HZ) *
                                  (1000000000ULL / RELIEFNT_TICK_HZ));
    }
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    return 0;
}
