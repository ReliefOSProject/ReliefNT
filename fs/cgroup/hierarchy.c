/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/proc_ns.h>
#include <linux/spinlock.h>
#include "internal.h"
#include <reliefnt/deferred.h>
#include <linux/futex.h>
#include <reliefnt/heap.h>
#include <reliefnt/mount.h>
#include <reliefnt/memory_pressure.h>
#include <reliefnt/time.h>
#include <linux/pid_namespace.h>
#include <reliefnt/proc_stats.h>
#include <reliefnt/sched.h>
#include <reliefnt/text_stream.h>
#include <linux/user_namespace.h>
#include <reliefnt/wait.h>
#include <linux/errno.h>
#include <linux/signal.h>

#define CGROUP_INDEX_BUCKETS 256u
#define CGROUP_FILE_BIT(file) (1u << (file))
#define CGROUP_PIDS_EVENT_BITS (CGROUP_FILE_BIT(CG_PIDS_EVENTS) | CGROUP_FILE_BIT(CG_PIDS_LOCAL))
#define MEMORY_HIGH_BATCH_BYTES (32u * MEMCG_PAGE_SIZE)

struct cgroup cgroup_root = {.id=1,.refs=1,.linked=true,.mode={0755,0,0},
    .cpu_quota_usec=CGROUP_PIDS_UNLIMITED,.cpu_period_usec=100000,
    .memory_high_bytes=CGROUP_PIDS_UNLIMITED,.memory_max_bytes=CGROUP_PIDS_UNLIMITED,
    .memory_swap_max_bytes=CGROUP_PIDS_UNLIMITED};
static struct cgroup *index[CGROUP_INDEX_BUCKETS];
static uint32_t last_id = 1;
static struct cgroup *work_head, **work_tail = &work_head;
static bool work_pending;
DEFINE_RAW_SPINLOCK(cgroup_account_lock);

_Static_assert(_Alignof(struct cgroup) > MEMCG_KIND_MASK, "page charge tag alignment");
_Static_assert(MEMCG_KIND_COUNT <= MEMCG_KIND_MASK + 1, "page charge tag capacity");
_Static_assert(CG_FILE_COUNT <= 30, "cgroup control events must not overlap reclaim work");

/** @brief Find one group, including unlinked but retained identities. */
struct cgroup *cgroup_find(uint32_t id)
{
    if (id == cgroup_root.id) return &cgroup_root;
    for (struct cgroup *g = index[id % CGROUP_INDEX_BUCKETS]; g; g = g->index_next)
        if (g->id == id) return g;
    return NULL;
}

/** @brief Coalesce a group's work without allocation or a scheduler wakeup. */
static void queue_account_locked(struct cgroup *g, uint32_t bits)
{
    g->pending |= bits;
    if (g->queued) return;
    g->queued = true;
    *work_tail = g;
    work_tail = &g->work_next;
    __atomic_store_n(&work_pending, true, __ATOMIC_RELEASE);
}

static void queue_locked(struct cgroup *g, uint32_t bits)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&cgroup_account_lock, flags);
    queue_account_locked(g, bits);
    raw_spin_unlock_irqrestore(&cgroup_account_lock, flags);
}

/** @brief Publish changes to the population or completed freezer state. */
static void events_changed_locked(struct cgroup *group)
{
    ++group->events_generation;
    if (group->linked) queue_locked(group, CGROUP_FILE_BIT(CG_EVENTS));
}

/** @brief Schedule delivery only after dropping the scheduler lock. */
void cgroup2_kick(void)
{
    if (__atomic_load_n(&work_pending, __ATOMIC_ACQUIRE))
        kernel_deferred_schedule(DEFERRED_VFS);
}

/** @brief Retain inode, child or task ownership of a group. */
void cgroup_get_locked(struct cgroup *g)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&cgroup_account_lock, flags);
    ++g->refs;
    raw_spin_unlock_irqrestore(&cgroup_account_lock, flags);
}

/** @brief Defer reclamation even if the final pin is dropped from task exit. */
void cgroup_put_locked(struct cgroup *g)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&cgroup_account_lock, flags);
    if (!--g->refs) queue_account_locked(g, 0);
    raw_spin_unlock_irqrestore(&cgroup_account_lock, flags);
}

/** @copydoc cgroup_namespace_create */
int cgroup_namespace_create(const struct task_struct *task, struct user_namespace *owner,
                            struct cgroup_namespace **out)
{
    *out = NULL;
    struct cgroup_namespace *ns = kernel_malloc(sizeof(*ns));
    if (!ns) return -ENOMEM;
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    struct cgroup *root = task->cgroup ? task->cgroup : &cgroup_root;
    cgroup_get_locked(root);
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    *ns = (struct cgroup_namespace){.ns = { .count = REFCOUNT_INIT(1), .ops = &cgroupns_operations }, .root = root,
        .user_ns = get_user_ns(owner)};
    int rc = ns_alloc_inum(&ns->ns);
    if (rc) { cgroup_namespace_destroy(ns); return rc; }
    *out = ns;
    return 0;
}

void cgroup_namespace_destroy(struct cgroup_namespace *ns)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    cgroup_put_locked(ns->root);
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    ns_free_inum(&ns->ns);
    put_user_ns(ns->user_ns);
    kernel_free(ns);
    cgroup2_kick();
}

/** @brief Construct and publish an empty child with a name safe for procfs records. */
int cgroup_mkdir(struct cgroup *parent, const char *name, const struct reliefos_permissions *mode,
                 struct cgroup **out)
{
    if (!parent->linked) return -ENOENT;
    if (!__builtin_strncmp(name, "cgroup.", 7)) return -EINVAL;
    size_t n = 0;
    for (; name[n]; ++n)
        if (name[n] == '\n') return -EINVAL;
    for (struct cgroup *child = parent->children; child; child = child->sibling)
        if (!__builtin_strcmp(child->name, name)) return -EEXIST;
    if (parent->path_length + 1 + n >= VFS_PATH_MAX) return -ENAMETOOLONG;
    if (last_id == UINT32_MAX) return -ENOSPC;
    struct cgroup *g = kernel_malloc(sizeof(*g) + n + 1);
    if (!g) return -ENOMEM;
    uint32_t cpus = smp_cpu_count();
    if (!cpus || cpus > SMP_MAX_CPUS) cpus = SMP_MAX_CPUS;
    struct fair_group *fair = kernel_malloc(sizeof(*fair) + cpus * sizeof(*fair->cpus));
    if (!fair) { kernel_free(g); return -ENOMEM; }
    *fair = (struct fair_group){.parent = parent->fair, .shares = FAIR_GROUP_WEIGHT_DEFAULT,
        .cpu_count = cpus};
    for (uint32_t cpu = 0; cpu < cpus; ++cpu) {
        struct fair_group_cpu *local = &fair->cpus[cpu];
        *local = (struct fair_group_cpu){.group = fair, .queue = {.group_entity = &local->entity}};
    }
    *g = (struct cgroup){.parent=parent,.fair=fair,.refs=1,.linked=true,.limit=CGROUP_PIDS_UNLIMITED,
        .cpu_quota_usec=CGROUP_PIDS_UNLIMITED,.cpu_period_usec=100000,
        .memory_high_bytes=CGROUP_PIDS_UNLIMITED,.memory_max_bytes=CGROUP_PIDS_UNLIMITED,
        .memory_swap_max_bytes=CGROUP_PIDS_UNLIMITED,
        .events_generation=1,
        .mode={mode->mode & 07777u,mode->uid,mode->gid},.id=++last_id,
        .control_uid=mode->uid,.control_gid=mode->gid,.pids_uid=mode->uid,.pids_gid=mode->gid,
        .path_length=(uint16_t)(parent->path_length+1+n),.depth=(uint16_t)(parent->depth+1)};
    __builtin_memcpy(g->name, name, n+1);
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    g->freeze_effective = parent->freeze_effective;
    cgroup_get_locked(parent);
    g->sibling = parent->children;
    parent->children = g;
    for (struct cgroup *p = parent; p; p = p->parent) ++p->descendants;
    uint64_t account_flags;
    raw_spin_lock_irqsave(&cgroup_account_lock, account_flags);
    struct cgroup **bucket = &index[g->id % CGROUP_INDEX_BUCKETS];
    g->index_next = *bucket;
    *bucket = g;
    raw_spin_unlock_irqrestore(&cgroup_account_lock, account_flags);
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    *out = g;
    return 0;
}

