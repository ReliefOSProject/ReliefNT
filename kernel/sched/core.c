#include <linux/spinlock.h>
#include <linux/nsproxy.h>
#include <reliefnt/export.h>
#include <asm/apic.h>
#include <reliefnt/cgroup.h>
#include <reliefnt/memcg.h>
#include <linux/user_namespace.h>
#include "internal.h"

static void sched_request_reschedule_cpu(uint32_t cpu);

static bool task_frame_valid(const struct task_struct *task, const struct trap_frame *frame);

struct task_struct **tasks;

uint32_t task_count;

static volatile uint32_t sched_resched_pending[SMP_MAX_CPUS];
uint32_t task_capacity;

uint32_t next_pid = 2;
uint64_t proc_created, proc_switches;
uint32_t proc_last_pid;

uint32_t current_pid[SMP_MAX_CPUS];

struct task_struct *current_task[SMP_MAX_CPUS];

uint32_t next_session_id = 1;

uint64_t scheduler_ticks;

uint64_t scheduler_next_wake_tick;
uint64_t scheduler_next_alarm_tick;
uint64_t scheduler_next_posix_timer_tick;

uint64_t scheduler_loads[3];

struct cpu_runtime_accounting cpu_accounting[SMP_MAX_CPUS];

DEFINE_RAW_SPINLOCK(scheduler_lock);

struct eevdf_queue fair_queues[SMP_MAX_CPUS];

struct task_struct *fair_running[SMP_MAX_CPUS];

uint64_t fair_started[SMP_MAX_CPUS];

uint64_t fair_clock;
struct fair_clock_reference fair_reference;
struct fair_arch_clock_reference fair_arch_reference;

uint32_t scheduler_cpu_index(void)
{
    uint32_t cpu = smp_current_cpu();
    return cpu < SMP_MAX_CPUS ? cpu : 0;
}

static void sched_request_reschedule_cpu(uint32_t cpu)
{
    if (cpu < SMP_MAX_CPUS)
        __atomic_store_n(&sched_resched_pending[cpu], 1, __ATOMIC_RELEASE);
}

/** @brief Queue a reschedule for one online CPU, sending at most one IPI.
 * @param cpu Destination below SMP_MAX_CPUS.
 * @param current CPU running the caller, whose return checks its own flag.
 */
static void sched_kick_cpu(uint32_t cpu, uint32_t current)
{
    uint32_t pending = __atomic_exchange_n(&sched_resched_pending[cpu], 1,
                                           __ATOMIC_ACQ_REL);
    if (cpu != current && !pending) smp_send_reschedule(cpu);
}

/** @brief Publish runnable work and interrupt remote CPUs once per pending flag.
 * IRQ/task callers serialize the readiness transition with scheduler_lock or
 * execution ownership. Local returns observe their own flag without an IPI;
 * repeated notifications coalesce until the destination schedules. No wait
 * for remote scheduling and no change to task/frame ownership or fair policy.
 */
void sched_request_reschedule_all_online(void)
{
    uint32_t count = smp_cpu_count();
    uint32_t current = scheduler_cpu_index();
    if (count > SMP_MAX_CPUS) count = SMP_MAX_CPUS;
    for (uint32_t cpu = 0; cpu < count; ++cpu) {
        if (cpu != current && !smp_cpu_online(cpu)) continue;
        sched_kick_cpu(cpu, current);
    }
    if (current >= count) sched_request_reschedule_cpu(current);
}

/** @copydoc sched_request_reschedule_for_wake */
void sched_request_reschedule_for_wake(const struct task_struct *task)
{
    uint32_t owner = task->running_cpu;
    uint32_t cpu = owner == SCHED_CPU_NONE ? task->last_cpu : owner;
    if (task->kind == TASK_KIND_USER && cpu < SMP_MAX_CPUS && smp_cpu_online(cpu) &&
        task_cpu_allowed(task, cpu) &&
        (owner == SCHED_CPU_NONE ? !current_task[cpu] : current_task[cpu] == task)) {
        sched_kick_cpu(cpu, scheduler_cpu_index());
        return;
    }
    if (task->policy == SCHED_BATCH) {
        uint32_t count = smp_cpu_count();
        uint32_t current = scheduler_cpu_index();
        for (cpu = 0; cpu < count && cpu < SMP_MAX_CPUS; ++cpu) {
            if (smp_cpu_online(cpu) && task_cpu_allowed(task, cpu) &&
                (!current_task[cpu] || current_task[cpu] == task))
                sched_kick_cpu(cpu, current);
        }
        return;
    }
    /* Let an eligible idle CPU pick or steal an unreserved user task before
     * asking every busy sibling to run another scheduler round. */
    if (task->kind == TASK_KIND_USER && owner == SCHED_CPU_NONE) {
        uint32_t count = smp_cpu_count();
        uint32_t current = scheduler_cpu_index();
        for (cpu = 0; cpu < count && cpu < SMP_MAX_CPUS; ++cpu) {
            if (current_task[cpu] || !smp_cpu_online(cpu) || !task_cpu_allowed(task, cpu) ||
                __atomic_load_n(&sched_resched_pending[cpu], __ATOMIC_ACQUIRE)) continue;
            sched_kick_cpu(cpu, current);
            return;
        }
        /* A queued wake keeps its fair CPU and lag. Only that queue can
         * run it without first becoming idle and stealing it. */
        cpu = task->fair.cpu;
        if (task->fair.queued && cpu < count && cpu < SMP_MAX_CPUS &&
            smp_cpu_online(cpu) && task_cpu_allowed(task, cpu)) {
            sched_kick_cpu(cpu, current);
            return;
        }
    }
    sched_request_reschedule_all_online();
}

