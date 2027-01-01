#include "internal.h"
#include <reliefnt/arch.h>
#include <reliefnt/cgroup.h>
#include <linux/acpi_pmtmr.h>
#include <linux/suspend.h>

uint32_t fair_active_tasks[SMP_MAX_CPUS];
uint64_t *fair_candidates;

/**
 * @brief Sample nondecreasing fairness time independent of pending PIT IRQs.
 * @return Microseconds in the shared scheduling domain, with legacy fallback.
 * Caller holds scheduler_lock or exclusive bootstrap ownership. Prefer the
 * architecture's stable shared clock. The ACPI fallback extends 24/32-bit wrap
 * with fractional carry. Its first sample after a source change reanchors to
 * the previous floor so a long interval without a PM timer read cannot wrap.
 * No allocation or userspace clock update occurs.
 */
uint64_t fair_now(void)
{
    uint64_t arch_us;
    if (arch_sched_clock_us && arch_sched_clock_us(&arch_us)) {
        if (!fair_arch_reference.valid) {
            uint64_t uptime = time_uptime_us();
            fair_arch_reference = (struct fair_arch_clock_reference){
                .boot_us = uptime > fair_clock ? uptime : fair_clock,
                .arch_us = arch_us, .valid = true,
            };
        }
        fair_reference.valid = false;
        if (arch_us >= fair_arch_reference.arch_us) {
            uint64_t elapsed = arch_us - fair_arch_reference.arch_us;
            uint64_t base = fair_arch_reference.boot_us;
            uint64_t now = elapsed > UINT64_MAX - base ? UINT64_MAX : base + elapsed;
            if (now > fair_clock) fair_clock = now;
        }
        return fair_clock;
    }
    uint64_t now = time_uptime_us();
    if (pmtmr_ioport) {
        uint32_t reference = acpi_pm_read_early(), mask = ACPI_PM_MASK;
        if (!fair_reference.valid || fair_reference.mask != mask) {
            fair_reference = (struct fair_clock_reference){
                .microseconds = now > fair_clock ? now : fair_clock,
                .last = reference, .mask = mask, .valid = true};
        } else {
            uint64_t cycles = (reference - fair_reference.last) & mask;
            uint64_t scaled = cycles * 1000000u + fair_reference.remainder;
            uint64_t elapsed = scaled / PMTMR_TICKS_PER_SEC;
            fair_reference.remainder = scaled % PMTMR_TICKS_PER_SEC;
            fair_reference.last = reference;
            if (UINT64_MAX - fair_reference.microseconds < elapsed)
                fair_reference.microseconds = UINT64_MAX;
            else fair_reference.microseconds += elapsed;
        }
        if (fair_reference.microseconds > now)
            now = fair_reference.microseconds;
    } else fair_reference.valid = false;
    /* Neither a source transition nor legacy interpolation can rewind V. */
    if (now > fair_clock) fair_clock = now;
    return fair_clock;
}

static struct task_struct *fair_task(struct eevdf_entity *entity)
{
    return (struct task_struct *)((char *)entity - __builtin_offsetof(struct task_struct, fair));
}

static struct fair_group_cpu *fair_group_cpu(struct eevdf_entity *entity)
{
    return (struct fair_group_cpu *)((char *)entity -
        __builtin_offsetof(struct fair_group_cpu, entity));
}

static struct eevdf_queue *fair_group_queue(struct fair_group *group, uint32_t cpu)
{
    return group && cpu < group->cpu_count ? &group->cpus[cpu].queue : &fair_queues[cpu];
}

static struct eevdf_queue *fair_task_queue(const struct task_struct *task, uint32_t cpu)
{
    struct fair_group *group = cgroup2_fair_group ? cgroup2_fair_group(task) : NULL;
    return fair_group_queue(group, cpu);
}

/* Distribute a group's shares across its runnable CPUs. Changing an entity
 * also changes its parent's load, so update the ancestors from leaf to root. */
