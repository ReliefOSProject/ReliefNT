#include <reliefnt/lock.h>
#include <linux/spinlock.h>
#include "internal.h"
#include <linux/fdtable.h>
#include <linux/export.h>
#include <linux/sched/signal.h>
#include <reliefnt/landlock.h>
#include <reliefnt/cgroup.h>
#include <reliefnt/coredump.h>

/* The boot task is also the first task-table slot. Its identity is stable
 * before the allocator and the scheduler have come up. */
struct sched_task_object init_task_storage __attribute__((aligned(64)));
extern struct task_struct init_task __attribute__((alias("init_task_storage")));
EXPORT_SYMBOL(init_task);

#ifdef CONFIG_SWAP
/** @brief Cancel a task's optional pressure-refill state and its owned queue link.
 * @param task Execution-owned task, nullable; borrowed without ownership transfer.
 * No MM reference is retained. The native reclaim producer provides this hook;
 * standalone scheduler fixtures may omit it, so callers must check it first.
 */
extern void memory_headroom_cancel(struct task_struct *) __attribute__((weak));
#endif
#include <reliefnt/lock_profile.h>
#include <reliefnt/seccomp.h>
#include <reliefnt/userland.h>
#include <linux/ptrace.h>
#include <linux/pid.h>
#include <linux/smp.h>
#include <linux/init.h>
#include <linux/sysctl.h>
#include <linux/signal.h>

/** @brief Invalidate OOM holder snapshots after final task resource release.
 * Production supplies the allocation-free notifier; standalone scheduler
 * fixtures may omit it. No additional lock or reference is taken.
 */
extern void sched_oom_membership_changed(void) __attribute__((weak));

static void (*memory_release_notify)(void);

/** @brief Register the built-in pressure waiter's retirement notification.
 * @param notify Stable callback, or NULL before publication. The callback
 * wakes waiters only; it never tears down the releasing task.
 */
void sched_set_memory_release_notify(void (*notify)(void))
{ __atomic_store_n(&memory_release_notify, notify, __ATOMIC_RELEASE); }

static uint64_t user_task_count_locked(uint32_t uid);

/** @brief Initialize Linux v6.12 native x86-64 resource defaults.
 * @param task Fresh task whose private limits state receives the defaults.
 */
static void task_init_limits(struct task_struct *task);

/**
 * @brief Release private queued signals and shared signals only after the last thread retires.
 * @param task Exited, quiescent task under the kernel execution lock.
 */
static void sched_release_task_signals(struct task_struct *task);


bool thread_group_pending(uint32_t tgid, const struct task_struct *except)
{
    for (uint32_t i = 0; i < task_count; ++i) {
        const struct task_struct *task = tasks[i];
        if (task && task != except && task->pid && sched_task_tgid(task) == tgid &&
            (task->state != TASK_EXITED || task->running_cpu != SCHED_CPU_NONE
#ifdef CONFIG_SWAP
             || !(task->flags & TASK_FLAG_RESOURCES_RELEASED)
#endif
             )) return true;
    }
    return false;
}

/** @brief Observe a retained PID's exit state without following reused PIDs.
 * @param identity Borrowed retained identity, or NULL for a reaped result.
 * @param thread Observe a leader's own retirement rather than its whole group.
 * @return LIVE, EXITED for a quiescent waitable leader, or REAPED after identity
 * invalidation or nonleader retirement, regardless of the requested scope.
 * Takes scheduler_lock internally; caller must not hold it. Retains no refs.
 */
enum sched_pidfd_state sched_task_pidfd_state(const struct pid *identity, bool thread)
{
    uint64_t flags;
    enum sched_pidfd_state state = SCHED_PIDFD_LIVE;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    const struct task_struct *task = sched_task_identity_task(identity);
    if (!task) {
        state = SCHED_PIDFD_REAPED;
    } else if (task->state == TASK_EXITED && task->running_cpu == SCHED_CPU_NONE &&
               (task->flags & TASK_FLAG_RESOURCES_RELEASED)) {
        if (task->pid != sched_task_tgid(task))
            state = SCHED_PIDFD_REAPED; /* Native threads have no waitable zombie. */
        else if (thread || !thread_group_pending(task->pid, task))
            state = SCHED_PIDFD_EXITED;
    }
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    return state;
}

static uint64_t user_task_count_locked(uint32_t uid)
{
    uint64_t count = 0;
    for (uint32_t i = 0; i < task_count; ++i) {
        const struct task_struct *task = tasks[i];
        if (task && task->pid && task->kind == TASK_KIND_USER && task->uid == uid &&
            (task->state != TASK_EXITED || task->running_cpu != SCHED_CPU_NONE ||
             ((task->flags & TASK_FLAG_WAITABLE_CHILD) && task->parent_pid))) ++count;
    }
    return count;
}

uint64_t sched_user_task_count(uint32_t uid)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    uint64_t count = user_task_count_locked(uid);
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    return count;
}

/** @copydoc task_nproc_denied_locked */
bool task_nproc_denied_locked(const struct task_struct *task)
{
    return task && task->uid &&
        !(task_initial_capabilities(task) & ((1ULL << CAP_SYS_RESOURCE) | (1ULL << CAP_SYS_ADMIN))) &&
        user_task_count_locked(task->uid) >= sched_task_limits(task)->nproc.rlim_cur;
}

/**
 * @brief Clear every byte of a task struct so it starts from a well-defined zero state.
 */
void task_zero(struct task_struct *task)
{
    if (!task) {
        return;
    }
    for (size_t i = 0; i < sizeof(*task); ++i) {
        ((uint8_t *)task)[i] = 0;
    }
    task->ptrace_orig_rax = UINT64_MAX;
    task->prio = task->static_prio = task->normal_prio = DEFAULT_PRIO;
    INIT_LIST_HEAD(&task->rt.run_list);
    INIT_LIST_HEAD(&task->pi_state_list);
    task->rt.time_slice = sched_rr_timeslice;
    raw_spin_lock_init(&task->pi_lock);
    spin_lock_init(&task->alloc_lock);
    task->pi_waiters = RB_ROOT_CACHED;
    task->limits.cpu = (struct linux_rlimit64){LINUX_RLIM_INFINITY,
                                             LINUX_RLIM_INFINITY};
    task_fair_bind(task);
}

/** @brief Drop the resource-limit reference only when a task is reaped/recycled. */
void task_release_limits(struct task_struct *task)
{
    struct task_rlimit_state *shared = task->shared_limits;
    if (!shared) return;
    task->limits = *shared;
    task->limits.references = 1;
    task->shared_limits = NULL;
    if (!--shared->references) kernel_free(shared);
}

/**
 * @brief Initialize native resource defaults, including a zero realtime limit.
 * Does not allocate shared limit state.
 * @param task Fresh task whose private limits receive memory-scaled defaults.
 */