void sched_notify_runnable(void)
{
    sched_request_reschedule_all_online();
}

/** @copydoc sched_notify_cpu_runnable */
void sched_notify_cpu_runnable(uint32_t cpu)
{
    uint32_t current = scheduler_cpu_index();
    if (cpu < SMP_MAX_CPUS && cpu < smp_cpu_count() &&
        (cpu == current || smp_cpu_online(cpu)))
        sched_kick_cpu(cpu, current);
}

bool sched_current_cpu_needs_resched(void)
{
    return __atomic_load_n(&sched_resched_pending[scheduler_cpu_index()],
                           __ATOMIC_ACQUIRE) != 0;
}

uint64_t sched_all_cpu_mask(void)
{
    uint32_t count = smp_cpu_count();
    if (count == 0) {
        count = 1;
    }
    if (count >= 64u) {
        return UINT64_MAX;
    }
    return (1ULL << count) - 1ULL;
}

bool task_cpu_allowed(const struct task_struct *task, uint32_t cpu)
{
    uint64_t mask = task && task->affinity_mask ? task->affinity_mask : sched_all_cpu_mask();
    return cpu < 64u && (mask & (1ULL << cpu)) != 0;
}

uint32_t scheduler_current_pid(void)
{
    return current_pid[scheduler_cpu_index()];
}

static bool task_frame_valid(const struct task_struct *task, const struct trap_frame *frame)
{
    return task && frame && (*sched_task_as(task)).cr3 && task->stack_low && task->stack_top &&
           frame->rip >= RELIEFNT_USER_BASE && frame->rip < RELIEFNT_USER_TOP &&
           frame->rsp >= RELIEFNT_USER_BASE && frame->rsp <= RELIEFNT_USER_TOP &&
           frame->cs == RELIEFNT_USER_CS && frame->ss == RELIEFNT_USER_DS &&
           (frame->rflags & (1ULL << 9));
}

/**
 * @brief Reset the task table, pid/session counters, and tick statistics to their initial state.
 */
void sched_init(void)
{
    raw_spin_lock_init(&scheduler_lock);
    tasks = NULL;
    fair_candidates = NULL;
    task_count = 0;
    task_capacity = 0;
    next_pid = 2;
    proc_created = proc_switches = 0;
    proc_last_pid = 0;
    for (uint32_t i = 0; i < SMP_MAX_CPUS; ++i) {
        current_pid[i] = 0;
        current_task[i] = NULL;
        __atomic_store_n(&sched_resched_pending[i], 0, __ATOMIC_RELAXED);
    }
    next_session_id = 1;
    scheduler_ticks = 0;
    scheduler_next_wake_tick = 0;
    scheduler_next_alarm_tick = 0;
    scheduler_next_posix_timer_tick = 0;
    for (unsigned i = 0; i < 3; ++i) scheduler_loads[i] = 0;
    for (uint32_t i = 0; i < SMP_MAX_CPUS; ++i) {
        init_rt_rq(i);
        fair_queues[i] = (struct eevdf_queue){0};
        fair_active_tasks[i] = 0;
        fair_running[i] = NULL;
        fair_started[i] = 0;
        cpu_accounting[i] = (struct cpu_runtime_accounting){
            .started = smp_cpu_online(i)};
    }
    fair_clock = 0;
    fair_reference = (struct fair_clock_reference){0};
    fair_arch_reference = (struct fair_arch_clock_reference){0};
    console_info("[reliefnt] EEVDF scheduler initialized\n");
}

/**
 * @brief Create the pid-0 kernel idle task and mark it the running task.
 */
