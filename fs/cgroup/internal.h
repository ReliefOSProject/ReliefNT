/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_CGROUP_INTERNAL_H
#define RELIEFNT_CGROUP_INTERNAL_H
#include <reliefnt/cgroup.h>
#include <reliefnt/fair_group.h>
#include <reliefnt/lock.h>
#include <reliefnt/memcg.h>
#include <reliefnt/memory_pressure.h>
#include <reliefnt/storage.h>

#define CGROUP_PIDS_MAX 4194304u
#define CGROUP_PIDS_UNLIMITED UINT64_MAX
#define CGROUP_PIDS_EPOCH_MAX (UINT32_MAX >> 5)
#define CGROUP_DEVICE 203u
#define CGROUP_MAGIC 0x63677270u

enum cgroup_file {
    CG_DIR, CG_PROCS, CG_THREADS, CG_CONTROLLERS, CG_SUBTREE, CG_TYPE, CG_EVENTS, CG_STAT, CG_KILL,
    CG_CPU_STAT, CG_CPU_MAX, CG_CPU_WEIGHT, CG_CPU_WEIGHT_NICE,
    CG_MEMORY_CURRENT, CG_MEMORY_STAT, CG_MEMORY_HIGH, CG_MEMORY_MAX,
    CG_MEMORY_EVENTS, CG_MEMORY_EVENTS_LOCAL,
    CG_MEMORY_SWAP_CURRENT, CG_MEMORY_SWAP_MAX, CG_MEMORY_SWAP_EVENTS,
    CG_PIDS_MAX, CG_PIDS_CURRENT, CG_PIDS_PEAK, CG_PIDS_EVENTS, CG_PIDS_LOCAL,
    CG_FREEZE, CG_FILE_COUNT,
};

#define CGROUP_CTL_CPU    0x01u
#define CGROUP_CTL_MEMORY 0x02u
#define CGROUP_CTL_PIDS   0x04u
#define CGROUP_CTL_THREADED (CGROUP_CTL_CPU | CGROUP_CTL_PIDS)
#define CGROUP_CTL_ALL (CGROUP_CTL_THREADED | CGROUP_CTL_MEMORY)

enum cgroup_domain_type {CGROUP_DOMAIN, CGROUP_DOMAIN_THREADED, CGROUP_DOMAIN_INVALID};
enum memcg_event {MEMCG_EVENT_HIGH, MEMCG_EVENT_MAX, MEMCG_EVENT_OOM, MEMCG_EVENT_OOM_KILL,
                  MEMCG_EVENT_COUNT};
#define CGROUP_MEMORY_RECLAIM_BIT (1u << 31)
#define CGROUP_MEMORY_HIGH_RECLAIM_BIT (1u << 30)

struct cgroup_control_metadata;
struct fs_access_cred;

/* Topology/index and VFS operations require the execution writer. All task
 * membership, CPU and pids state are also serialized by scheduler_lock.
 * The accounting lock protects memory counters, references and pending work. */
struct cgroup {
    struct cgroup *parent, *children, *sibling, *index_next, *work_next;
    struct fair_group *fair;
    uint64_t refs, live, charged, limit, peak, events, local_events;
    uint64_t events_generation;
    uint32_t running;
    uint64_t cpu_user_usec, cpu_system_usec;
    uint64_t cpu_quota_usec, cpu_period_usec, cpu_window_usec, cpu_period_start_usec;
    uint64_t cpu_previous_window_usec;
    uint64_t cpu_nr_periods, cpu_nr_throttled, cpu_throttled_usec, cpu_throttle_start_usec;
    uint64_t memory_high_bytes, memory_max_bytes, memory_current;
    uint64_t memory_bytes[MEMCG_KIND_COUNT];
    uint64_t memory_events[MEMCG_EVENT_COUNT], memory_local_events[MEMCG_EVENT_COUNT];
    uint64_t memory_events_generation, memory_local_events_generation;
    uint64_t memory_swap_current, memory_swap_max_bytes;
    uint64_t memory_swap_max_events, memory_swap_fail_events, memory_swap_events_generation;
    struct pressure_cursor memory_reclaim;
    struct pressure_cursor memory_high_reclaim;
    struct oom_cursor memory_oom;
    bool memory_oom_active;
    uint32_t id, pids_epoch, cpu_epoch, memory_epoch, descendants, dying;
    uint16_t path_length, depth;
    uint32_t pending;
    uint8_t subtree_control;
    bool linked, cpu_throttled, queued;
    bool freeze_requested, freeze_effective;
    struct reliefos_permissions mode;
    struct cgroup_control_metadata *metadata;
    uint32_t control_uid, control_gid, pids_uid, pids_gid;
    char name[];
};