/** @brief Unpublish a child only when no live task or linked child remains. */
int cgroup_rmdir(struct cgroup *g)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    int rc = !g->linked ? -ENOENT : !g->parent || g->children || g->live ? -EBUSY : 0;
    if (!rc) {
        struct cgroup **link = &g->parent->children;
        while (*link != g) link = &(*link)->sibling;
        *link = g->sibling;
        uint64_t account_flags;
        raw_spin_lock_irqsave(&cgroup_account_lock, account_flags);
        g->linked = false;
        raw_spin_unlock_irqrestore(&cgroup_account_lock, account_flags);
        for (struct cgroup *p = g->parent; p; p = p->parent) { --p->descendants; ++p->dying; }
        cgroup_put_locked(g);
    }
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    if (!rc) cgroup2_kick();
    return rc;
}

/** @brief Return whether pids files and enforcement are enabled at this group. */
bool cgroup_pids_enabled(const struct cgroup *g)
{ return g->parent && (g->parent->subtree_control & CGROUP_CTL_PIDS); }

bool cgroup_cpu_enabled(const struct cgroup *g)
{ return g == &cgroup_root || (g->parent && (g->parent->subtree_control & CGROUP_CTL_CPU)); }

struct fair_group *cgroup2_fair_group(const struct task_struct *task)
{
    for (struct cgroup *g = task->cgroup; g; g = g->parent)
        if (cgroup_cpu_enabled(g)) return g->fair;
    return NULL;
}

bool cgroup_memory_enabled(const struct cgroup *g)
{ return g == &cgroup_root || (g->parent && (g->parent->subtree_control & CGROUP_CTL_MEMORY)); }

/** @brief Count live threads in descendant groups under scheduler_lock. */
static uint64_t cgroup_descendant_live_locked(const struct cgroup *g)
{
    uint64_t live = 0;
    for (const struct cgroup *child = g->children; child; child = child->sibling)
        live += child->live;
    return live;
}

/** @brief Recognize a non-root group with direct tasks and a threaded controller. */
static bool cgroup_is_thread_root_locked(const struct cgroup *g)
{
    return g->parent && (g->subtree_control & CGROUP_CTL_THREADED) && g->live &&
        g->live != cgroup_descendant_live_locked(g);
}

/** @copydoc cgroup_domain_locked */
enum cgroup_domain_type cgroup_domain_locked(const struct cgroup *g)
{
    for (const struct cgroup *parent = g->parent; parent; parent = parent->parent)
        if (cgroup_is_thread_root_locked(parent)) return CGROUP_DOMAIN_INVALID;
    return cgroup_is_thread_root_locked(g) ? CGROUP_DOMAIN_THREADED : CGROUP_DOMAIN;
}

/** @copydoc cgroup_set_subtree_locked */
int cgroup_set_subtree_locked(struct cgroup *g, uint32_t enable, uint32_t disable,
                              uint32_t uid, uint32_t gid)
{
    if ((enable | disable) & ~CGROUP_CTL_ALL || (enable & disable)) return -EINVAL;
    enable &= ~g->subtree_control;
    disable &= g->subtree_control;
    uint32_t changed = enable | disable;
    if (!changed) return 0;
    if (g->parent && (enable & ~g->parent->subtree_control)) return -ENOENT;
    if (disable) {
        for (struct cgroup *child = g->children; child; child = child->sibling)
            if (child->subtree_control & disable) return -EBUSY;
    }
    if (g->parent && enable) {
        enum cgroup_domain_type type = cgroup_domain_locked(g);
        if (type == CGROUP_DOMAIN_INVALID ||
            (type == CGROUP_DOMAIN_THREADED && (enable & CGROUP_CTL_MEMORY)))
            return -EOPNOTSUPP;
        uint64_t descendant_live = cgroup_descendant_live_locked(g);
        /* Linux allows cpu and pids with direct members when the group has
         * no populated domain children and no domain controller enabled. */
        bool domain_control = ((g->subtree_control | enable) & CGROUP_CTL_MEMORY) != 0;
        if (g->live != descendant_live && (domain_control || descendant_live)) return -EBUSY;
    }
    if (((changed & CGROUP_CTL_PIDS) && g->pids_epoch == CGROUP_PIDS_EPOCH_MAX) ||
        ((changed & CGROUP_CTL_CPU) && g->cpu_epoch == CGROUP_PIDS_EPOCH_MAX) ||
        ((changed & CGROUP_CTL_MEMORY) && g->memory_epoch == CGROUP_PIDS_EPOCH_MAX)) return -ENOSPC;
    uint64_t account_flags;
    for (struct cgroup *child = g->children; child; child = child->sibling) {
        if (changed & CGROUP_CTL_PIDS) {
            raw_spin_lock_irqsave(&cgroup_account_lock, account_flags);
            child->pending &= ~CGROUP_PIDS_EVENT_BITS;
            raw_spin_unlock_irqrestore(&cgroup_account_lock, account_flags);
            child->limit = CGROUP_PIDS_UNLIMITED;
            child->events = child->local_events = 0;
            child->peak = child->charged;
            ++child->pids_epoch;
            if (enable & CGROUP_CTL_PIDS) {
                child->pids_uid = uid;
                child->pids_gid = gid;
            }
        }
        if (changed & CGROUP_CTL_CPU) {
            ++child->cpu_epoch;
            if (sched_fair_group_reweight)
                sched_fair_group_reweight(child->fair, FAIR_GROUP_WEIGHT_DEFAULT);
            else child->fair->shares = FAIR_GROUP_WEIGHT_DEFAULT;
            child->cpu_quota_usec = CGROUP_PIDS_UNLIMITED;
            child->cpu_period_usec = 100000;
            child->cpu_window_usec = 0;
            child->cpu_previous_window_usec = 0;
            child->cpu_period_start_usec = fair_now();
            child->cpu_throttled = false;
            if (enable & CGROUP_CTL_CPU) {
                child->pids_uid = uid;
                child->pids_gid = gid;
            }
        }
        if (changed & CGROUP_CTL_MEMORY) {
            ++child->memory_epoch;
            raw_spin_lock_irqsave(&cgroup_account_lock, account_flags);
            child->memory_max_bytes = CGROUP_PIDS_UNLIMITED;
            child->memory_high_bytes = CGROUP_PIDS_UNLIMITED;
            child->memory_swap_max_bytes = CGROUP_PIDS_UNLIMITED;
            child->memory_swap_max_events = child->memory_swap_fail_events = 0;
            child->memory_high_reclaim = (struct pressure_cursor){0};
            __builtin_memset(child->memory_events, 0, sizeof(child->memory_events));
            __builtin_memset(child->memory_local_events, 0, sizeof(child->memory_local_events));
            child->pending &= ~(CGROUP_MEMORY_RECLAIM_BIT | CGROUP_MEMORY_HIGH_RECLAIM_BIT |
                                CGROUP_FILE_BIT(CG_MEMORY_EVENTS) | CGROUP_FILE_BIT(CG_MEMORY_EVENTS_LOCAL) |
                                CGROUP_FILE_BIT(CG_MEMORY_SWAP_EVENTS));
            raw_spin_unlock_irqrestore(&cgroup_account_lock, account_flags);
            if (enable & CGROUP_CTL_MEMORY) {
                child->pids_uid = uid;
                child->pids_gid = gid;
            }
        }
    }
    raw_spin_lock_irqsave(&cgroup_account_lock, account_flags);
    g->subtree_control = (g->subtree_control | enable) & ~disable;
    raw_spin_unlock_irqrestore(&cgroup_account_lock, account_flags);
    if ((changed & CGROUP_CTL_CPU) && sched_fair_reparent) {
        struct task_struct *task;
        for (uint32_t i = 0; (task = sched_task_at(i)); ++i) sched_fair_reparent(task);
    }
    return 0;
}