void sched_create_idle_task(void)
{
    struct task_struct *task = alloc_task_slot();
    if (!task) {
        return;
    }
    task_zero(task);
    /* PID 0 owns init_nsproxy's static initial reference. */
    task->nsproxy = &init_nsproxy;
    task->pid = 0;
    task->parent_pid = 0;
    task->process_group = 0;
    task->process_session = 0;
    task_copy_name(task, "idle");
    task->entry = 0;
    task->stack_top = 0;
    task->stack_low = 0;
    task->wake_tick = 0;
    task->exit_code = 0;
    task->image = NULL;
    task->image_len = 0;
    for (size_t i = 0; i < sizeof((*sched_task_as(task))); ++i) {
        ((uint8_t *)sched_task_as(task))[i] = 0;
    }
    for (size_t i = 0; i < sizeof(task->frame); ++i) {
        ((uint8_t *)&task->frame)[i] = 0;
    }
    task->state = TASK_RUNNING;
    task->kind = TASK_KIND_KERNEL;
    task->flags = 0;
    task_clear_identity(task);
    task_copy_cwd(task, "/");
}

/**
 * @brief Make pid the running task and demote every other RUNNING task back to READY.
 */
void sched_set_running(uint32_t pid)
{
    uint64_t flags;
    uint32_t cpu = scheduler_cpu_index();
    bool made_ready = false;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    struct task_struct *selected = NULL;
    for (uint32_t i = 0; i < task_count; ++i) {
        if (tasks[i]->pid == pid) {
            selected = tasks[i];
            break;
        }
    }
    if (!selected || selected->kind != TASK_KIND_USER ||
        (selected->running_cpu != SCHED_CPU_NONE && selected->running_cpu != cpu) ||
        (cgroup2_task_freezing && cgroup2_task_freezing(selected)) ||
        selected->state == TASK_EXITED || selected->ptrace_exit_pending ||
        !(*sched_task_as(selected)).cr3 ||
        !selected->frame.rip || (selected->frame.cs & 3ULL) != 3ULL ||
        (selected->frame.ss & 3ULL) != 3ULL ||
        !(selected->frame.rflags & (1ULL << 9))) {
        raw_spin_unlock_irqrestore(&scheduler_lock, flags);
        return;
    }
    fair_stop_cpu(cpu);
    cpu_accounting_settle(cpu);
    if (current_pid[cpu] != pid)
        ++proc_switches;
    if (cgroup2_task_cpu_switch) cgroup2_task_cpu_switch(current_task[cpu], selected);
    current_pid[cpu] = pid;
    current_task[cpu] = selected;
    for (uint32_t i = 0; i < task_count; ++i) {
        if (tasks[i] == selected) {
            sched_task_set_state_locked(selected, TASK_RUNNING);
            tasks[i]->running_cpu = cpu;
            tasks[i]->last_cpu = cpu;
        } else if (tasks[i]->state == TASK_RUNNING && tasks[i]->running_cpu == cpu) {
            /* Already in the fair candidate bitmap while RUNNING. */
            tasks[i]->state = TASK_READY;
            tasks[i]->running_cpu = SCHED_CPU_NONE;
            made_ready = true;
        }
    }
    if (selected->fair.queued && selected->fair.cpu != cpu)
        sched_fair_detach(selected);
    fair_sync(NULL);
    fair_running[cpu] = selected;
    fair_started[cpu] = fair_now();
    if (made_ready) sched_request_reschedule_all_online();
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    if (cgroup2_kick) cgroup2_kick();
}

/** @brief Account a tick and queue expirations; signal actions run on return to user mode. */
void sched_on_tick(void)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    /* Each CPU owns its reschedule request; another CPU's scheduler round must
     * not consume this tick's preemption decision. */
    sched_request_reschedule_cpu(scheduler_cpu_index());
    ++scheduler_ticks;
    if (scheduler_ticks % (5 * RELIEFNT_TICK_HZ) == 0) {
        uint32_t active = 0;
        /* TASK_BLOCKED represents interruptible waits (including vfork), not
         * Linux D-state I/O waits. Do not count sleepers or the pid-0 idle task. */
        for (uint32_t i = 0; i < task_count; ++i)
            if (tasks[i]->pid && (tasks[i]->state == TASK_RUNNING || tasks[i]->state == TASK_READY)) ++active;
        sched_load_update(scheduler_loads, active);
    }
    sched_cpu_accounting_sync_locked();
    if (scheduler_ticks >= scheduler_next_wake_tick) {
        scheduler_next_wake_tick = UINT64_MAX;
        for (uint32_t i = 0; i < task_count; ++i) {
            struct task_struct *task = tasks[i];
            if (task->state != TASK_BLOCKED || task->vfork_child || !task->wake_tick)
                continue;
            if (task->wake_tick > scheduler_ticks) {
                sched_deadline_include(&scheduler_next_wake_tick, task->wake_tick);
                continue;
            }
            task->wake_tick = 0;
            sched_task_set_state_locked(task, TASK_READY);
            sched_request_reschedule_for_wake(task);
            /* A blocked task may still be reserved by the CPU that is
             * finishing its syscall. Preserve that reservation until the
             * owner reclaims it or retires its live frame. */
        }
    }
    sched_alarm_expire();
    sched_cpu_itimers_expire();
    sched_posix_timer_expire();
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
}