extern struct kernel_spinlock scheduler_lock;
extern struct kernel_spinlock cgroup_account_lock;
extern struct cgroup cgroup_root;
extern bool cgroup_nsdelegate;

/** @brief Borrow an ID-indexed object under VFS execution ownership. */
struct cgroup *cgroup_find(uint32_t id);
/** @brief Allocate and publish an empty child and its globally unique identity. */
int cgroup_mkdir(struct cgroup *parent, const char *name, const struct reliefos_permissions *mode,
                 struct cgroup **out);
/** @brief Unlink an empty group without invalidating retained task or inode pins. */
int cgroup_rmdir(struct cgroup *group);
/** @brief Acquire one more reference to a live group; caller holds scheduler_lock. */
void cgroup_get_locked(struct cgroup *group);
/** @brief Drop one reference, queuing final release; caller holds scheduler_lock. */
void cgroup_put_locked(struct cgroup *group);
/** @brief Test controller availability while holding scheduler_lock. */
bool cgroup_pids_enabled(const struct cgroup *group);
/** @brief Test whether the CPU controller is available at this group. */
bool cgroup_cpu_enabled(const struct cgroup *group);
/** @brief Test whether the memory controller is available at this group. */
bool cgroup_memory_enabled(const struct cgroup *group);
int cgroup_memory_set_limit(struct cgroup *group, uint64_t bytes, bool nonblocking, bool *applied);
/** @brief Set the soft limit, then reclaim without invoking the OOM killer. */
int cgroup_memory_set_high(struct cgroup *group, uint64_t bytes, bool nonblocking, bool *applied);
/** @brief Report the domain type implied by membership and subtree controllers.
 * @param group Borrowed group under scheduler_lock.
 * @return Domain, threaded domain, or invalid domain below a threaded domain.
 */
enum cgroup_domain_type cgroup_domain_locked(const struct cgroup *group);
void cgroup_cpu_period_sync_locked(struct cgroup *group, uint64_t now_usec);
/** @brief Switch child controller visibility atomically with fork admission.
 * @param group Borrowed live group under scheduler_lock.
 * @param enabled Whether to enable pids in its children.
 * @param uid Filesystem UID assigned to newly published pids controls.
 * @param gid Filesystem GID assigned to newly published pids controls.
 * @return Zero or negative errno without a partial controller change.
 */
int cgroup_set_subtree_locked(struct cgroup *group, uint32_t enable, uint32_t disable,
                              uint32_t uid, uint32_t gid);
/** @brief Check write DAC on the common ancestor's actual cgroup.procs inode.
 * @param group Live ancestor held by the hierarchy under execution ownership.
 * @param cred Borrowed opener credentials (current credentials for path I/O).
 * @return Zero or EACCES, without lookup, allocation or I/O under scheduler_lock.
 */
int cgroup_procs_may_write(struct cgroup *group, const struct fs_access_cred *cred);
/** @brief Move the live thread group only within the authorized hierarchy.
 * @param destination Live group with destination file write access already admitted.
 * @param pid PID or TID; zero selects the calling process.
 * @param cred Borrowed credentials for the common-ancestor check.
 * @return Zero or negative errno before any move. VFS execution ownership
 * and scheduler_lock cover both authorization and the membership update.
 */
int cgroup_move_locked(struct cgroup *destination, uint32_t pid, const struct fs_access_cred *cred,
                       const struct cgroup_namespace *ns);
/** @brief Identify a live, published user thread in the locked task table. */
bool cgroup_live_task(const struct task *task);
/** @brief Send process-directed SIGKILL to live members of a non-root subtree.
 * @param group Borrowed authorized group. Caller holds the execution writer
 * across membership traversal and signal delivery, with scheduler_lock free.
 */
void cgroup_kill_subtree(const struct cgroup *group);
/** @brief Apply a local freezer request to the group and its descendants.
 * @param group Live, non-root group under scheduler_lock and execution ownership.
 * @param freeze New local request. Schedule affected CPUs before returning.
 */
void cgroup_freeze_locked(struct cgroup *group, bool freeze);
/** @brief Report completed effective freezing under scheduler_lock. */
static inline bool cgroup_frozen_locked(const struct cgroup *group)
{
    return group->freeze_effective && !group->running;
}
/** @brief Export an inode's globally unique key for a borrowed group and epoch. */
struct storage_node cgroup_node(const struct cgroup *group, enum cgroup_file file, uint32_t epoch);
/** @brief Deliver an event-key snapshot outside scheduler_lock under execution ownership. */
void cgroup_notify(const struct storage_node *node, bool removed);
#endif