static void task_init_limits(struct task_struct *task)
{
    /* Linux's non-KASAN x86-64 default: half of RAM / (16 KiB * 8),
     * with the same [20, FUTEX_TID_MASK] thread-count clamp. */
    uint64_t threads = mm_total_memory_kib() / 128;
    if (threads < 20) threads = 20;
    if (threads > 0x3fffffff) threads = 0x3fffffff;
    task->limits = (struct task_rlimit_state){.references = 1,
        .cpu = {LINUX_RLIM_INFINITY, LINUX_RLIM_INFINITY},
        .nofile = {SCHED_TASK_NOFILE_DEFAULT, sysctl_nr_open},
        .sigpending = {threads / 2, threads / 2},
        .nproc = {threads / 2, threads / 2},
        /* INIT_RLIMITS includes CORE even when CONFIG_COREDUMP is disabled. */
        .core = {0, LINUX_RLIM_INFINITY},
        .fsize = {LINUX_RLIM_INFINITY, LINUX_RLIM_INFINITY},
        .rss = {LINUX_RLIM_INFINITY, LINUX_RLIM_INFINITY},
        .locks = {LINUX_RLIM_INFINITY, LINUX_RLIM_INFINITY},
        .msgqueue = {819200, 819200},
        .rttime = {LINUX_RLIM_INFINITY, LINUX_RLIM_INFINITY},
        .nice = {0, 0},
        /* Linux's initial realtime-priority limit is zero. */
        .rtprio = {0, 0},
        /* Linux v6.14 resource.h MLOCK_LIMIT / INIT_RLIMITS. */
        .memlock = {8ULL * 1024ULL * 1024ULL, 8ULL * 1024ULL * 1024ULL},
        .as = {LINUX_RLIM_INFINITY, LINUX_RLIM_INFINITY},
        .data = {LINUX_RLIM_INFINITY, LINUX_RLIM_INFINITY},
        /* include/uapi/linux/resource.h:_STK_LIM and INIT_RLIMITS. */
        .stack = {8ULL * 1024ULL * 1024ULL, LINUX_RLIM_INFINITY}};
}

/** @brief Resolve a Linux resource number to its stored limit.
 * @param limits Process limits held under scheduler_lock.
 * @param resource Linux RLIMIT identifier.
 * @return Borrowed slot, or NULL for an invalid identifier.
 */
static struct linux_rlimit64 *task_rlimit_slot(struct task_rlimit_state *limits,
                                              uint32_t resource)
{
    switch (resource) {
    case LINUX_RLIMIT_CPU: return &limits->cpu;
    case LINUX_RLIMIT_FSIZE: return &limits->fsize;
    case LINUX_RLIMIT_DATA: return &limits->data;
    case LINUX_RLIMIT_STACK: return &limits->stack;
    case LINUX_RLIMIT_CORE: return &limits->core;
    case LINUX_RLIMIT_RSS: return &limits->rss;
    case LINUX_RLIMIT_NPROC: return &limits->nproc;
    case LINUX_RLIMIT_NOFILE: return &limits->nofile;
    case LINUX_RLIMIT_MEMLOCK: return &limits->memlock;
    case LINUX_RLIMIT_AS: return &limits->as;
    case LINUX_RLIMIT_LOCKS: return &limits->locks;
    case LINUX_RLIMIT_SIGPENDING: return &limits->sigpending;
    case LINUX_RLIMIT_MSGQUEUE: return &limits->msgqueue;
    case LINUX_RLIMIT_NICE: return &limits->nice;
    case LINUX_RLIMIT_RTPRIO: return &limits->rtprio;
    case LINUX_RLIMIT_RTTIME: return &limits->rttime;
    default: return NULL;
    }
}

/** @copydoc sched_task_rlimit_get */
int sched_task_rlimit_get(const struct task_struct *task, uint32_t resource,
                          struct linux_rlimit64 *value)
{
    if (!task || !value) return -LINUX_EINVAL;
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    struct linux_rlimit64 *stored = task_rlimit_slot(sched_task_limits(task), resource);
    if (stored) *value = *stored;
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    return stored ? 0 : -LINUX_EINVAL;
}

/** @copydoc sched_task_rlimits_snapshot */
int sched_task_rlimits_snapshot(const struct task_struct *task,
                                struct linux_rlimit64 values[LINUX_RLIM_NLIMITS])
{
    if (!task || !values) return -LINUX_EINVAL;
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    struct task_rlimit_state *limits = sched_task_limits(task);
    for (uint32_t resource = 0; resource < LINUX_RLIM_NLIMITS; ++resource) {
        struct linux_rlimit64 *stored = task_rlimit_slot(limits, resource);
        if (!stored) {
            raw_spin_unlock_irqrestore(&scheduler_lock, flags);
            return -LINUX_EINVAL;
        }
        values[resource] = *stored;
    }
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    return 0;
}

/** @copydoc sched_task_rlimit_set */
int sched_task_rlimit_set(struct task_struct *task, uint32_t resource,
                          const struct linux_rlimit64 *value,
                          bool cap_sys_resource,
                          struct linux_rlimit64 *old_value)
{
    if (!task || !value || value->rlim_cur > value->rlim_max)
        return -LINUX_EINVAL;
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    struct linux_rlimit64 *stored = task_rlimit_slot(sched_task_limits(task), resource);
    if (!stored) {
        raw_spin_unlock_irqrestore(&scheduler_lock, flags);
        return -LINUX_EINVAL;
    }
    if (!cap_sys_resource && value->rlim_max > stored->rlim_max) {
        raw_spin_unlock_irqrestore(&scheduler_lock, flags);
        return -LINUX_EPERM;
    }
    if (old_value) *old_value = *stored;
    *stored = *value;
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    return 0;
}

/**
 * @brief Allocate an unused PID above the initial child reaper, or zero on exhaustion.
 */
uint32_t task_allocate_pid(void)
{
    uint32_t upper = READ_ONCE(pid_max);
    uint32_t lower = next_pid > RESERVED_PIDS ? RESERVED_PIDS : 2;
    for (uint32_t attempt = lower; attempt < upper; ++attempt) {
        if (next_pid < lower || next_pid >= upper) next_pid = lower;
        uint32_t candidate = next_pid++;
        uint32_t used = 0;
        for (uint32_t i = 0; i < task_count; ++i) {
            if (tasks[i] && tasks[i]->pid == candidate) {
                used = 1;
                break;
            }
        }
        if (!used) {
            proc_last_pid = candidate;
            return candidate;
        }
    }
    return 0;
}

/**
 * @brief Recycle a fully retired task or allocate a stable zeroed task record.
 * @return Borrowed unpublished task slot, or NULL on allocation/size failure.
 * Caller holds scheduler_lock. Retires old PID identities before reuse so held
 * proc inodes cannot retarget. Preserves recycled thread CPU time on its still
 * published group leader; releases no filesystem or device resources here.
 * Recycling releases the old task's user and UTS namespace references.
 */