/**
 * Request local-APIC preemption. The BSP PIT alone advances wall time,
 * sleepers and CPU usage; an AP tick must never manufacture CPU time.
 */
void sched_on_cpu_tick(void)
{
    uint32_t cpu = scheduler_cpu_index();
    uint64_t flags;

    raw_spin_lock_irqsave(&scheduler_lock, flags);
    sched_request_reschedule_cpu(cpu);
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
}

void sched_yield_current(void)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    uint32_t cpu = scheduler_cpu_index();
    fair_account_cpu(cpu, fair_now());
    struct task_struct *task = sched_current_task();
    if (task && rt_task(task)) yield_task_rt(task);
    else if (task && task->fair.queued) eevdf_yield(&task->fair);
    sched_request_reschedule_cpu(cpu);
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
}

/**
 * @brief Request a normal scheduling decision on the current CPU.
 * @note The caller holds the IRQ-disabled syscall execution transaction and
 *       will soon reach the normal user-return scheduling boundary. This
 *       changes only the local reschedule flag; it does not yield the task or
 *       alter scheduler accounting, task state, or remote CPU flags.
 */
void sched_request_reschedule_current(void)
{
    sched_request_reschedule_cpu(scheduler_cpu_index());
}

/**
 * @brief Read the current CPU execution-context task identity.
 * @return Current pid, including zero before the first task switch or for idle execution.
 * @par Context
 * Boot/task/IRQ snapshot without allocation or reference acquisition. Caller must not migrate across a multi-step use of this identity.
 */
uint32_t sched_current_pid(void)
{
    return scheduler_current_pid();
}

int sched_get_task_affinity(uint32_t pid, uint64_t *mask)
{
    uint64_t flags;
    int result = -2;
    if (!mask) {
        return -22;
    }
    if (!pid) {
        pid = scheduler_current_pid();
    }
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    for (uint32_t i = 0; i < task_count; ++i) {
        if (tasks[i]->pid == pid && tasks[i]->state != TASK_EXITED) {
            *mask = tasks[i]->affinity_mask ? tasks[i]->affinity_mask : sched_all_cpu_mask();
            result = 0;
            break;
        }
    }
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    return result;
}

int sched_set_task_affinity(uint32_t pid, uint64_t mask)
{
    uint64_t flags;
    uint64_t allowed = sched_all_cpu_mask();
    int result = -2;
    if (!pid) {
        pid = scheduler_current_pid();
    }
    if (!mask || !(mask & allowed)) {
        return -22;
    }
    mask &= allowed;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    for (uint32_t i = 0; i < task_count; ++i) {
        if (tasks[i]->pid == pid && tasks[i]->state != TASK_EXITED) {
            /* Retained per-CPU kernel contexts cannot migrate. As with
             * Linux PF_NO_SETAFFINITY, external setters receive EINVAL. */
            if(tasks[i]->kind==TASK_KIND_KERNEL){result=-22;break;}
            tasks[i]->affinity_mask = mask;
            result = 0;
            break;
        }
    }
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    return result;
}

/**
 * @brief Borrow the current CPU task with the historical idle-task lookup fallback.
 * @return Borrowed current task, idle task, or NULL when no matching task exists.
 * @par Context
 * Caller retains the execution transaction or scheduler lifetime protection through use. No task reference is acquired and the pointer must not survive scheduling or task retirement.
 */
struct task_struct *sched_current_task(void)
{
    struct task_struct *task = current_task[scheduler_cpu_index()];
    /* current_task is NULL only when no user task owns this CPU (idle), where
     * the pid-0 idle task is still the historical answer for sched_find(). */
    return task ? task : sched_find(scheduler_current_pid());
}

/**
 * Save the interrupted Ring-3 state before its CPU releases the task. The
 * frame copy and ownership change share one scheduler-lock transaction so no
 * other CPU can claim a partially published return context.
 */