static void fair_update_group(struct fair_group *group)
{
    for (; group; group = group->parent) {
        uint64_t total = 0;
        for (uint32_t cpu = 0; cpu < group->cpu_count; ++cpu)
            total += group->cpus[cpu].queue.active_load;
        for (uint32_t cpu = 0; cpu < group->cpu_count; ++cpu) {
            struct fair_group_cpu *local = &group->cpus[cpu];
            struct eevdf_entity *entity = &local->entity;
            struct eevdf_queue *parent = fair_group_queue(group->parent, cpu);
            uint64_t load = local->queue.active_load;
            if (!load) {
                if (entity->queued) eevdf_dequeue(parent, entity);
                continue;
            }
            uint32_t shares = (uint64_t)group->shares * load / total;
            if (shares < 2) shares = 2;
            if (entity->queued) {
                eevdf_reweight_shares(parent, entity, shares);
                continue;
            }
            if (!entity->node) {
                eevdf_bind(entity, &local->node);
                entity->is_group = true;
                entity->cpu = cpu;
            }
            eevdf_enqueue_weight(parent, entity, shares);
        }
    }
}

static void fair_update_queue(struct eevdf_queue *queue)
{
    if (queue->group_entity) fair_update_group(fair_group_cpu(queue->group_entity)->group);
}

void sched_fair_group_reweight(struct fair_group *group, uint32_t shares)
{
    uint64_t now = fair_now();
    for (uint32_t cpu = 0; cpu < group->cpu_count; ++cpu)
        fair_account_cpu(cpu, now);
    group->shares = shares;
    fair_update_group(group);
}

/** @brief Test whether task state alone permits a user scheduling decision. */
static bool fair_runnable_state(enum task_state state)
{
    return state == TASK_READY || state == TASK_RUNNING;
}

/** @brief Change a tracked task's candidate bit under scheduler_lock.
 * @param task Borrowed task, possibly outside the published task table.
 * @param include Include the slot in future scans if it is still tracked.
 */
static void fair_set_candidate(struct task_struct *task, bool include)
{
    if (!fair_candidates || !task->fair.node) return;
    uint32_t slot = ((const struct sched_task_object *)task)->fair_slot;
    if (slot >= task_count || tasks[slot] != task) return;
    uint64_t bit = 1ULL << (slot % 64);
    if (include) fair_candidates[slot / 64] |= bit;
    else fair_candidates[slot / 64] &= ~bit;
}

/** @copydoc sched_task_set_state_locked */
void sched_task_set_state_locked(struct task_struct *task, enum task_state state)
{
    if (!fair_runnable_state(state) && task->rt.on_rq) {
        dequeue_task_rt(task);
        task->rt.timeout = 0;
    }
    task->state = state;
    if (state != TASK_BLOCKED) task->child_waiting = false;
    if (task->kind == TASK_KIND_USER &&
        (fair_runnable_state(state) || (state == TASK_EXITED && task->fair.queued)))
        fair_set_candidate(task, true);
}

/** @brief Find the first marked task slot at or after start under scheduler_lock.
 * @param start Inclusive slot index. @return Matching index or task_count.
 */
static uint32_t fair_next_candidate(uint32_t start)
{
    if (start >= task_count) return task_count;
    uint32_t word = start / 64;
    uint64_t bits = fair_candidates[word] & (UINT64_MAX << (start % 64));
    while (!bits) {
        if (++word == FAIR_CANDIDATE_WORDS(task_count)) return task_count;
        bits = fair_candidates[word];
    }
    return word * 64 + (uint32_t)__builtin_ctzll(bits);
}

/** @brief Admit runnable user tasks only after their launch has been published. */
static bool fair_runnable(const struct task_struct *task, uint64_t now, uint64_t *refill)
{
    return task->kind == TASK_KIND_USER &&
        !task->ptrace_exit_pending &&
        !(task->flags & TASK_FLAG_LAUNCH_PREPARING) &&
        fair_runnable_state(task->state) &&
        (!task->vfork_child || kernel_signal_fatal_pending(task)) &&
        (task->entry || (task->image && task->image_len) || (task->flags & TASK_FLAG_PENDING_LOAD)) &&
        task->stack_top && sched_task_as(task)->cr3 &&
        ((sched_task_pending(task) & (1ULL << (LINUX_SIGKILL - 1))) ||
         ((!cgroup2_task_freezing || !cgroup2_task_freezing(task)) &&
          (!cgroup2_cpu_budget || cgroup2_cpu_budget(task, now, NULL, 0, refill))));
}