struct task_struct *alloc_task_slot(void)
{
    for (uint32_t i = 0; i < task_count; ++i) {
        if (tasks[i] && tasks[i]->state == TASK_EXITED &&
            tasks[i]->running_cpu == SCHED_CPU_NONE &&
            (tasks[i]->flags & TASK_FLAG_RESOURCES_RELEASED) &&
            !tasks[i]->ptrace_tracer_pid &&
            !thread_group_pending(sched_task_tgid(tasks[i]), tasks[i]) &&
            (!(tasks[i]->flags & TASK_FLAG_WAITABLE_CHILD) || tasks[i]->parent_pid == 0)) {
            cpu_accounting_retire_thread(tasks[i]);
            task_release_limits(tasks[i]);
            fair_forget(tasks[i]);
            sched_task_identity_detach(tasks[i]);
            put_user_ns(tasks[i]->user_ns);
            tasks[i]->user_ns = NULL;
            put_pid_ns(tasks[i]->pid_ns);
            tasks[i]->pid_ns = NULL;
            tasks[i]->pid_map_count = 0;
            struct sched_task_object *object = (struct sched_task_object *)tasks[i];
            object->futex_exit = (struct futex_exit_cursor){0};
            object->exec_prepared = NULL;
            object->socket_stage = NULL;
            object->oom_adjustment = object->oom_minimum = 0;
            object->oom_victim_epoch = 0;
            object->pressure_address = object->pressure_free = 0;
            object->pressure_stall_tick = 0;
            object->pressure_cause = object->pressure_stalls = 0;
            object->pressure_storage_generation = 0;
            object->memcg_high = (struct memcg_high_work){0};
            object->pressure_fault_cr3 = object->pressure_fault_rip = 0;
            object->pressure_fault_pages[0] = object->pressure_fault_pages[1] = 0;
            object->pressure_fault_pages[2] = object->pressure_fault_pages[3] = 0;
            object->pressure_fault_cursor[0] = object->pressure_fault_cursor[1] = (struct pressure_cursor){0};
#ifdef CONFIG_SWAP
            object->pressure_headroom = (struct pressure_headroom_state){0};
            object->fork_cow_reclaim = (struct fork_cow_reclaim_state){0};
#endif
            object->event_fault_active = false;
            task_zero(tasks[i]);
            return tasks[i];
        }
    }

    if (task_count == task_capacity) {
        uint32_t new_capacity = task_capacity ? task_capacity * 2u : SCHED_TASK_MAX;
        struct task_struct **replacement;
        if (new_capacity < task_capacity || new_capacity > UINT32_MAX / sizeof(*tasks)) {

            return NULL;
        }
        uint32_t words = FAIR_CANDIDATE_WORDS(new_capacity);
        replacement = (struct task_struct **)kernel_malloc(
            (size_t)new_capacity * sizeof(*replacement) + (size_t)words * sizeof(uint64_t));
        if (!replacement) {

            return NULL;
        }
        for (uint32_t i = 0; i < new_capacity; ++i) {
            replacement[i] = i < task_count ? tasks[i] : NULL;
        }
        uint64_t *candidates = (uint64_t *)(replacement + new_capacity);
        uint32_t used_words = fair_candidates ? FAIR_CANDIDATE_WORDS(task_count) : 0;
        for (uint32_t i = 0; i < words; ++i)
            candidates[i] = i < used_words ? fair_candidates[i] : 0;
        if (tasks) {
            kernel_free(tasks);
        }
        tasks = replacement;
        fair_candidates = candidates;
        task_capacity = new_capacity;
    }

    struct sched_task_object *object = task_count ?
        (struct sched_task_object *)kernel_malloc_accounted(sizeof(*object)) : &init_task_storage;
    if (!object) {

        return NULL;
    }
    tasks[task_count] = &object->task;
    object->fair_slot = task_count;
    object->futex_exit = (struct futex_exit_cursor){0};
    object->exec_prepared = NULL;
    object->socket_stage = NULL;
    object->oom_adjustment = object->oom_minimum = 0;
    object->oom_victim_epoch = 0;
    object->pressure_address = object->pressure_free = 0;
    object->pressure_stall_tick = 0;
    object->pressure_cause = object->pressure_stalls = 0;
    object->pressure_storage_generation = 0;
    object->memcg_high = (struct memcg_high_work){0};
    object->pressure_fault_cr3 = object->pressure_fault_rip = 0;
    object->pressure_fault_pages[0] = object->pressure_fault_pages[1] = 0;
    object->pressure_fault_pages[2] = object->pressure_fault_pages[3] = 0;
    object->pressure_fault_cursor[0] = object->pressure_fault_cursor[1] = (struct pressure_cursor){0};
#ifdef CONFIG_SWAP
    object->fork_cow_reclaim = (struct fork_cow_reclaim_state){0};
#endif
    object->event_fault_active = false;
    task_zero(tasks[task_count]);
    return tasks[task_count++];
}

/** @brief Borrow the unreleased task's preallocated robust-exit cursor.
 * @param task Task object, nullable. @return Private cursor or NULL.
 */
struct futex_exit_cursor *sched_futex_exit_cursor(struct task_struct *task)
{
    return task ? &((struct sched_task_object *)task)->futex_exit : NULL;
}

/** @brief Transfer a prepared image into an armed task continuation.
 * @param task Execution-owned task. @param prepared Owned image.
 * @return True on transfer; false leaves ownership with the caller.
 */
bool sched_exec_stage(struct task_struct *task, struct task_struct *prepared)
{
    if (!task || !prepared || !task->lookup_scope.armed) return false;
    struct sched_task_object *object = (struct sched_task_object *)task;
    if (object->exec_prepared) return false;
    object->exec_prepared = prepared;
    return true;
}

/** @brief Borrow a task's committed prepared image without detaching it.
 * @param task Owner, nullable. @return Prepared image or NULL.
 */
struct task_struct *sched_exec_staged(const struct task_struct *task)
{ return task ? ((const struct sched_task_object *)task)->exec_prepared : NULL; }

/** @brief Detach a prepared image for one commit or cancellation.
 * @param task Owner, nullable. @return Transferred image or NULL.
 */
struct task_struct *sched_exec_take(struct task_struct *task)
{
    if (!task) return NULL;
    struct sched_task_object *object = (struct sched_task_object *)task;
    struct task_struct *prepared = object->exec_prepared;
    object->exec_prepared = NULL;
    return prepared;
}

/** @brief Borrow a task-owned socket stage. @param task Owner, nullable.
 * @return Current stage or NULL; no ownership transfer.
 */
struct socket_send_stage *sched_socket_stage(const struct task_struct *task)
{ return task ? ((const struct sched_task_object *)task)->socket_stage : NULL; }

/** @brief Install a socket stage only into an empty task slot.
 * @param task Owner. @param stage Caller-owned stage. @return True on transfer.
 */
bool sched_socket_stage_set(struct task_struct *task, struct socket_send_stage *stage)
{
    if (!task || !stage) return false;
    struct sched_task_object *object=(struct sched_task_object *)task;
    if (object->socket_stage) return false;
    object->socket_stage=stage;return true;
}

/** @brief Detach socket stage ownership for completion or cancellation.
 * @param task Owner, nullable. @return Transferred stage or NULL.
 */
struct socket_send_stage *sched_socket_stage_take(struct task_struct *task)
{
    if (!task) return NULL;
    struct sched_task_object *object=(struct sched_task_object *)task;
    struct socket_send_stage *stage=object->socket_stage;
    object->socket_stage=NULL;return stage;
}