bool sched_capture_current_user_frame(const struct trap_frame *frame)
{
    uint64_t flags;
    uint32_t cpu = scheduler_cpu_index();
    struct task_struct *current = NULL;

    raw_spin_lock_irqsave(&scheduler_lock, flags);
    current = current_task[cpu];
    if (!current || current->pid != current_pid[cpu] || current->kind != TASK_KIND_USER ||
        current->state == TASK_EXITED || current->running_cpu != cpu) {
        raw_spin_unlock_irqrestore(&scheduler_lock, flags);
        return false;
    }
    fair_stop_cpu(cpu);
    /* execve has already installed a fresh address space and reset the saved
     * frame for the pending image.  The trap frame passed here still belongs
     * to the replaced program; copying it would resurrect the old RIP and
     * register state. Keep the replacement frame intact for the normal
     * image-loader path; selection will retire this CPU's reservation. */
    if (!(current->flags & TASK_FLAG_PENDING_LOAD)) {
        if (!task_frame_valid(current, frame)) {
            raw_spin_unlock_irqrestore(&scheduler_lock, flags);
            return false;
        }
        current->frame = *frame;
    }
    if (current->state == TASK_RUNNING) {
        current->state = TASK_READY;
    }
    /* Saving registers does not retire CR3 or the caller's task pointer.
     * Keep ownership until selection flushes the old root or hands its
     * lifetime to another reserved task sharing that same MM. */
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    return true;
}

/**
 * Save a syscall/timer return frame while preserving the current CPU's fair
 * accounting interval.  This fast path is deliberately narrower than full
 * capture: callers must schedule normally for signals, newly runnable work,
 * a blocked/exited task, an image replacement, or an affinity change.
 */
bool sched_try_resume_current_user_frame(const struct trap_frame *frame)
{
    uint64_t flags;
    uint32_t cpu = scheduler_cpu_index();
    bool resume = false;

    raw_spin_lock_irqsave(&scheduler_lock, flags);
    struct task_struct *current = current_task[cpu];
    uint64_t now = cpu_accounting_settle(cpu);
    if (current && current->pid == current_pid[cpu] &&
        current->kind == TASK_KIND_USER && current->state == TASK_RUNNING &&
        current->running_cpu == cpu && !current->ptrace_exit_pending &&
        !current->ptrace_signal_ready &&
        !(current->flags & TASK_FLAG_PENDING_LOAD) &&
        !((__atomic_load_n(&current->pending_signals, __ATOMIC_ACQUIRE) |
           __atomic_load_n(sched_task_process_pending(current), __ATOMIC_ACQUIRE)) &
          ~current->blocked_signals) &&
        !__atomic_load_n(&sched_resched_pending[cpu], __ATOMIC_ACQUIRE) &&
        (!cgroup2_memory_high_pending || !cgroup2_memory_high_pending(current)) &&
        (!cgroup2_task_freezing || !cgroup2_task_freezing(current)) &&
        task_cpu_allowed(current, cpu) && task_frame_valid(current, frame) &&
        cpu_accounting_user_return_locked(cpu, now)) {
        current->frame = *frame;
        resume = true;
    }
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    return resume;
}

/**
 * A remote exit may mark a task terminal while it is still executing in
 * Ring-3 on this CPU.  Keep its address space and descriptor table alive
 * until this CPU reaches a scheduling boundary, then drop only this CPU's
 * reservation.  Reapers and slot recycling require running_cpu == NONE.
 */
void sched_quiesce_exited_current(void)
{
    uint32_t cpu = scheduler_cpu_index();
    uint32_t pid;
    uint64_t flags;

    raw_spin_lock_irqsave(&scheduler_lock, flags);
    fair_stop_cpu(cpu);
    cpu_accounting_settle(cpu);
    pid = current_pid[cpu];
    for (uint32_t i = 0; i < task_count; ++i) {
        if (tasks[i]->pid == pid && tasks[i]->state == TASK_EXITED) {
            if (tasks[i]->running_cpu == cpu ||
                tasks[i]->running_cpu == SCHED_CPU_NONE) {
                if (tasks[i]->running_cpu == cpu && cgroup2_task_cpu_switch)
                    cgroup2_task_cpu_switch(tasks[i], NULL);
                tasks[i]->running_cpu = SCHED_CPU_NONE;
                ++proc_switches;
                current_pid[cpu] = 0;
                current_task[cpu] = NULL;
            }
            break;
        }
    }
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    if (cgroup2_kick) cgroup2_kick();
}

/**
 * @brief Select this CPU's earliest eligible deadline and retire the old task.
 * Caller holds the execution transaction with interrupts disabled and has
 * saved the live frame. scheduler_lock serializes ownership publication.
 * @return Reserved user task, or NULL after retiring into the kernel CR3.
 */