/** @brief Advance one quota window and finish any completed throttle interval.
 * Caller holds scheduler_lock. The wall-clock period is shared by all tasks
 * and CPUs in this cgroup, as required by cpu.max bandwidth accounting.
 */
void cgroup_cpu_period_sync_locked(struct cgroup *g, uint64_t now)
{
    if (g->cpu_quota_usec == CGROUP_PIDS_UNLIMITED) return;
    if (now < g->cpu_period_start_usec || now - g->cpu_period_start_usec < g->cpu_period_usec) return;
    uint64_t periods = (now - g->cpu_period_start_usec) / g->cpu_period_usec;
    uint64_t boundary = g->cpu_period_start_usec + periods * g->cpu_period_usec;
    if (g->cpu_throttled) {
        uint64_t duration = g->cpu_period_start_usec + g->cpu_period_usec - g->cpu_throttle_start_usec;
        g->cpu_throttled_usec = duration > UINT64_MAX - g->cpu_throttled_usec ?
            UINT64_MAX : g->cpu_throttled_usec + duration;
    }
    g->cpu_nr_periods = periods > UINT64_MAX - g->cpu_nr_periods ?
        UINT64_MAX : g->cpu_nr_periods + periods;
    uint64_t skipped = periods - 1;
    uint64_t previous = skipped > g->cpu_window_usec / g->cpu_quota_usec ? 0 :
        g->cpu_window_usec - skipped * g->cpu_quota_usec;
    g->cpu_previous_window_usec = previous;
    g->cpu_period_start_usec = boundary;
    /* A delayed interrupt can leave a negative budget. Repay it out of the
     * next grant so repeated late interrupts cannot increase bandwidth. */
    g->cpu_window_usec = previous > g->cpu_quota_usec ? previous - g->cpu_quota_usec : 0;
    g->cpu_throttled = false;
}

/** @brief Count currently reserved CPUs that can draw on this CPU bandwidth.
 * @param group Controlled ancestor. @param running Current CPU owners.
 * @param count Number of CPU slots. @return At least one, including the caller.
 */
static uint32_t cgroup_cpu_consumers(const struct cgroup *group, struct task_struct *const *running,
                                     uint32_t count)
{
    uint32_t consumers = 0;
    for (uint32_t cpu = 0; cpu < count; ++cpu) {
        const struct task_struct *task = running[cpu];
        for (const struct cgroup *g = task ? task->cgroup : NULL; g; g = g->parent) {
            if (g == group) { ++consumers; break; }
        }
    }
    return consumers ? consumers : 1;
}

/** @copydoc cgroup2_cpu_budget */
uint64_t cgroup2_cpu_budget(const struct task_struct *task, uint64_t now,
                            struct task_struct *const *running, uint32_t count, uint64_t *refill)
{
    uint64_t budget = UINT64_MAX, deadline = 0;
    for (struct cgroup *g = task && task->cgroup ? task->cgroup : &cgroup_root; g; g = g->parent) {
        if (!cgroup_cpu_enabled(g) || g->cpu_quota_usec == CGROUP_PIDS_UNLIMITED) continue;
        cgroup_cpu_period_sync_locked(g, now);
        if (g->cpu_window_usec >= g->cpu_quota_usec) {
            uint64_t next = g->cpu_period_start_usec + g->cpu_period_usec;
            if (next > deadline) deadline = next;
            budget = 0;
        } else {
            uint64_t available = g->cpu_quota_usec - g->cpu_window_usec;
            available = (available - 1) / cgroup_cpu_consumers(g, running, count) + 1;
            uint64_t until_refill = g->cpu_period_usec - (now - g->cpu_period_start_usec);
            if (running && until_refill < available) available = until_refill;
            if (available < budget) budget = available;
        }
    }
    if (refill && deadline && deadline < *refill) *refill = deadline;
    return budget;
}

/* A failed allocation can be retried only at the outer user fault boundary.
 * The per-CPU record holds scalar identities and is reset on each such entry. */
static struct memory_charge_failure {
    struct task_struct *task;
    uint32_t group_id;
    uint64_t bytes;
} charge_failure[SMP_MAX_CPUS];

static struct memory_charge_failure *current_charge_failure(void)
{
    uint32_t cpu = smp_current_cpu();
    return &charge_failure[cpu < SMP_MAX_CPUS ? cpu : 0];
}

void cgroup2_memory_fault_begin(struct task_struct *task)
{
    *current_charge_failure() = (struct memory_charge_failure){.task = task};
}

static void memory_event_locked(struct cgroup *group, enum memcg_event event)
{
    uint32_t global = CGROUP_FILE_BIT(CG_MEMORY_EVENTS);
    uint32_t local = CGROUP_FILE_BIT(CG_MEMORY_EVENTS_LOCAL);
    if (group->memory_local_events[event] != UINT64_MAX) ++group->memory_local_events[event];
    ++group->memory_local_events_generation;
    queue_account_locked(group, local);
    for (; group->parent; group = group->parent) {
        if (group->memory_events[event] != UINT64_MAX) ++group->memory_events[event];
        ++group->memory_events_generation;
        queue_account_locked(group, global);
    }
}

void cgroup2_memory_report_oom_kill(const struct task_struct *task)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&cgroup_account_lock, flags);
    struct cgroup *group = task->cgroup ? task->cgroup : &cgroup_root;
    while (!cgroup_memory_enabled(group)) group = group->parent;
    if (group->parent) memory_event_locked(group, MEMCG_EVENT_OOM_KILL);
    raw_spin_unlock_irqrestore(&cgroup_account_lock, flags);
}