/**
 * @brief Allocate a stopped kernel task retaining a real stack and fixed CPU.
 * @param name Task name. @param entry Kernel entry identity. @param low Stack start.
 * @param top Exclusive stack top. @param cpu Bound discovered CPU.
 * @return Stable task or NULL. Caller holds execution ownership; the retained
 * stack and record are released only after their owning thread has joined.
 */
struct task_struct *sched_create_kernel_task(const char *name,uint64_t entry,uint64_t low,uint64_t top,uint32_t cpu)
{
    struct pid *identity=sched_task_identity_prepare();
    if(!identity)return NULL;
    uint64_t lock_flags;
    raw_spin_lock_irqsave(&scheduler_lock, lock_flags);
    struct task_struct *task = alloc_task_slot();
    uint32_t pid;
    if (!task) {
        raw_spin_unlock_irqrestore(&scheduler_lock, lock_flags);
        sched_task_identity_put(identity);
        return NULL;
    }
    pid = task_allocate_pid();
    if (!pid) {
        task_zero(task);
        task->state = TASK_EXITED;
        raw_spin_unlock_irqrestore(&scheduler_lock, lock_flags);
        sched_task_identity_put(identity);
        return NULL;
    }
    task_zero(task);
    task->nsproxy = &init_nsproxy;
    get_nsproxy(task->nsproxy);
    task->pid = pid;
    task->start_uptime_ms = time_uptime_ms();
    task->parent_pid = 0;
    task->process_group = 0;
    task->process_session = 0;
    task_copy_name(task, name);
    task->entry = entry;
    task->stack_top = top;
    task->stack_low = low;
    task->wake_tick = 0;
    task->affinity_mask = 1ULL << cpu;
    task->pending_signals = 0;
    task_init_limits(task);
    (*sched_task_umask(task)) = 022;
    task->exit_code = 0;
    task->image = NULL;
    task->image_len = 0;
    for (size_t i = 0; i < sizeof((*sched_task_as(task))); ++i) {
        ((uint8_t *)sched_task_as(task))[i] = 0;
    }
    for (size_t i = 0; i < sizeof(task->frame); ++i) {
        ((uint8_t *)&task->frame)[i] = 0;
    }
    task->state = TASK_BLOCKED;
    task->running_cpu = SCHED_CPU_NONE;
    task->kind = TASK_KIND_KERNEL;
    task->flags = 0;
    task_clear_identity(task);
    task_copy_cwd(task, "/");
    sched_task_identity_bind(task,identity);
    sched_request_reschedule_all_online();
    console_debug("[reliefnt] task pid=%u name=%s entry=0x%llx\n",
                   task->pid, task->name, (unsigned long long)task->entry);
    ++proc_created;
    raw_spin_unlock_irqrestore(&scheduler_lock, lock_flags);
    return task;
}

/**
 * @brief Allocate a user task, build its address space and stack, and inherit cwd/identity from parent.
 * @param name Borrowed NUL-terminated task name. @param entry User entry address.
 * @param stack_top Initial exclusive stack top. @param parent_pid Inheriting parent.
 * @param flags Initial task flags. @return Prepared PID or negative errno.
 * Prepares the address space and PID identity but neither charges cgroups nor
 * makes the task runnable. Execution ownership required through final publication.
 * The prepared child retains the parent's owning user namespace.
 */
int64_t sched_create_user_task(const char *name, uint64_t entry, uint64_t stack_top,
                                uint32_t parent_pid, uint32_t flags)
{
    struct pid *identity = sched_task_identity_prepare();
    if (!identity) return -LINUX_ENOMEM;
    uint64_t lock_flags;
    raw_spin_lock_irqsave(&scheduler_lock, lock_flags);
    struct task_struct *real_parent = parent_pid ? sched_find(parent_pid) : NULL;
    if (task_nproc_denied_locked(real_parent)) {
        raw_spin_unlock_irqrestore(&scheduler_lock, lock_flags);
        sched_task_identity_put(identity);
        return -LINUX_EAGAIN;
    }
    struct task_struct *task = alloc_task_slot();
    uint32_t pid;
    if (!task) {
        raw_spin_unlock_irqrestore(&scheduler_lock, lock_flags);
        sched_task_identity_put(identity);
        return -LINUX_ENOMEM;
    }
    /* Reserve the initial namespace's child reaper before initcalls can
     * start worker threads. Only the parentless init image consumes PID 1. */
    if (!parent_pid && !sched_find(1)) {
        pid = 1;
        if (!proc_last_pid) proc_last_pid = pid;
    } else pid = task_allocate_pid();
    if (!pid) {
        task_zero(task);
        task->state = TASK_EXITED;
        raw_spin_unlock_irqrestore(&scheduler_lock, lock_flags);
        sched_task_identity_put(identity);
        return -LINUX_ENOMEM;
    }
    task_zero(task);
    task->pid = pid;
    task->start_uptime_ms = time_uptime_ms();
    task->parent_pid = real_parent ? sched_task_tgid(real_parent) : parent_pid;
    task->pdeath_parent_pid = parent_pid;
    task->parent_exit_signal = 17;
    task->process_group = task->pid;
    task->process_session = task->pid;
    task_copy_name(task, name);
    task->entry = entry;
    task->stack_top = stack_top;
    task->stack_low = stack_top >= (uint64_t)RELIEFNT_USER_STACK_PAGES * 4096ULL ?
                      stack_top - (uint64_t)RELIEFNT_USER_STACK_PAGES * 4096ULL : 0;
    task->wake_tick = 0;
    task->affinity_mask = sched_all_cpu_mask();
    task->pending_signals = 0;
    task_init_limits(task);
    (*sched_task_umask(task)) = 022;
    task->exit_code = 0;
    task->image = NULL;
    task->image_len = 0;
    if (!address_space_create(sched_task_as(task)) ||
        !address_space_map_user_stack(sched_task_as(task), stack_top)) {
        address_space_destroy(sched_task_as(task));
        task_copy_name(task, "failed");
        task->entry = 0;
        task->stack_top = 0;
        task->image = NULL;
        task->image_len = 0;
        task->state = TASK_EXITED;
        task->flags = TASK_FLAG_RESOURCES_RELEASED;
        raw_spin_unlock_irqrestore(&scheduler_lock, lock_flags);
        sched_task_identity_put(identity);
        return -LINUX_ENOMEM;
    }
    task->frame.rip = entry;
    task->frame.cs = RELIEFNT_USER_CS;
    task->frame.rflags = 0x202;
    task->frame.rsp = stack_top;
    task->frame.ss = RELIEFNT_USER_DS;
    arch_fpu_task_init(sched_task_fpu_state(task));
    /* Keep a newly allocated user task off the run queue until its creator
     * has attached the executable metadata and launch arguments. */
    task->state = TASK_BLOCKED;
    task->running_cpu = SCHED_CPU_NONE;
    task->kind = TASK_KIND_USER;
    task->flags = flags | TASK_FLAG_LAUNCH_PREPARING;
    int pid_ns_rc = pid_namespace_assign_task_locked(task, real_parent,
        real_parent && real_parent->nsproxy ? real_parent->nsproxy->pid_ns_for_children : NULL, false);
    if (pid_ns_rc) {
        address_space_destroy(sched_task_as(task));
        pid_namespace_unassign_task_locked(task);
        put_pid_ns(task->pid_ns);
        task->pid_ns = NULL;
        task->pid_map_count = 0;
        task->pid = 0;
        task->state = TASK_EXITED;
        task->flags = TASK_FLAG_RESOURCES_RELEASED;
        raw_spin_unlock_irqrestore(&scheduler_lock, lock_flags);
        sched_task_identity_put(identity);
        return pid_ns_rc;
    }
    task->nsproxy = real_parent && real_parent->nsproxy ? real_parent->nsproxy : &init_nsproxy;
    get_nsproxy(task->nsproxy);
    sched_task_identity_bind(task, identity);
    task_clear_identity(task);
    task_copy_cwd(task, "/");
    if (!parent_pid) {
        /* Initial user task starts with Linux's initial root capability set. */
        task->cap_permitted = task->cap_effective = (UINT64_C(1) << (CAP_LAST_CAP + 1)) - 1;
    }
    if (parent_pid) {
        struct task_struct *parent = sched_find(parent_pid);
        if (parent) {
            sched_oom_policy_inherit(task, parent);
            task_copy_cwd(task, sched_task_cwd(parent));
            task_copy_identity_from_parent(task, parent);
#ifdef CONFIG_SECCOMP_FILTER
            seccomp_inherit(task, parent);
#endif
            landlock_inherit(task, parent);
            task_inherit_sched(task, parent);
            task->limits = *sched_task_limits(parent);
            task->limits.references = 1;
            task->limits.cpu_ticks = 0;
            (*sched_task_umask(task)) = (*sched_task_umask(parent));
            task->process_group = parent->process_group;
            task->process_session = parent->process_session;
            task->affinity_mask = parent->affinity_mask;
        }
    }
    console_debug("[reliefnt] task pid=%u ppid=%u name=%s user entry=0x%llx stack=0x%llx flags=0x%x\n",
                   task->pid,
                   task->parent_pid,
                   task->name,
                   (unsigned long long)task->entry,
                   (unsigned long long)task->stack_top,
                   task->flags);
    raw_spin_unlock_irqrestore(&scheduler_lock, lock_flags);
    task->files = alloc_files();
    task->signal = copy_signal(real_parent, false);
    if (!task->files || !task->signal) {
        sched_exit(pid, 127);
        return -LINUX_ENOMEM;
    }
    if (!task_pgrp(task)) task->signal->pids[PIDTYPE_PGID] = get_pid(task_pid(task));
    if (!task_session(task)) task->signal->pids[PIDTYPE_SID] = get_pid(task_pid(task));
    /* The task is still unpublished to its caller; prepare the root identity
     * after dropping scheduler_lock. Reclaim can use its reserve fallback if
     * the ordinary heap is already exhausted here. */
    uint64_t generation;
    (void)mm_context_ensure_generation(sched_task_as(task), &generation);
    return task->pid;
}