struct task_struct *sched_select_next_user(void)
{
    struct task_struct *best = NULL;
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    uint32_t cpu = scheduler_cpu_index();
    struct task_struct *old = sched_find(current_pid[cpu]);
    fair_stop_cpu(cpu);
    sched_cpu_accounting_sync_locked();
    uint64_t refill = UINT64_MAX;
    best = fair_select(cpu, &refill);
    if (best != old)
        ++proc_switches;
    cpu_accounting[cpu].kernel_mode = true;
    bool retire = old && old->running_cpu == cpu && old != best;
    if (!best || best != old) {
        /* The execution transaction and scheduler_lock pin best through the
         * reservation handoff. A sibling holding the exact same MM keeps that
         * root alive after old is published. Different MMs and idle must
         * discard the old root before another CPU can retire its owner. */
        if (!(retire && best && old->shared_mm && best->shared_mm == old->shared_mm))
            paging_load_cr3(paging_kernel_cr3());
        if (cgroup2_task_cpu_switch) cgroup2_task_cpu_switch(retire ? old : NULL, best);
        if (retire) old->running_cpu = SCHED_CPU_NONE;
        current_pid[cpu] = 0;
        current_task[cpu] = NULL;
    }
    /* The architecture return stub still checks the root and the mapping
     * change sequence, including across a same-MM handoff or continuation. */
    if (best) {
        best->state = TASK_RUNNING;
        best->running_cpu = cpu;
        best->last_cpu = cpu;
        current_pid[cpu] = best->pid;
        current_task[cpu] = best;
        fair_running[cpu] = best;
        fair_started[cpu] = fair_now();
    }
    if (refill != UINT64_MAX && apic_timer_advance) {
        uint64_t now = fair_now();
        apic_timer_advance(refill > now ? refill - now : 1);
    }
    __atomic_store_n(&sched_resched_pending[cpu], 0, __ATOMIC_RELEASE);
    /* A job-control or trace stop is not reportable while its live user
     * frame is still reserved. Only publish the wake after retirement. */
    if (retire && old->state == TASK_STOPPED && old->child_event == TASK_CHILD_EVENT_STOPPED)
        sched_child_wait_notify_locked(old);
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    if (cgroup2_kick) cgroup2_kick();
    return best;
}

/**
 * @brief Retry selection without bypassing EEVDF eligibility or CPU ownership.
 */
struct task_struct *sched_reclaim_current_user(void)
{
    return sched_select_next_user();
}

/**
 * @brief Return a pointer to the task's saved trap frame, or NULL for a NULL task.
 */
struct trap_frame *sched_task_frame(struct task_struct *task)
{
    if (!task || task->kind != TASK_KIND_USER || task->state == TASK_EXITED ||
        !task_frame_valid(task, &task->frame)) {
        if (task) {
            console_error("[reliefnt] rejected invalid user frame pid=%u rip=0x%llx rsp=0x%llx cr3=0x%llx\n",
                           task->pid,
                           (unsigned long long)task->frame.rip,
                           (unsigned long long)task->frame.rsp,
                           (unsigned long long)(*sched_task_as(task)).cr3);
        }
        return NULL;
    }
    return &task->frame;
}

/**
 * @brief Return the task's address-space CR3, or 0 for a NULL task.
 */
uint64_t sched_task_cr3(struct task_struct *task)
{
    return task ? (*sched_task_as(task)).cr3 : 0;
}

/**
 * @brief Return the process group of pid (0 = current), or a negative error.
 */
int64_t sched_process_identity(uint32_t pid, bool session)
{
    if (!pid) pid = sched_current_pid();
    uint64_t flags;
    int64_t result = -LINUX_ESRCH;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    const struct task_struct *task = sched_find(pid);
    /* A zombie still owns its identity. Reaped slots stay in the task table
     * until recycled, but must no longer be visible through a Linux PID. */
    if (task && task->kind == TASK_KIND_USER &&
        (task->state != TASK_EXITED || (task->flags & TASK_FLAG_WAITABLE_CHILD))) {
        result = session ? task->process_session : task->process_group;
    }
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    return result;
}

int task_prio(const struct task_struct *p)
{
    return p->prio - MAX_RT_PRIO;
}

static void set_user_nice_locked(struct task_struct *task, int nice)
{
    task->static_prio = NICE_TO_PRIO(nice);
    task->normal_prio = rt_policy(task->policy) ?
        MAX_RT_PRIO - 1 - (int)task->rt_priority : task->static_prio;
    rt_mutex_adjust_pi_locked(task);
    if (task->fair.initialized && !rt_task(task)) fair_reweight_task(task);
}

void set_user_nice(struct task_struct *task, long nice)
{
    if (nice < MIN_NICE || nice > MAX_NICE) return;
    unsigned long flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    if (task_nice(task) != nice) {
        if (task->running_cpu < SMP_MAX_CPUS) fair_account_cpu(task->running_cpu, fair_now());
        set_user_nice_locked(task, nice);
    }
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
}
EXPORT_SYMBOL(set_user_nice);