static bool memory_exceeds_max(const struct cgroup *group, uint64_t wanted)
{
    return wanted > group->memory_max_bytes ||
           group->memory_current > group->memory_max_bytes - wanted;
}

/** @brief Track one allocator charge, or queue reclaim for a kernel worker.
 * Caller holds the accounting lock. An old recorded owner is still reachable
 * by ID when it retains charges or is waiting to retire on the work queue.
 */
static void memory_note_high_locked(struct cgroup *owner, struct task_struct *task, uint64_t bytes)
{
    struct memcg_high_work *work = sched_memcg_high_work && task && task->kind == TASK_KIND_USER ?
        sched_memcg_high_work(task) : NULL;
    if (work) {
        if (work->owner_id != owner->id) {
            struct cgroup *old = cgroup_find(work->owner_id);
            if (old && old->linked) queue_account_locked(old, CGROUP_MEMORY_HIGH_RECLAIM_BIT);
            __atomic_store_n(&work->bytes, 0, __ATOMIC_RELAXED);
        }
        work->owner_id = owner->id;
        uint64_t pending = __atomic_load_n(&work->bytes, __ATOMIC_RELAXED);
        __atomic_store_n(&work->bytes, bytes > UINT64_MAX - pending ? UINT64_MAX : pending + bytes,
                         __ATOMIC_RELEASE);
    } else {
        queue_account_locked(owner, CGROUP_MEMORY_HIGH_RECLAIM_BIT);
    }
}

static bool memory_charge_group(struct cgroup *owner, struct task_struct *task, uint64_t bytes,
                               uint32_t refs, enum memcg_kind kind, bool force)
{
    struct cgroup *limit = NULL;
    for (struct cgroup *group = owner; group->parent; group = group->parent) {
        if (memory_exceeds_max(group, bytes)) {
            limit = group;
            break;
        }
    }
    if (limit && !force) {
        memory_event_locked(limit, MEMCG_EVENT_MAX);
        struct memory_charge_failure *failure = current_charge_failure();
        if (task && task == failure->task) {
            failure->group_id = limit->id;
            failure->bytes = bytes;
        }
        return false;
    }
    owner->refs += refs;
    bool above_high = false;
    for (struct cgroup *group = owner; group; group = group->parent) {
        group->memory_bytes[kind] += bytes;
        group->memory_current += bytes;
        above_high |= group->memory_current > group->memory_high_bytes;
    }
    if (above_high) memory_note_high_locked(owner, task, bytes);
    return true;
}

static bool memory_charge_task(struct task_struct *task, uint64_t bytes, uint32_t refs,
                               enum memcg_kind kind, uintptr_t *charge)
{
    *charge = 0;
    if (!task) task = sched_current_task();
    if (!task || task->kind != TASK_KIND_USER) return true;
    uint64_t flags;
    raw_spin_lock_irqsave(&cgroup_account_lock, flags);
    struct cgroup *owner = task->cgroup ? task->cgroup : &cgroup_root;
    while (!cgroup_memory_enabled(owner)) owner = owner->parent;
    bool allowed = memory_charge_group(owner, task, bytes, refs, kind, false);
    if (allowed) *charge = (uintptr_t)owner | kind;
    raw_spin_unlock_irqrestore(&cgroup_account_lock, flags);
    return allowed;
}

bool cgroup2_memory_charge(struct task_struct *task, uint32_t pages, enum memcg_kind kind,
                            uintptr_t *charge)
{
    return memory_charge_task(task, (uint64_t)pages * MEMCG_PAGE_SIZE, pages, kind, charge);
}

bool cgroup2_memory_charge_slab(size_t bytes, uintptr_t *charge)
{
    return memory_charge_task(NULL, bytes, 1, MEMCG_SLAB, charge);
}

bool cgroup2_memory_recharge(struct task_struct *task, uintptr_t old, bool force, uintptr_t *charge)
{
    if (!old) return cgroup2_memory_charge(task, 1, MEMCG_ANON, charge);
    struct cgroup *owner = (struct cgroup *)(old & ~(uintptr_t)MEMCG_KIND_MASK);
    enum memcg_kind kind = old & MEMCG_KIND_MASK;
    uint64_t flags;
    raw_spin_lock_irqsave(&cgroup_account_lock, flags);
    while (!owner->linked || !cgroup_memory_enabled(owner)) owner = owner->parent;
    bool allowed = memory_charge_group(owner, task ? task : sched_current_task(), MEMCG_PAGE_SIZE, 1, kind, force);
    *charge = allowed ? (uintptr_t)owner | kind : 0;
    raw_spin_unlock_irqrestore(&cgroup_account_lock, flags);
    return allowed;
}

/** @brief Obtain the nearest online memory domain under cgroup_account_lock. */
static struct cgroup *memory_swap_owner(uintptr_t resident)
{
    struct cgroup *owner = (struct cgroup *)(resident & ~(uintptr_t)MEMCG_KIND_MASK);
    while (!owner->linked || !cgroup_memory_enabled(owner)) owner = owner->parent;
    return owner;
}

/** @brief Report one failed slot allocation to its owner and ancestors. */
static void memory_swap_failure_locked(struct cgroup *owner, bool quota)
{
    for (struct cgroup *group = owner; group->parent; group = group->parent) {
        if (quota && group->memory_swap_max_events != UINT64_MAX) ++group->memory_swap_max_events;
        if (group->memory_swap_fail_events != UINT64_MAX) ++group->memory_swap_fail_events;
        ++group->memory_swap_events_generation;
        queue_account_locked(group, CGROUP_FILE_BIT(CG_MEMORY_SWAP_EVENTS));
    }
}

/** @brief Test one page of swap headroom in the full ancestry under the accounting lock. */
static bool memory_swap_has_room_locked(const struct cgroup *owner)
{
    for (const struct cgroup *group = owner; group->parent; group = group->parent) {
        uint64_t limit = group->memory_swap_max_bytes;
        if (limit < MEMCG_PAGE_SIZE || group->memory_swap_current > limit - MEMCG_PAGE_SIZE)
            return false;
    }
    return true;
}

/** @copydoc cgroup2_swap_has_room */
bool cgroup2_swap_has_room(const struct cgroup *group)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&cgroup_account_lock, flags);
    bool room = memory_swap_has_room_locked(group);
    raw_spin_unlock_irqrestore(&cgroup_account_lock, flags);
    return room;
}

/** @copydoc cgroup2_swap_charge */
bool cgroup2_swap_charge(uintptr_t resident, uintptr_t *charge)
{
    *charge = 0;
    if (!resident) return true;
    uint64_t flags;
    raw_spin_lock_irqsave(&cgroup_account_lock, flags);
    struct cgroup *owner = memory_swap_owner(resident);
    if (!memory_swap_has_room_locked(owner)) {
        memory_swap_failure_locked(owner, true);
        raw_spin_unlock_irqrestore(&cgroup_account_lock, flags);
        return false;
    }
    ++owner->refs;
    for (struct cgroup *group = owner; group->parent; group = group->parent)
        group->memory_swap_current += MEMCG_PAGE_SIZE;
    *charge = (uintptr_t)owner | (resident & MEMCG_KIND_MASK);
    raw_spin_unlock_irqrestore(&cgroup_account_lock, flags);
    return true;
}