/** @brief Admit a fully prepared launch and make it runnable in one transaction.
 * @param pid Prepared task's PID. @return Zero, -ESRCH or -EAGAIN on quota denial.
 * Caller owns execution and must retire the still uncharged task on failure.
 * Inherit cgroup membership only from a published, live user parent.
 */
int sched_publish_user_task(uint32_t pid)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    struct task_struct *task = pid ? sched_find(pid) : NULL;
    int rc = -LINUX_ESRCH;
    if (task && task->state != TASK_EXITED && (task->flags & TASK_FLAG_LAUNCH_PREPARING)) {
        const struct task_struct *parent = task->pdeath_parent_pid ? sched_find(task->pdeath_parent_pid) : NULL;
        if (parent && (parent->kind != TASK_KIND_USER || parent->state == TASK_EXITED ||
                       (parent->flags & TASK_FLAG_LAUNCH_PREPARING))) parent = NULL;
        if (cgroup2_fork_allowed && !cgroup2_fork_allowed(parent)) rc = -LINUX_EAGAIN;
        else {
            if (cgroup2_fork_commit) cgroup2_fork_commit(task, parent);
            task->flags &= ~TASK_FLAG_LAUNCH_PREPARING;
            sched_task_set_state_locked(task, TASK_READY);
            ++proc_created;
            sched_request_reschedule_for_wake(task);
            rc = 0;
        }
    }
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    if (cgroup2_kick) cgroup2_kick();
    return rc;
}

/** @brief Choose a living reaper thread, preferring the process leader.
 * @param leader Borrowed process leader, nullable.
 * @return Borrowed live member, or NULL. Caller holds scheduler_lock.
 * Already exited threads awaiting remote CPU or resource retirement cannot reap.
 */
static const struct task_struct *sched_live_reaper_thread_locked(const struct task_struct *leader)
{
    if (!leader || leader->kind != TASK_KIND_USER ||
        (leader->flags & TASK_FLAG_LAUNCH_PREPARING)) return NULL;
    if (leader->state != TASK_EXITED) return leader;
    for (uint32_t i = 0; i < task_count; ++i) {
        const struct task_struct *member = tasks[i];
        if (member->pid && member->state != TASK_EXITED && sched_task_tgid(member) == leader->pid)
            return member;
    }
    return NULL;
}

/** @brief Choose the nearest live ancestor subreaper, otherwise PID 1.
 * @param exiting Task in a process that has no living thread.
 * @return Borrowed live reaper thread, or NULL before init exists.
 * Caller holds scheduler_lock; the current kernel has one PID namespace.
 */
static const struct task_struct *sched_ancestor_reaper_locked(const struct task_struct *exiting)
{
    uint32_t ancestor_pid = exiting->parent_pid;
    for (uint32_t depth = 0; ancestor_pid > 1 && depth < task_count; ++depth) {
        const struct task_struct *ancestor = sched_find(ancestor_pid);
        if (!ancestor) break;
        if (pid_namespace_tgid_nr(ancestor, exiting->pid_ns) &&
            __atomic_load_n(&ancestor->child_subreaper, __ATOMIC_RELAXED)) {
            const struct task_struct *reaper = sched_live_reaper_thread_locked(ancestor);
            if (reaper) return reaper;
        }
        ancestor_pid = ancestor->parent_pid;
    }
    if (exiting->pid_ns) {
        const struct task_struct *reaper = sched_live_reaper_thread_locked(
            sched_find(exiting->pid_ns->child_reaper_pid));
        return reaper && pid_namespace_tgid_nr(reaper, exiting->pid_ns) == 1 ? reaper : NULL;
    }
    return sched_live_reaper_thread_locked(sched_find(1));
}

/** @brief Update process and creating-thread parent links after a first exit.
 * @param exiting Just-exited task, still retained in the task table.
 * Caller holds scheduler_lock. A live sibling retains process parentage.
 * A fully adopted zombie is notified under the same lock as its new parent
 * assignment, so a later reaper exit cannot redirect a stale signal.
 */