/**
 * @brief Read or set a user task's nice-style priority, clamping new values to [-20, 19].
 */
int sched_task_priority(uint32_t pid, int priority, int set)
{
    if (set) {
        int applied;
        return sched_task_priority_set(pid, priority, NULL, &applied) ? -1 : applied;
    }
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    struct task_struct *task = sched_find(pid);
    if (!task || task->pid == 0 || task->kind != TASK_KIND_USER ||
        task->state == TASK_EXITED) {
        raw_spin_unlock_irqrestore(&scheduler_lock, flags);
        return -1;
    }
    int result = task_nice(task);
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    return result;
}

/** @copydoc sched_task_priority_set */
int sched_task_priority_set(uint32_t pid, int priority, const struct task_struct *caller,
                            int *applied_priority)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    struct task_struct *task = sched_find(pid);
    if (!task || task->pid == 0 || task->kind != TASK_KIND_USER ||
        (task->state == TASK_EXITED && !(task->flags & TASK_FLAG_WAITABLE_CHILD))) {
        raw_spin_unlock_irqrestore(&scheduler_lock, flags);
        return -LINUX_ESRCH;
    }
    if (priority < MIN_NICE) priority = MIN_NICE;
    if (priority > MAX_NICE) priority = MAX_NICE;
    if (caller && priority < task_nice(task) &&
        (uint64_t)(20 - priority) > sched_task_limits(task)->nice.rlim_cur &&
        !task_ns_capable(caller, NULL, CAP_SYS_NICE)) {
        raw_spin_unlock_irqrestore(&scheduler_lock, flags);
        return -LINUX_EACCES;
    }
    if (caller && (task->cap_permitted & ~caller->cap_permitted) &&
        !task_ns_capable(caller, task->user_ns, CAP_SYS_NICE)) {
        raw_spin_unlock_irqrestore(&scheduler_lock, flags);
        return -LINUX_EPERM;
    }
    for (uint32_t cpu = 0; cpu < SMP_MAX_CPUS; ++cpu)
        fair_account_cpu(cpu, fair_now());
    set_user_nice_locked(task, priority);
    if (applied_priority) *applied_priority = priority;
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    return 0;
}

/** @brief Identify user threads whose PID is still visible, including zombies.
 * @param task Borrowed candidate under scheduler_lock, nullable.
 * @return True when Linux scheduling syscalls can still find the thread.
 */
static bool sched_policy_target(const struct task_struct *task)
{
    return task && task->pid && task->kind == TASK_KIND_USER &&
        (task->state != TASK_EXITED || (task->flags & TASK_FLAG_WAITABLE_CHILD));
}

/** @copydoc sched_task_policy_get */
int sched_task_policy_get(const struct task_struct *task, struct sched_attr *attr)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    if (!sched_policy_target(task)) {
        raw_spin_unlock_irqrestore(&scheduler_lock, flags);
        return -LINUX_ESRCH;
    }
    *attr = (struct sched_attr){
        .size = sizeof(*attr),
        .sched_policy = task->policy,
        .sched_flags = task->sched_reset_on_fork ? SCHED_FLAG_RESET_ON_FORK : 0,
        .sched_nice = rt_policy(task->policy) ? 0 : task_nice(task),
        .sched_priority = task->rt_priority,
        .sched_runtime = rt_policy(task->policy) ? 0 :
                         task->fair.slice_ns ? task->fair.slice_ns : EEVDF_SLICE_US * 1000,
    };
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    return 0;
}

/** @copydoc sched_task_rr_interval_get */
int sched_task_rr_interval_get(const struct task_struct *task, struct linux_timespec *interval)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    if (!sched_policy_target(task)) {
        raw_spin_unlock_irqrestore(&scheduler_lock, flags);
        return -LINUX_ESRCH;
    }
    uint64_t ns = 0;
    if (task->policy == SCHED_RR) {
        ns = sched_rr_timeslice * (1000000000ULL / HZ);
    } else if (!rt_policy(task->policy) && task->fair.node &&
               task->fair.node->queue && task->fair.node->queue->load) {
        ns = task->fair.slice_ns ? task->fair.slice_ns : EEVDF_SLICE_US * 1000;
        uint64_t tick_ns = 1000000000ULL / RELIEFNT_TICK_HZ;
        ns = ns / tick_ns * tick_ns;
    }
    *interval = (struct linux_timespec){.tv_sec = ns / 1000000000ULL,
        .tv_nsec = ns % 1000000000ULL};
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    return 0;
}