/** @copydoc cgroup2_swap_report_full */
void cgroup2_swap_report_full(uintptr_t resident)
{
    if (!resident) return;
    uint64_t flags;
    raw_spin_lock_irqsave(&cgroup_account_lock, flags);
    memory_swap_failure_locked(memory_swap_owner(resident), false);
    raw_spin_unlock_irqrestore(&cgroup_account_lock, flags);
}

/** @copydoc cgroup2_swap_release */
void cgroup2_swap_release(uintptr_t charge)
{
    struct cgroup *owner = (struct cgroup *)(charge & ~(uintptr_t)MEMCG_KIND_MASK);
    uint64_t flags;
    raw_spin_lock_irqsave(&cgroup_account_lock, flags);
    for (struct cgroup *group = owner; group->parent; group = group->parent)
        group->memory_swap_current -= MEMCG_PAGE_SIZE;
    if (!--owner->refs) queue_account_locked(owner, 0);
    raw_spin_unlock_irqrestore(&cgroup_account_lock, flags);
}

static void memory_uncharge(uintptr_t charge, uint64_t bytes, uint32_t refs)
{
    struct cgroup *owner = (struct cgroup *)(charge & ~(uintptr_t)MEMCG_KIND_MASK);
    enum memcg_kind kind = charge & MEMCG_KIND_MASK;
    uint64_t flags;
    raw_spin_lock_irqsave(&cgroup_account_lock, flags);
    for (struct cgroup *group = owner; group; group = group->parent) {
        group->memory_bytes[kind] -= bytes;
        group->memory_current -= bytes;
    }
    owner->refs -= refs;
    if (!owner->refs) queue_account_locked(owner, 0);
    raw_spin_unlock_irqrestore(&cgroup_account_lock, flags);
}

void cgroup2_memory_uncharge(uintptr_t charge, uint32_t pages)
{
    memory_uncharge(charge, (uint64_t)pages * MEMCG_PAGE_SIZE, pages);
}

void cgroup2_memory_uncharge_slab(uintptr_t charge, size_t bytes)
{
    memory_uncharge(charge, bytes, 1);
}

bool cgroup2_memory_charge_belongs(uintptr_t charge, const struct cgroup *target)
{
    for (const struct cgroup *group = (const struct cgroup *)(charge & ~(uintptr_t)MEMCG_KIND_MASK);
         group; group = group->parent)
        if (group == target) return true;
    return false;
}

bool cgroup2_memory_task_belongs(const struct task_struct *task, const struct cgroup *target)
{
    return cgroup2_memory_charge_belongs((uintptr_t)task->cgroup, target);
}

bool cgroup2_memory_reclaim_needed(struct cgroup *group, uint64_t threshold)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&cgroup_account_lock, flags);
    bool needed = group->memory_current > threshold;
    raw_spin_unlock_irqrestore(&cgroup_account_lock, flags);
    return needed;
}

/** @brief Snapshot the current soft-limit overage and optionally report a reclaim event. */
static uint64_t memory_high_excess(struct cgroup *group, bool report, uint64_t *usage)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&cgroup_account_lock, flags);
    uint64_t current = group->memory_current;
    uint64_t high = group->memory_high_bytes;
    uint64_t excess = current > high ? current - high : 0;
    if (excess && report) memory_event_locked(group, MEMCG_EVENT_HIGH);
    raw_spin_unlock_irqrestore(&cgroup_account_lock, flags);
    if (usage) *usage = current;
    return excess;
}

/** @brief Attempt a bounded soft-limit reclaim without selecting an OOM victim. */
static int memory_reclaim_high(struct cgroup *group, uint64_t target)
{
    return memory_try_reclaim_cgroup ?
        memory_try_reclaim_cgroup(&group->memory_high_reclaim, group, target) : 0;
}

/** @brief Scale allocator delay by the squared relative overage and bytes charged.
 * The ratio has ten fractional bits. Cap the inputs before multiplying and
 * bound one return-to-userspace delay to two seconds.
 */
static uint64_t memory_high_delay(const struct cgroup *group, uint64_t excess, uint64_t bytes)
{
    uint64_t high = group->memory_high_bytes;
    if (high < MEMCG_PAGE_SIZE) high = MEMCG_PAGE_SIZE;
    uint64_t ratio = excess / (high >> 10);
    if (ratio > (32u << 10)) ratio = 32u << 10;
    if (bytes > 64u * MEMORY_HIGH_BATCH_BYTES) bytes = 64u * MEMORY_HIGH_BATCH_BYTES;
    uint64_t ticks = ratio * ratio * bytes * RELIEFNT_TICK_HZ /
                     ((1ULL << 14) * MEMORY_HIGH_BATCH_BYTES);
    return ticks < 2 * RELIEFNT_TICK_HZ ? ticks : 2 * RELIEFNT_TICK_HZ;
}

/** @copydoc cgroup2_memory_high_pending */
bool cgroup2_memory_high_pending(struct task_struct *task)
{
    if (!sched_memcg_high_work) return false;
    struct memcg_high_work *work = sched_memcg_high_work(task);
    return work && (work->throttle_until ||
        __atomic_load_n(&work->bytes, __ATOMIC_ACQUIRE) >= MEMORY_HIGH_BATCH_BYTES);
}

/** @copydoc cgroup2_memory_high_handle */
bool cgroup2_memory_high_handle(struct task_struct *task, const struct trap_frame *frame)
{
    if (!sched_memcg_high_work || !task || !frame) return false;
    struct memcg_high_work *pending = sched_memcg_high_work(task);
    if (pending->throttle_until) {
        /* Ordinary signal and I/O wakes must not let the allocator bypass
         * its remaining delay. The scheduler already handles fatal signals. */
        if (time_ticks() < pending->throttle_until) {
            sched_sleep_current_until(pending->throttle_until);
            return true;
        }
        pending->throttle_until = 0;
    }
    uint64_t flags;
    raw_spin_lock_irqsave(&cgroup_account_lock, flags);
    struct memcg_high_work work = {
        .bytes = __atomic_exchange_n(&pending->bytes, 0, __ATOMIC_RELAXED),
        .owner_id = pending->owner_id,
    };
    pending->owner_id = 0;
    raw_spin_unlock_irqrestore(&cgroup_account_lock, flags);
    if (!work.bytes || kernel_signal_fatal_pending(task)) return false;

    uint64_t delay = 0;
    uint64_t goal = work.bytes > MEMORY_HIGH_BATCH_BYTES ? work.bytes : MEMORY_HIGH_BATCH_BYTES;
    memory_reclaim_fault_scope_begin(task, frame->rip, frame->rsp);
    for (struct cgroup *group = cgroup_find(work.owner_id); group && group->parent;
         group = group->parent) {
        if (!group->linked || !cgroup_memory_enabled(group)) continue;
        uint64_t usage;
        uint64_t excess = memory_high_excess(group, true, &usage);
        if (!excess) continue;
        (void)memory_reclaim_high(group, usage - (goal < excess ? goal : excess));
        uint64_t remaining = memory_high_excess(group, false, NULL);
        if (remaining < excess) continue;
        uint64_t ticks = memory_high_delay(group, remaining, work.bytes);
        if (ticks > delay) delay = ticks;
    }
    memory_reclaim_fault_scope_end();
    cgroup2_kick();
    if (delay <= RELIEFNT_TICK_HZ / 100 || kernel_signal_fatal_pending(task))
        return false;
    pending->throttle_until = time_ticks() + delay + 1;
    sched_sleep_current_until(pending->throttle_until);
    return true;
}