void fair_account_cpu(uint32_t cpu, uint64_t now)
{
    struct task_struct *task = fair_running[cpu];
    if (task && rt_task(task) && now > fair_started[cpu]) {
        sched_rt_account(cpu, task, fair_started[cpu], now);
    } else if (task && task->fair.initialized && now > fair_started[cpu]) {
        uint64_t elapsed = now - fair_started[cpu];
        struct eevdf_entity *entity = &task->fair;
        while (entity) {
            eevdf_account(entity, elapsed);
            struct eevdf_queue *queue = entity->node->queue;
            entity = queue ? queue->group_entity : NULL;
        }
    }
    fair_started[cpu] = now;
}

void fair_stop_cpu(uint32_t cpu)
{
    fair_account_cpu(cpu, fair_now());
    fair_running[cpu] = NULL;
}

static uint32_t fair_choose_cpu(const struct task_struct *task)
{
    uint32_t best = SCHED_CPU_NONE, count = UINT32_MAX;
    uint32_t cpus = smp_cpu_count();
    if (!cpus) cpus = 1;
    if (cpus > SMP_MAX_CPUS) cpus = SMP_MAX_CPUS;
    for (uint32_t cpu = 0; cpu < cpus; ++cpu) {
        if (!smp_cpu_online(cpu) || !task_cpu_allowed(task, cpu)) continue;
        uint32_t n = fair_active_tasks[cpu];
        if (n < count || (n == count && cpu == task->last_cpu)) {
            best = cpu; count = n;
        }
    }
    return best;
}

static unsigned int task_load_weight(const struct task_struct *task)
{
    return task->policy == SCHED_IDLE ? 3 : eevdf_weight(task_nice(task));
}

static void fair_enqueue_task(struct task_struct *task, uint32_t cpu)
{
    struct eevdf_queue *queue = fair_task_queue(task, cpu);
    task->fair.cpu = cpu;
    eevdf_enqueue_weight(queue, &task->fair, task_load_weight(task));
    ++fair_active_tasks[cpu];
    fair_update_queue(queue);
}

void sched_fair_detach(struct task_struct *task)
{
    struct eevdf_entity *entity = &task->fair;
    if (!entity->queued) return;
    struct eevdf_queue *queue = entity->node->queue;
    bool active = !entity->delayed;
    eevdf_dequeue(queue, entity);
    if (active) {
        --fair_active_tasks[entity->cpu];
        fair_update_queue(queue);
    }
}

void sched_fair_reparent(struct task_struct *task)
{
    struct eevdf_entity *entity = &task->fair;
    if (!entity->queued || entity->node->queue == fair_task_queue(task, entity->cpu)) return;
    uint32_t cpu = entity->cpu;
    bool active = !entity->delayed;
    if (fair_running[cpu] == task) fair_account_cpu(cpu, fair_now());
    sched_fair_detach(task);
    if (active) fair_enqueue_task(task, cpu);
}

void fair_reweight_task(struct task_struct *task)
{
    struct eevdf_entity *entity = &task->fair;
    struct eevdf_queue *queue = entity->node->queue;
    eevdf_reweight_shares(queue, entity, task_load_weight(task));
    if (queue && !entity->delayed) fair_update_queue(queue);
}

/** @copydoc fair_forget */
void fair_forget(struct task_struct *task)
{
    sched_fair_detach(task);
    dequeue_task_rt(task);
    fair_set_candidate(task, false);
    for (uint32_t cpu = 0; cpu < SMP_MAX_CPUS; ++cpu)
        if (fair_running[cpu] == task) fair_running[cpu] = NULL;
}