static void sched_reparent_on_exit_locked(const struct task_struct *exiting)
{
    uint32_t tgid = sched_task_tgid(exiting);
    const struct task_struct *leader = exiting->pid == tgid ? exiting : sched_find(tgid);
    const struct task_struct *sibling = sched_live_reaper_thread_locked(leader);
    const struct task_struct *reaper = sibling;
    bool resolved = sibling != NULL;
    if (!sibling) {
        const struct task_struct *old_parent = sched_find(exiting->parent_pid);
        if (old_parent && old_parent->process_group != exiting->process_group &&
            old_parent->process_session == exiting->process_session)
            sched_mark_orphaned_group(exiting->process_group);
    }
    for (uint32_t i = 0; i < task_count; ++i) {
        struct task_struct *child = tasks[i];
        if (!child->pid) continue;
        bool lost_thread = child->pdeath_parent_pid == exiting->pid;
        bool lost_process = !sibling && child->parent_pid == tgid;
        if (!lost_thread && !lost_process) continue;
        if (!resolved) {
            reaper = sched_ancestor_reaper_locked(exiting);
            resolved = true;
        }
        if (lost_thread) {
            if (child->pdeath_signal) child->flags |= TASK_FLAG_PDEATH_NOTIFY;
            child->pdeath_parent_pid = reaper ? reaper->pid : 0;
        }
        if (!lost_process) continue;
        child->parent_pid = reaper ? sched_task_tgid(reaper) : 0;
        if (!reaper) {
            child->flags &= ~TASK_FLAG_WAITABLE_CHILD;
            if (child->state == TASK_EXITED && cgroup2_task_reap) cgroup2_task_reap(child);
        } else if (child->pid == sched_task_tgid(child) &&
                   !(child->flags & TASK_FLAG_LAUNCH_PREPARING)) {
            child->parent_exit_signal = 17; /* SIGCHLD */
            child->parent_exit_notified = 0;
            child->flags |= TASK_FLAG_WAITABLE_CHILD;
            if (child->flags & TASK_FLAG_RESOURCES_RELEASED) sched_notify_parent_exit_locked(child);
            if (child->state == TASK_STOPPED && child->running_cpu == SCHED_CPU_NONE)
                sched_child_wait_notify_locked(child);
        }
        /* The new parent may still connect a stopped group to its session. */
        if (child->process_session == exiting->process_session &&
            child->process_group != exiting->process_group)
            sched_mark_orphaned_group(child->process_group);
    }
}

/** @copydoc sched_ptrace_unlink_locked */
void sched_ptrace_unlink_locked(struct task_struct *tracee)
{
    bool resume = tracee->ptrace_stopped && tracee->state == TASK_STOPPED;
    if (tracee->ptrace_tracer_pid) sched_child_wait_notify_locked(tracee);
    if (tracee->ptrace_signal_stopped && !tracee->ptrace_exit_pending)
        tracee->ptrace_signal_ready = true;
    tracee->ptrace_signal_stopped = false;
    tracee->ptrace_tracer_pid = 0;
    tracee->ptrace_options = 0;
    tracee->ptrace_event = 0;
    tracee->ptrace_event_message = 0;
    tracee->ptrace_vfork_done_pid = 0;
    tracee->ptrace_wait_syscall_exit = false;
    tracee->ptrace_seized = false;
    tracee->ptrace_stopped = false;
    tracee->ptrace_syscall = false;
    tracee->ptrace_stop_syscall = false;
    tracee->ptrace_entry_resume = false;
    if (tracee->ptrace_stop_syscall_entry) tracee->frame.rax = tracee->ptrace_orig_rax;
    tracee->ptrace_stop_syscall_entry = false;
    if (tracee->ptrace_single_step || resume) tracee->frame.rflags &= ~(1ULL << 8);
    tracee->ptrace_single_step = false;
    __builtin_memset(tracee->ptrace_debug_address, 0, sizeof(tracee->ptrace_debug_address));
    tracee->ptrace_dr6 = tracee->ptrace_dr7 = 0;
    if (resume) {
        tracee->child_event = TASK_CHILD_EVENT_NONE;
        tracee->stop_signal = 0;
        tracee->wake_tick = 0;
        sched_task_set_state_locked(tracee, tracee->vfork_child || tracee->ptrace_exit_pending
            ? TASK_BLOCKED : TASK_READY);
        sched_request_reschedule_for_wake(tracee);
    }
    if (tracee->state == TASK_EXITED && (tracee->flags & TASK_FLAG_RESOURCES_RELEASED))
        sched_notify_parent_exit_locked(tracee);
}

/** @brief Remove a departing tracer thread's relationships and queue EXITKILL.
 * @param tracer_pid Internal TID of the exiting tracer under scheduler_lock.
 * SIGKILL is allocation-free. Queue it with the relationship still pinned;
 * the next scheduler boundary performs group exit outside scheduler_lock.
 */
static void sched_ptrace_tracer_exit_locked(uint32_t tracer_pid)
{
    for (uint32_t i = 0; i < task_count; ++i) {
        struct task_struct *tracee = tasks[i];
        if (!tracee || tracee->ptrace_tracer_pid != tracer_pid) continue;
        bool kill = tracee->state != TASK_EXITED && sched_task_tgid(tracee) != 1 &&
            (tracee->ptrace_options & LINUX_PTRACE_O_EXITKILL);
        if (kill) (void)kernel_signal_enqueue(tracee, true, LINUX_SIGKILL, NULL);
        sched_ptrace_unlink_locked(tracee);
        if (!kill) continue;
        /* A blocked tracee, including a vfork parent, must reach delivery. */
        if (tracee->state == TASK_STOPPED || tracee->state == TASK_BLOCKED) {
            tracee->child_event = TASK_CHILD_EVENT_NONE;
            tracee->stop_signal = 0;
            tracee->wake_tick = 0;
            sched_task_set_state_locked(tracee, TASK_READY);
        }
        sched_request_reschedule_all_online();
    }
}

/**
 * @brief Commit terminal state after the ptrace exit stop has completed.
 * @param pid Task identifier; PID 1 panics and an absent PID has no exit event.
 * @param code Exit status; repeated calls retain the existing status-update and cleanup semantics.
 * The caller must not hold scheduler_lock. Capture a bounded diagnostic under
 * that lock, update cgroup population and parent links once, and defer resource
 * release until the CPU reservation is quiescent.
 */