static void memory_oom_done(struct cgroup *group)
{
    if (!group->memory_oom_active) return;
    if (memory_cgroup_oom_reset) memory_cgroup_oom_reset(&group->memory_oom);
    group->memory_oom_active = false;
}

static int memory_enforce(struct cgroup *group, uint64_t max, uint64_t wanted, bool allow_oom)
{
    uint64_t threshold = max >= wanted ? max - wanted : 0;
    if (max >= wanted && !cgroup2_memory_reclaim_needed(group, threshold)) {
        memory_oom_done(group);
        return 0;
    }
    if (!group->memory_oom_active && memory_try_reclaim_cgroup &&
        cgroup2_memory_reclaim_needed(group, threshold)) {
        int result = memory_try_reclaim_cgroup(&group->memory_reclaim, group, threshold);
        if (result == -EAGAIN) return result;
        if (result == 0 && max >= wanted) {
            memory_oom_done(group);
            return 0;
        }
    }
    if (!allow_oom) return -ENOMEM;
    if (!group->memory_oom_active) {
        uint64_t flags;
        raw_spin_lock_irqsave(&cgroup_account_lock, flags);
        memory_event_locked(group, MEMCG_EVENT_OOM);
        raw_spin_unlock_irqrestore(&cgroup_account_lock, flags);
        group->memory_oom_active = true;
    }
    int result = memory_cgroup_oom ? memory_cgroup_oom(&group->memory_oom, group) : -ENOMEM;
    if (result != -EAGAIN && result != -EINPROGRESS) memory_oom_done(group);
    cgroup2_kick();
    return result == -EINPROGRESS ? -EAGAIN : result;
}

int cgroup2_memory_fault_pressure(struct task_struct *task)
{
    struct memory_charge_failure failure = *current_charge_failure();
    cgroup2_memory_fault_begin(NULL);
    if (failure.task != task || !failure.group_id) return -ENOENT;
    struct cgroup *group = cgroup_find(failure.group_id);
    if (!group) return 0;
    int result = memory_enforce(group, group->memory_max_bytes, failure.bytes, true);
    if (result == -EAGAIN) sched_sleep_current_until(time_ticks() + 1);
    cgroup2_kick();
    return result;
}

int cgroup_memory_set_limit(struct cgroup *group, uint64_t bytes, bool nonblocking,
                            bool *applied)
{
    if (!applied || !*applied) {
        uint64_t flags;
        raw_spin_lock_irqsave(&cgroup_account_lock, flags);
        group->memory_max_bytes = bytes;
        raw_spin_unlock_irqrestore(&cgroup_account_lock, flags);
    }
    if (nonblocking) return 0;
    if (!applied) {
        if (cgroup2_memory_reclaim_needed(group, bytes)) {
            queue_locked(group, CGROUP_MEMORY_RECLAIM_BIT);
            cgroup2_kick();
        }
        return 0;
    }
    int result = memory_enforce(group, group->memory_max_bytes, 0, true);
    if (result != -EAGAIN) return 0;
    *applied = true;
    sched_sleep_current_until(time_ticks() + 1);
    return KERNEL_SYSCALL_BLOCKED;
}

/** @copydoc cgroup_memory_set_high */
int cgroup_memory_set_high(struct cgroup *group, uint64_t bytes, bool nonblocking, bool *applied)
{
    if (!applied || !*applied) {
        uint64_t flags;
        raw_spin_lock_irqsave(&cgroup_account_lock, flags);
        group->memory_high_bytes = bytes;
        raw_spin_unlock_irqrestore(&cgroup_account_lock, flags);
    }
    if (nonblocking || !memory_high_excess(group, false, NULL)) return 0;
    if (!applied) {
        queue_locked(group, CGROUP_MEMORY_HIGH_RECLAIM_BIT);
        cgroup2_kick();
        return 0;
    }
    const struct task_struct *task = sched_current_task();
    if (sched_task_pending(task) & ~task->blocked_signals) return 0;
    if (memory_reclaim_high(group, group->memory_high_bytes) != -EAGAIN) return 0;
    *applied = true;
    sched_signal_wait_current(time_ticks() + 1);
    return KERNEL_SYSCALL_BLOCKED;
}

/** @brief Apply signed task/population deltas below (but not including) stop.
 * Root needs no population counter or PID charge. Caller holds scheduler_lock. */
static void adjust_locked(struct cgroup *g, const struct cgroup *stop, int64_t charged, int64_t live)
{
    for (; g && g->parent && g != stop; g = g->parent) {
        bool populated = g->live != 0;
        g->live += live;
        g->charged += charged;
        if (g->charged > g->peak) g->peak = g->charged;
        if (populated != (g->live != 0)) events_changed_locked(g);
    }
}

/** @brief Check whether one more thread fits the closest applicable limits. */
bool cgroup2_fork_allowed(const struct task_struct *parent)
{
    for (struct cgroup *g = parent ? parent->cgroup : NULL; g && g->parent; g = g->parent) {
        if (!g->linked || !cgroup_pids_enabled(g) || g->charged < g->limit) continue;
        ++g->local_events;
        queue_locked(g, CGROUP_FILE_BIT(CG_PIDS_LOCAL));
        for (struct cgroup *p = g; p->parent; p = p->parent) {
            ++p->events;
            queue_locked(p, CGROUP_FILE_BIT(CG_PIDS_EVENTS));
        }
        return false;
    }
    return true;
}

/** @brief Charge a new thread only once all fallible construction has succeeded. */
void cgroup2_fork_commit(struct task_struct *child, const struct task_struct *parent)
{
    struct cgroup *g = parent ? parent->cgroup : NULL;
    if (!g) return;
    child->cgroup = g;
    cgroup_get_locked(g);
    adjust_locked(g, NULL, 1, 1);
}