/** @copydoc fair_sync */
void fair_sync(uint64_t *refill)
{
    uint64_t now = fair_now();
    uint32_t cpus = smp_cpu_count();
    for (uint32_t cpu = 0; cpu < cpus && cpu < SMP_MAX_CPUS; ++cpu)
        fair_account_cpu(cpu, now);
    for (uint32_t i = fair_next_candidate(0); i < task_count; i = fair_next_candidate(i + 1)) {
        struct task_struct *task = tasks[i];
        struct eevdf_entity *e = &task->fair;
        bool runnable = fair_runnable(task, now, refill);
        if (rt_task(task)) {
            if (e->queued) sched_fair_detach(task);
            sched_rt_sync_task(task, runnable);
            if (!fair_runnable_state(task->state)) fair_set_candidate(task, false);
            continue;
        }
        if (e->queued && !runnable) {
            if (task->state == TASK_EXITED) sched_fair_detach(task);
            else if (!e->delayed) {
                struct eevdf_queue *queue = e->node->queue;
                eevdf_sleep(queue, e);
                --fair_active_tasks[e->cpu];
                fair_update_queue(queue);
            }
        }
        if (!runnable) {
            /* Blocked/stopped sleepers can retain a delayed EEVDF entry.
             * READY/RUNNING tasks gated by cgroups must be checked again. */
            if (!fair_runnable_state(task->state))
                fair_candidates[i / 64] &= ~(1ULL << (i % 64));
            continue;
        }
        if (e->queued && e->weight != task_load_weight(task)) fair_reweight_task(task);
        if (e->queued && !task_cpu_allowed(task, e->cpu) && task->running_cpu == SCHED_CPU_NONE)
            sched_fair_detach(task);
        if (!e->queued) {
            uint32_t cpu = task->running_cpu != SCHED_CPU_NONE ? task->running_cpu : fair_choose_cpu(task);
            if (cpu != SCHED_CPU_NONE) fair_enqueue_task(task, cpu);
        } else if (e->delayed) {
            eevdf_set_delayed(e, false);
            ++fair_active_tasks[e->cpu];
            fair_update_queue(e->node->queue);
        }
    }
}

static struct task_struct *fair_pick_cpu(uint32_t cpu)
{
    struct eevdf_entity *e = eevdf_pick(&fair_queues[cpu]);
    while (e && e->is_group) e = eevdf_pick(&fair_group_cpu(e)->queue);
    if (!e) return NULL;
    struct task_struct *task = fair_task(e);
    if (task->state != TASK_READY ||
        (task->running_cpu != SCHED_CPU_NONE && task->running_cpu != cpu) ||
        !task_cpu_allowed(task, cpu)) return NULL;
    return task;
}

/** @copydoc fair_select */
struct task_struct *fair_select(uint32_t cpu, uint64_t *refill)
{
    if (pm_system_userspace_frozen()) return NULL;
    fair_sync(refill);
    struct task_struct *task = pick_next_task_rt(cpu, refill);
    if (task) return task;
    task = fair_pick_cpu(cpu);
    if (task) return task;
    /* Idle CPUs pull runnable, unreserved work. Transfer bounded lag, not an
     * absolute virtual timestamp from a different CPU's fairness domain. */
    struct task_struct *steal = NULL;
    uint32_t largest = 0;
    for (uint32_t i = fair_next_candidate(0); i < task_count; i = fair_next_candidate(i + 1)) {
        struct task_struct *candidate = tasks[i];
        struct eevdf_entity *e = &candidate->fair;
        if (!e->queued || e->delayed || e->cpu == cpu || candidate->state != TASK_READY ||
            candidate->running_cpu != SCHED_CPU_NONE || !task_cpu_allowed(candidate, cpu)) continue;
        uint32_t count = fair_active_tasks[e->cpu];
        if (!steal || count > largest) { steal = candidate; largest = count; }
    }
    if (steal) {
        sched_fair_detach(steal);
        fair_enqueue_task(steal, cpu);
        task = fair_pick_cpu(cpu);
    }
    return task;
}

void task_fair_bind(struct task_struct *task)
{
    eevdf_bind(&task->fair, &((struct sched_task_object *)task)->fair_node);
}

void task_fair_reset(struct task_struct *task)
{
    task->fair = (struct eevdf_entity){0};
    task_fair_bind(task);
}