static void sched_exit_finish(uint32_t pid, uint64_t code)
{
    uint64_t flags;
    bool gpu_owner_quiescent = false;
    bool exit_event = false;
    uint32_t exit_pid = 0;
    uint64_t exit_code = 0;
    char exit_name[SCHED_TASK_NAME_LEN];
    struct task_struct *exiting = NULL;
    struct pid_namespace *shutdown_namespace = NULL;
    if (pid == 1) bugcheck_panic("Attempted to exit PID 1");

    /* Publish the terminal state atomically, but preserve running_cpu until
     * its owner reaches a scheduling boundary.  A remote CPU may still be
     * executing this task's user frame when a terminal/PTY destroys it. */
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    for (uint32_t i = 0; i < task_count; ++i) {
        if (tasks[i]->pid == pid) {
            exiting = tasks[i];
            exit_event = tasks[i]->state != TASK_EXITED;
            if (exit_event) {
                if (cgroup2_task_exit) cgroup2_task_exit(exiting);
                exit_pid = tasks[i]->pid;
                exit_code = code;
                task_copy_identity_text(exit_name, sizeof(exit_name), tasks[i]->name);
            }
            sched_task_set_state_locked(exiting, TASK_EXITED);
            tasks[i]->ptrace_exit_pending = false;
            tasks[i]->ptrace_signal_ready = false;
            tasks[i]->exit_code = code;
            tasks[i]->child_event = TASK_CHILD_EVENT_NONE;
            tasks[i]->stop_signal = 0;
            gpu_owner_quiescent = tasks[i]->running_cpu == SCHED_CPU_NONE;
            break;
        }
    }
    if (exiting && exiting->pid_ns &&
        pid_namespace_tgid_nr(exiting, exiting->pid_ns) == 1 &&
        !thread_group_pending(sched_task_tgid(exiting), exiting))
        shutdown_namespace = get_pid_ns(exiting->pid_ns);
    if (shutdown_namespace && shutdown_namespace->reboot) {
        struct task_struct *leader = sched_find(sched_task_tgid(exiting));
        if (leader) leader->exit_signal = shutdown_namespace->reboot;
        exiting->exit_signal = shutdown_namespace->reboot;
    }
    if (exit_event) {
        sched_reparent_on_exit_locked(exiting);
        sched_ptrace_tracer_exit_locked(exiting->pid);
    }
    if (exiting) {
        /* Detach a dying parent before its task slot can be reused. */
        vfork_parent_exit_locked(exiting);
        /* A remote child may still execute its user frame. Complete only
         * after retirement and the mm_release futex work below. */
    }
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    if (shutdown_namespace) {
        pid_namespace_shutdown(shutdown_namespace, pid);
        put_pid_ns(shutdown_namespace);
    }
    if (cgroup2_kick) cgroup2_kick();
    if (exit_event) {
        console_debug("[reliefnt] scheduler task exited pid=%u name=%s code=%llu\n",
                       exit_pid,
                       exit_name,
                       (unsigned long long)exit_code);
    }
    /* Signal delivery takes scheduler locks itself and may terminate a group. */
    for (uint32_t i = 0; i < task_count; ++i) {
        struct task_struct *task = tasks[i];
        if (task && (task->flags & TASK_FLAG_ORPHAN_NOTIFY)) {
            task->flags &= ~TASK_FLAG_ORPHAN_NOTIFY;
            uint32_t group = task->process_group;
            sched_signal_kernel_group(group, 1);
            sched_signal_kernel_group(group, 18);
        }
        if (task && (task->flags & TASK_FLAG_PDEATH_NOTIFY)) {
            /* Linux group_send_sig_info(pdeath_signal, ..., PIDTYPE_TGID). */
            task->flags &= ~TASK_FLAG_PDEATH_NOTIFY;
            if (task->pdeath_signal)
                sched_signal_user_process(sched_task_tgid(task), (int)task->pdeath_signal);
        }
    }
    if (gpu_owner_quiescent) {
        uint64_t execution_flags;
        kernel_execution_lock_scoped_irqsave(&execution_flags, LOCK_SCOPE_SCHED);
        sched_release_task_resources(exiting);
        kernel_execution_unlock_irqrestore(execution_flags);
    }
}

/** @copydoc sched_exit */
void sched_exit(uint32_t pid, uint64_t code)
{
    if (pid == 1) bugcheck_panic("Attempted to exit PID 1");
    struct task_struct *task = sched_find(pid);
    if (!task || task->state == TASK_EXITED ||
        (!task->ptrace_exit_pending && !(task->ptrace_tracer_pid &&
          (task->ptrace_options & LINUX_PTRACE_O_TRACEEXIT)))) {
        sched_exit_finish(pid, code);
        return;
    }
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    /* Linux do_exit() has already committed its local exit status at this
     * point. SIGKILL releases the stop without replacing that status. */
    if (!task->ptrace_exit_pending || task->exit_signal == LINUX_SIGKILL) {
        if (!task->ptrace_exit_pending) {
            task->exit_code = code;
            task->ptrace_exit_signal = task->exit_signal;
        }
        task->exit_signal = task->ptrace_exit_signal;
        task->ptrace_exit_pending = true;
        task->ptrace_stopped = false;
        task->ptrace_signal_stopped = false;
        task->ptrace_signal_ready = false;
        task->child_event = TASK_CHILD_EVENT_NONE;
        task->stop_signal = 0;
        task->wake_tick = 0;
        task->child_waiting = false;
        task->state = TASK_BLOCKED;
    }
    sched_request_reschedule_all_online();
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
}

/** @brief Advance a traced exit only after its last live CPU frame is saved.
 * @param task Quiescent exiting task retained by outer execution ownership.
 * Completes a core dump before reporting its status, then waits for tracer
 * resumption or detachment. No task resources are released while stopped.
 */
static void sched_ptrace_exit_continue(struct task_struct *task)
{
    if (sched_task_pending(task) & (1ULL << (LINUX_SIGKILL - 1))) {
        kernel_signal_flush(task, false, 1ULL << (LINUX_SIGKILL - 1));
        kernel_signal_flush(task, true, 1ULL << (LINUX_SIGKILL - 1));
        struct task_struct *leader = sched_find(sched_task_tgid(task));
        if (leader) leader->exit_signal = LINUX_SIGKILL;
        sched_exit_group(sched_task_tgid(task), 128 + LINUX_SIGKILL);
    }
    if (task->ptrace_stopped) return;
    if (task->core_dump && coredump_release_ready && !coredump_release_ready(task)) return;
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    uint32_t tracer_pid = ptrace_exit_locked ? ptrace_exit_locked(task) : 0;
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    if (tracer_pid) {
        if (ptrace_notify_stop) ptrace_notify_stop(tracer_pid);
    } else sched_exit_finish(task->pid, task->exit_code);
}

/**
 * @brief Release private queued signals and shared signals only after the last thread retires.
 * @param task Exited, quiescent task under the kernel execution lock.
 */
static void sched_release_task_signals(struct task_struct *task)
{
    kernel_signal_flush(task, false, UINT64_MAX);
    if (!thread_group_pending(sched_task_tgid(task), task)) {
        sched_timer_clear(task);
        sched_cpu_itimers_exit(task);
        kernel_signal_flush(task, true, UINT64_MAX);
    }
}

/**
 * @brief Release a quiescent user's owned resources once, including root/cwd.
 * @param task Non-running task under execution ownership, or NULL.
 * Drains pending I/O before releasing OFDs, mappings and filesystem paths;
 * CLONE_FS paths retire only at the final shared holder. Backend cleanup can
 * perform I/O, so the caller must not hold scheduler_lock across this call.
 * Successful release invalidates bounded OOM holder eligibility snapshots.
 * Nonwaitable tasks release their cgroup pin only after final CPU settlement.
 */