/** @copydoc cgroup2_account_cpu */
void cgroup2_account_cpu(const struct task_struct *task, uint64_t start, uint64_t end, bool kernel)
{
    uint64_t usec = end - start;
    bool exhausted = false;
    for (struct cgroup *g = task->cgroup ? task->cgroup : &cgroup_root; g; g = g->parent) {
        uint64_t *counter = kernel ? &g->cpu_system_usec : &g->cpu_user_usec;
        *counter = usec > UINT64_MAX - *counter ? UINT64_MAX : *counter + usec;
        if (!cgroup_cpu_enabled(g) || g->cpu_quota_usec == CGROUP_PIDS_UNLIMITED) continue;
        uint64_t charge_start = start;
        uint64_t boundary = g->cpu_period_start_usec + g->cpu_period_usec;
        if (charge_start < boundary && end >= boundary) {
            uint64_t from = charge_start > g->cpu_period_start_usec ? charge_start : g->cpu_period_start_usec;
            uint64_t elapsed = boundary - from;
            g->cpu_window_usec = elapsed > UINT64_MAX - g->cpu_window_usec ? UINT64_MAX :
                g->cpu_window_usec + elapsed;
            charge_start = boundary;
        }
        cgroup_cpu_period_sync_locked(g, end);
        if (charge_start < g->cpu_period_start_usec) {
            uint64_t previous_start = g->cpu_period_start_usec >= g->cpu_period_usec ?
                g->cpu_period_start_usec - g->cpu_period_usec : 0;
            uint64_t from = charge_start > previous_start ? charge_start : previous_start;
            uint64_t elapsed = g->cpu_period_start_usec - from;
            uint64_t before = g->cpu_previous_window_usec;
            uint64_t after = elapsed > UINT64_MAX - before ? UINT64_MAX : before + elapsed;
            g->cpu_previous_window_usec = after;
            uint64_t floor = before > g->cpu_quota_usec ? before : g->cpu_quota_usec;
            uint64_t overrun = after > floor ? after - floor : 0;
            g->cpu_window_usec = overrun > UINT64_MAX - g->cpu_window_usec ? UINT64_MAX :
                g->cpu_window_usec + overrun;
        }
        uint64_t from = charge_start > g->cpu_period_start_usec ? charge_start : g->cpu_period_start_usec;
        if (from < end) {
            uint64_t in_window = end - from;
            g->cpu_window_usec = in_window > UINT64_MAX - g->cpu_window_usec ?
                UINT64_MAX : g->cpu_window_usec + in_window;
        }
        if (g->cpu_window_usec >= g->cpu_quota_usec && !g->cpu_throttled) {
            g->cpu_throttled = true;
            g->cpu_throttle_start_usec = end;
            if (g->cpu_nr_throttled != UINT64_MAX) ++g->cpu_nr_throttled;
            exhausted = true;
        }
    }
    if (exhausted) sched_request_reschedule_all_online();
}

/** @brief Separate live population from waitable and unretired CPU ownership. */
void cgroup2_task_exit(struct task_struct *task)
{
    if (!task->cgroup) return;
    adjust_locked(task->cgroup, NULL, 0, -1);
    if (!(task->flags & TASK_FLAG_WAITABLE_CHILD) || !task->parent_pid) cgroup2_task_reap(task);
}

/** @copydoc cgroup2_task_reap */
void cgroup2_task_reap(struct task_struct *task)
{
    struct cgroup *g = task->cgroup;
    if (!g || task->running_cpu != UINT32_MAX) return;
    if (sched_fair_detach) sched_fair_detach(task);
    task->cgroup = NULL;
    adjust_locked(g, NULL, -1, 0);
    cgroup_put_locked(g);
}

/** @brief Match a live user thread (including blocked or stopped tasks). */
bool cgroup_live_task(const struct task_struct *task)
{ return task->pid && task->kind == TASK_KIND_USER && task->state != TASK_EXITED &&
    !(task->flags & TASK_FLAG_LAUNCH_PREPARING); }

/** @copydoc cgroup_kill_subtree */
void cgroup_kill_subtree(const struct cgroup *group)
{
    for (uint32_t i=0;; ++i) {
        struct task_struct *task=sched_task_at(i);
        if (!task) break;
        if (!cgroup_live_task(task)) continue;
        const struct cgroup *member=task->cgroup;
        while (member && member->depth > group->depth) member=member->parent;
        if (member == group) (void)sched_signal_user_process_target(task,LINUX_SIGKILL,NULL);
    }
}

/** @brief Find the common ancestor so a migration never changes its population. */
static struct cgroup *common_ancestor(struct cgroup *a, struct cgroup *b)
{
    while (a->depth > b->depth) a = a->parent;
    while (b->depth > a->depth) b = b->parent;
    while (a != b) { a = a->parent; b = b->parent; }
    return a;
}

/** @brief Transfer reserved CPUs only below the common ancestor. */
static void move_running_locked(struct cgroup *old, struct cgroup *next, uint32_t count)
{
    struct cgroup *ancestor = common_ancestor(old, next);
    for (struct cgroup *group = old; group != ancestor; group = group->parent) {
        group->running -= count;
        if (cgroup_frozen_locked(group)) events_changed_locked(group);
    }
    for (struct cgroup *group = next; group != ancestor; group = group->parent) {
        if (cgroup_frozen_locked(group)) events_changed_locked(group);
        group->running += count;
    }
}

/** @copydoc cgroup2_task_cpu_switch */
void cgroup2_task_cpu_switch(const struct task_struct *previous, const struct task_struct *next)
{
    struct cgroup *old = previous && previous->cgroup ? previous->cgroup : &cgroup_root;
    struct cgroup *new = next && next->cgroup ? next->cgroup : &cgroup_root;
    if (old != new) move_running_locked(old, new, 1);
}

/** @copydoc cgroup2_task_freezing */
bool cgroup2_task_freezing(const struct task_struct *task)
{
    return task->cgroup && task->cgroup->freeze_effective;
}

/** @copydoc cgroup_freeze_locked */
void cgroup_freeze_locked(struct cgroup *group, bool freeze)
{
    if (group->freeze_requested == freeze) return;
    group->freeze_requested = freeze;
    struct cgroup *child = group;
    for (;;) {
        bool effective = child->freeze_requested || child->parent->freeze_effective;
        if (effective != child->freeze_effective) {
            child->freeze_effective = effective;
            if (!child->running) events_changed_locked(child);
            if (child->children) {
                child = child->children;
                continue;
            }
        }
        while (child != group && !child->sibling) child = child->parent;
        if (child == group) break;
        child = child->sibling;
    }
    sched_request_reschedule_all_online();
}

/** @brief Authorize and migrate the live process, not an individual thread.
 * @param destination Live group approved by destination inode DAC.
 * @param pid PID or TID; zero selects the current process.
 * @param cred Borrowed credentials with which to check the common ancestor.
 * @return Zero or negative errno before changing membership; caller holds
 * both execution ownership and scheduler_lock.
 * An exited leader with surviving threads still identifies that process.
 * Settles all CPUs before changing the first member's accounting ownership.
 * Migration may exceed a limit; subsequent fork admission enforces it. */