/** @copydoc sched_task_policy_set */
int sched_task_policy_set(struct task_struct *task, const struct task_struct *caller,
                          const struct sched_attr *attr, bool legacy)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    int error = -LINUX_ESRCH;
    if (!sched_policy_target(task) &&
        (caller || !task || task->kind != TASK_KIND_KERNEL || task->state == TASK_EXITED)) goto out;

    bool keep_policy = attr->sched_flags & SCHED_FLAG_KEEP_POLICY;
    bool keep_params = attr->sched_flags & SCHED_FLAG_KEEP_PARAMS;
    uint32_t policy = keep_policy ? task->policy : attr->sched_policy;
    bool reset = keep_policy ? task->sched_reset_on_fork :
        (attr->sched_flags & SCHED_FLAG_RESET_ON_FORK) != 0;
    int nice = legacy || keep_params || rt_policy(policy) || policy == SCHED_IDLE ?
               task_nice(task) : attr->sched_nice;
    if (nice < MIN_NICE) nice = MIN_NICE;
    if (nice > MAX_NICE) nice = MAX_NICE;
    unsigned int priority = keep_params ? task->rt_priority : attr->sched_priority;
    error = -LINUX_EINVAL;
    if (keep_params) policy = task->policy;
    if ((policy != SCHED_NORMAL && policy != SCHED_BATCH && policy != SCHED_IDLE && !rt_policy(policy)) ||
        priority >= MAX_RT_PRIO || (!!priority != rt_policy(policy)) ||
        (attr->sched_flags & ~SCHED_FLAG_ALL))
        goto out;
    error = -LINUX_EPERM;
    if (caller && !task_ns_capable(caller, NULL, CAP_SYS_NICE)) {
        struct task_rlimit_state *limits = sched_task_limits(task);
        if ((caller->euid != task->uid && caller->euid != task->euid) ||
            (task->sched_reset_on_fork && !reset)) goto out;
        if ((nice < task_nice(task) || (task->policy == SCHED_IDLE && policy != SCHED_IDLE)) &&
            (uint64_t)nice_to_rlimit(nice) > limits->nice.rlim_cur) goto out;
        if (rt_policy(policy) &&
            ((!limits->rtprio.rlim_cur && policy != task->policy) ||
             (priority > task->rt_priority && priority > limits->rtprio.rlim_cur))) goto out;
    }
    if (caller && !(caller->user_ns == task->user_ns && !(task->cap_permitted & ~caller->cap_permitted)) &&
        !task_ns_capable(caller, task->user_ns, CAP_SYS_NICE))
        goto out;
    error = -LINUX_EOPNOTSUPP;
    if (attr->sched_flags & SCHED_FLAG_UTIL_CLAMP) goto out;

    uint64_t slice = legacy || keep_params || rt_policy(policy) ? task->fair.slice_ns : attr->sched_runtime;
    if (slice && slice < 100000) slice = 100000;
    if (slice > 100000000) slice = 100000000;
    if (nice != task_nice(task) || policy != task->policy || slice != task->fair.slice_ns ||
        priority != task->rt_priority) {
        uint64_t now = fair_now();
        for (uint32_t cpu = 0; cpu < SMP_MAX_CPUS; ++cpu) fair_account_cpu(cpu, now);
        bool slice_changed = slice != task->fair.slice_ns;
        if (policy != task->policy) task->rt.time_slice = sched_rr_timeslice;
        task->policy = policy;
        task->rt_priority = priority;
        task->fair.slice_ns = (uint32_t)slice;
        set_user_nice_locked(task, nice);
        if (slice_changed && task->fair.queued) {
            task->fair.deadline = task->fair.vruntime + eevdf_slice(&task->fair);
            eevdf_refresh(&task->fair);
        }
        sched_request_reschedule_all_online();
    }
    task->sched_reset_on_fork = reset;
    error = 0;
out:
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    return error;
}

/**
 * @brief Print one console line per task with pid, identity, name, state, and flags.
 */
void sched_dump(void)
{
    for (uint32_t i = 0; i < task_count; ++i) {
        console_debug("[reliefnt] task[%u] pid=%u ppid=%u uid=%u role=%u name=%s state=%u kind=%u flags=0x%x\n",
                       i,
                       tasks[i]->pid,
                       tasks[i]->parent_pid,
                       tasks[i]->uid,
                       tasks[i]->role,
                       tasks[i]->name,
                       tasks[i]->state,
                       tasks[i]->kind,
                       tasks[i]->flags);
    }
}

/* Native filesystem modules share this core-owned interface; CRC/release
 * checks bind it to the exact kernel, without a stable cross-release API. */
EXPORT_SYMBOL(sched_current_task);

EXPORT_SYMBOL(sched_current_pid);

EXPORT_SYMBOL(sched_request_reschedule_current);