void sched_release_task_resources(struct task_struct *task)
{
    if (!task || task->kind != TASK_KIND_USER || task->state != TASK_EXITED ||
        task->running_cpu != SCHED_CPU_NONE ||
        (task->flags & TASK_FLAG_RESOURCES_RELEASED)) {
        return;
    }
#ifdef CONFIG_SWAP
    /* Recursive exit callers cannot perform a page transaction. The task slot
     * and its shared MM remain owned until an outer scheduler poll finishes. */
    if (!kernel_execution_is_outermost()) return;
    ((struct sched_task_object *)task)->fork_cow_reclaim = (struct fork_cow_reclaim_state){0};
#endif
    if (task->core_dump && coredump_release_ready && !coredump_release_ready(task)) return;
    if (cgroup2_task_reap) {
        uint64_t cgroup_flags;
        raw_spin_lock_irqsave(&scheduler_lock, cgroup_flags);
        if (!(task->flags & TASK_FLAG_WAITABLE_CHILD) || !task->parent_pid)
            cgroup2_task_reap(task);
        raw_spin_unlock_irqrestore(&scheduler_lock, cgroup_flags);
        if (cgroup2_kick) cgroup2_kick();
    }
    storage_drain_task_io(task->pid);
#ifdef CONFIG_SWAP
    if(memory_headroom_cancel)memory_headroom_cancel(task);
    userland_exec_cancel(task);
    int futex_result = futex_task_exit_step(task);
    if (futex_result != 1) return;
#endif
    syscall_record_lock_cancel(task);
    if (task->waiting_queue) kernel_wait_queue_remove(task->waiting_queue, task);
    task_socket_cancel_receive(task);
    task_release_syscall_file(task);
    task_sysv_sem_exit(task);
#ifndef CONFIG_SWAP
    futex_exit_release(task);
#endif
    /* Linux mm_release clears child_tid and releases robust futexes before
     * vfork completion. This task can no longer touch the parent's memory. */
    if (task->vfork_parent || task->vfork_child) {
        uint64_t vfork_flags;
        raw_spin_lock_irqsave(&scheduler_lock, vfork_flags);
        vfork_parent_exit_locked(task);
        uint32_t tracer_pid = vfork_child_done_locked(task);
        raw_spin_unlock_irqrestore(&scheduler_lock, vfork_flags);
        if (ptrace_notify_stop) ptrace_notify_stop(tracer_pid);
    }
    sched_release_task_signals(task);
#ifdef CONFIG_SECCOMP_FILTER
    seccomp_release(task);
#endif
    landlock_release(task);
    if (!thread_group_pending(sched_task_tgid(task), task))
        tty_exit_session(task);
    syscall_release_task_files(task);
    task_groups_release(task);
    if (!task->shared_mm || __atomic_sub_fetch(&task->shared_mm->references, 1, __ATOMIC_SEQ_CST) == 0) {
        address_space_destroy(sched_task_as(task));
        sched_task_vma_release(task);
        if (task->shared_mm) kernel_free(task->shared_mm);
    }
    task->shared_mm = NULL;
    task->address_space = (struct task_address_space_state){0};
    sched_task_fs_release(task);
    exit_task_namespaces(task);
    if (task->shared_sighand && __atomic_sub_fetch(&task->shared_sighand->references, 1, __ATOMIC_SEQ_CST) == 0)
        kernel_free(task->shared_sighand);
    task->shared_sighand = NULL;
    kernel_free(task->exec_argv); kernel_free(task->exec_envp); kernel_free(task->exec_data);
    task->exec_argv = task->exec_envp = NULL;
    task->exec_data = NULL;
    task->exec_argc = task->exec_envc = task->exec_data_len = 0;
    task->flags |= TASK_FLAG_RESOURCES_RELEASED;
    if (sched_oom_membership_changed) sched_oom_membership_changed();
    void (*notify)(void) = __atomic_load_n(&memory_release_notify, __ATOMIC_ACQUIRE);
    if (notify) notify();
    put_signal_struct(task->signal);
    task->signal = NULL;
    sched_notify_parent_exit(task);
    /* A process pidfd is also released by the last sibling's exit, even if
     * the leader exited earlier. Notify outside scheduler_lock: waking the
     * shared poll queue takes that lock to make the waiters runnable. */
    struct task_struct *leader = sched_find(sched_task_tgid(task));
    if (sched_task_pidfd_watched(task) ||
        (leader && leader != task && leader->state == TASK_EXITED &&
         sched_task_pidfd_watched(leader) && !thread_group_pending(leader->pid, leader)))
        kernel_poll_readiness_notify();
}

/** @brief Advance a bounded number of quiescent deferred task cleanups.
 * @param budget Maximum task slots examined, zero a no-op. The unreleased
 * task owns its MM until completion; callers provide outer writer ownership.
 */
void sched_cleanup_poll(uint32_t budget)
{
    static uint32_t cursor;
    if (!kernel_execution_is_outermost() || !task_count) return;
    if (budget > task_count) budget = task_count;
    while (budget--) {
        if (cursor >= task_count) cursor = 0;
        struct task_struct *task = tasks[cursor++];
        if (task && task->ptrace_exit_pending && task->running_cpu == SCHED_CPU_NONE) {
            sched_ptrace_exit_continue(task);
            continue;
        }
        if (task && task->kind == TASK_KIND_USER && task->state == TASK_EXITED &&
            task->running_cpu == SCHED_CPU_NONE &&
            !(task->flags & (TASK_FLAG_RESOURCES_RELEASED | TASK_FLAG_REAP_IN_PROGRESS))) {
            sched_release_task_resources(task);
            break;
        }
    }
}

void sched_exit_group(uint32_t tgid, uint64_t code)
{
    struct task_struct *leader = sched_find(tgid);
    uint32_t signal = leader ? leader->exit_signal : 0;
    for (uint32_t i = 0; i < task_count; ++i) {
        struct task_struct *task = tasks[i];
        if (task && sched_task_tgid(task) == tgid && task->state != TASK_EXITED) {
            task->exit_signal = signal;
            sched_exit(task->pid, code);
        } else if (task && task->pid == tgid) task->exit_code = code;
    }
}

int pid_max = PID_MAX_DEFAULT;
int pid_max_min = RESERVED_PIDS + 1;
int pid_max_max = PID_MAX_LIMIT;

#ifdef CONFIG_PROC_SYSCTL
static struct ctl_table pid_sysctls[] = {
    { .procname = "pid_max", .mode = 0644, .data = &pid_max, .maxlen = sizeof(pid_max),
      .proc_handler = proc_dointvec_minmax, .extra1 = &pid_max_min, .extra2 = &pid_max_max },
};
#endif

static int __init pid_sysctl_init(void)
{
    int cpus = num_possible_cpus();
    if (cpus * PIDS_PER_CPU_DEFAULT > pid_max)
        pid_max = cpus * PIDS_PER_CPU_DEFAULT;
    if (pid_max > pid_max_max) pid_max = pid_max_max;
    if (cpus * PIDS_PER_CPU_MIN > pid_max_min) pid_max_min = cpus * PIDS_PER_CPU_MIN;
#ifdef CONFIG_PROC_SYSCTL
    register_sysctl_init("kernel", pid_sysctls);
#endif
    return 0;
}
subsys_initcall(pid_sysctl_init);