int cgroup_move_locked(struct cgroup *destination, uint32_t pid, const struct fs_access_cred *cred,
                       const struct cgroup_namespace *ns)
{
    if (!destination->linked) return -ENODEV;
    struct task_struct *caller = sched_current_task();
    struct task_struct *target = pid ? (caller ? pid_namespace_find_task(caller->pid_ns, pid, true) : NULL) : caller;
    if (!target || !target->pid || target->kind != TASK_KIND_USER) return -ESRCH;
    uint32_t tgid = sched_task_tgid(target);
    if (!cgroup_live_task(target) && target->pid != tgid) return -ESRCH;
    struct cgroup *old = NULL, *ancestor = NULL;
    int64_t moved = 0;
    uint32_t running = 0;
    struct task_struct *task;
    for (uint32_t i = 0; (task = sched_task_at(i)); ++i) {
        if (!cgroup_live_task(task) || sched_task_tgid(task) != tgid) continue;
        if (!old) {
            /* All live threads of a process share one domain. Inspect a live
             * member, not a zombie leader whose reference may be stale. */
            old = task->cgroup ? task->cgroup : &cgroup_root;
            ancestor = common_ancestor(old, destination);
            int rc = cgroup_procs_may_write(ancestor, cred);
            if (rc) return rc;
            if (cgroup_nsdelegate && ns && common_ancestor(ancestor, ns->root) != ns->root)
                return -ENOENT;
            if (cgroup_domain_locked(destination) == CGROUP_DOMAIN_INVALID) return -EOPNOTSUPP;
            if (destination->parent && destination->subtree_control &&
                ((destination->subtree_control & CGROUP_CTL_MEMORY) ||
                 cgroup_descendant_live_locked(destination))) return -EBUSY;
            if (destination == old) return 0;
            sched_cpu_accounting_sync_locked();
        }
        if (task->cgroup) cgroup_put_locked(task->cgroup);
        task->cgroup = destination->parent ? destination : NULL;
        if (task->cgroup) cgroup_get_locked(task->cgroup);
        if (sched_fair_reparent) sched_fair_reparent(task);
        if (task->running_cpu != UINT32_MAX) ++running;
        ++moved;
    }
    if (!moved) return -ESRCH;
    adjust_locked(old, ancestor, -moved, -moved);
    adjust_locked(destination, ancestor, moved, moved);
    if (running) move_running_locked(old, destination, running);
    sched_request_reschedule_all_online();
    return 0;
}

/** @brief Format the relative path between retained groups under scheduler_lock. */
static int cgroup_relative_path(struct cgroup *root, struct cgroup *group,
                                char *path, size_t capacity)
{
    struct cgroup *ancestor = common_ancestor(root, group);
    size_t upwards = root->depth - ancestor->depth;
    size_t down_bytes = group->path_length - ancestor->path_length;
    size_t length = upwards * 3 + down_bytes;
    if (!length) length = 1;
    if (length >= capacity) return -ENAMETOOLONG;
    path[0] = '/';
    for (size_t i = 0; i < upwards; ++i) {
        path[i * 3] = '/';
        path[i * 3 + 1] = path[i * 3 + 2] = '.';
    }
    path[length] = 0;
    size_t index = length;
    for (const struct cgroup *entry = group; entry != ancestor; entry = entry->parent) {
        size_t component = entry->path_length - entry->parent->path_length - 1;
        index -= component;
        __builtin_memcpy(path + index, entry->name, component);
        path[--index] = '/';
    }
    return 0;
}

static struct cgroup *cgroup_reader_root(void)
{
    const struct task_struct *caller = sched_current_task();
    return caller && caller->nsproxy && caller->nsproxy->cgroup_ns ? caller->nsproxy->cgroup_ns->root : &cgroup_root;
}

int cgroup2_mount_path(uint32_t group_id, char *path, size_t capacity)
{
    struct cgroup *group = cgroup_find(group_id);
    if (!group) return -ENOENT;
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    int rc = cgroup_relative_path(cgroup_reader_root(), group, path, capacity);
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    return rc;
}

/** @brief Produce a unified membership record relative to the reader's namespace. */
int cgroup2_proc_emit(const struct task_struct *task, struct text_stream *stream)
{
    char path[VFS_PATH_MAX];
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    struct cgroup *group = task->cgroup ? task->cgroup : &cgroup_root;
    bool deleted = !group->linked;
    int rc = cgroup_relative_path(cgroup_reader_root(), group, path, sizeof(path));
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    if (rc) return rc;
    text_string(stream, "0::");
    text_string(stream, path);
    if (deleted) text_string(stream, " (deleted)");
    text_string(stream, "\n");
    return 0;
}

/** @brief Remove a zero-ref group from the index and release its retained ancestry.
 * Must run under execution ownership with scheduler_lock held. Caller frees
 * the now unreachable record outside the lock. */
static void retire_locked(struct cgroup *g)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&cgroup_account_lock, flags);
    struct cgroup **link = &index[g->id % CGROUP_INDEX_BUCKETS];
    while (*link != g) link = &(*link)->index_next;
    *link = g->index_next;
    raw_spin_unlock_irqrestore(&cgroup_account_lock, flags);
    for (struct cgroup *p = g->parent; p; p = p->parent) --p->dying;
    cgroup_put_locked(g->parent);
}

/** @brief Flush pending events by immutable key after leaving the task lock. */
void cgroup2_service(unsigned budget)
{
    while (budget--) {
        uint64_t flags, account_flags;
        raw_spin_lock_irqsave(&scheduler_lock, flags);
        raw_spin_lock_irqsave(&cgroup_account_lock, account_flags);
        struct cgroup *g = work_head;
        if (!g) {
            raw_spin_unlock_irqrestore(&cgroup_account_lock, account_flags);
            raw_spin_unlock_irqrestore(&scheduler_lock, flags);
            break;
        }
        work_head = g->work_next;
        if (!work_head) {
            work_tail = &work_head;
            __atomic_store_n(&work_pending, false, __ATOMIC_RELEASE);
        }
        g->work_next = NULL;
        g->queued = false;
        uint32_t pending = g->linked ? g->pending : 0;
        g->pending = 0;
        bool free_group = g->refs == 0;
        raw_spin_unlock_irqrestore(&cgroup_account_lock, account_flags);
        if (free_group) retire_locked(g);
        uint32_t id = g->id;
        raw_spin_unlock_irqrestore(&scheduler_lock, flags);
        if (free_group) {
            memory_oom_done(g);
            kernel_free(g->fair);
            kernel_free(g);
            continue;
        }
        if (pending & CGROUP_MEMORY_RECLAIM_BIT) {
            int result = memory_enforce(g, g->memory_max_bytes, 0, true);
            if (result == -EAGAIN) queue_locked(g, CGROUP_MEMORY_RECLAIM_BIT);
        }
        if (pending & CGROUP_MEMORY_HIGH_RECLAIM_BIT) {
            for (struct cgroup *group = g; group->parent; group = group->parent) {
                if (!group->linked || !cgroup_memory_enabled(group)) continue;
                if (memory_high_excess(group, false, NULL) &&
                    memory_reclaim_high(group, group->memory_high_bytes) == -EAGAIN)
                    queue_locked(group, CGROUP_MEMORY_HIGH_RECLAIM_BIT);
            }
        }
        /* Delivery can wake waiters; keep no borrowed group across callbacks. */
        const struct cgroup key = {.id=id};
        for (enum cgroup_file file = CG_EVENTS; pending && file < CG_FILE_COUNT; ++file) {
            if (!(pending & CGROUP_FILE_BIT(file))) continue;
            uint32_t epoch = file >= CG_CPU_MAX && file <= CG_CPU_WEIGHT_NICE ? g->cpu_epoch :
                file >= CG_MEMORY_CURRENT && file <= CG_MEMORY_SWAP_EVENTS ? g->memory_epoch : g->pids_epoch;
            struct storage_node node = cgroup_node(&key, file, epoch);
            cgroup_notify(&node, false);
            if (file == CG_EVENTS || file == CG_MEMORY_EVENTS || file == CG_MEMORY_EVENTS_LOCAL ||
                file == CG_MEMORY_SWAP_EVENTS)
                kernel_poll_readiness_notify();
        }
    }
    cgroup2_kick();
}
