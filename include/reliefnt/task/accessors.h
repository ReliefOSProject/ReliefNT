/* Resolve inline versus shared task ownership domains. */
#ifndef RELIEFNT_TASK_ACCESSORS_H
#define RELIEFNT_TASK_ACCESSORS_H
#include <reliefnt/task/types.h>

/** @brief Initialize the anonymous inode of a newly allocated socket OFD.
 * @param file Fresh, unpublished description, never an alias.
 * @param task Creating or accepting task with stable filesystem credentials.
 * @param ino Nonzero stable socket inode number.
 * Mode is independent of umask, and the inode starts with zero timestamps.
 * No allocation or reference changes; caller owns kernel execution.
 */
static inline void task_socket_inode_init(struct task_file *file, const struct task_struct *task,
                                         uint64_t ino)
{
    file->socket_ino = ino;
    file->socket_permissions = (struct reliefos_permissions){
        .mode = 0777, .uid = task->fsuid, .gid = task->fsgid
    };
    file->socket_ctime = (struct linux_timespec){0};
}

/** @brief Retain a stable PID identity that cannot retarget on task-slot reuse.
 * @param task Live task or waitable zombie, borrowed under execution ownership.
 * @param out Empty output receiving one identity reference, empty on failure.
 * @return Zero or negative EINVAL/ESRCH/ENOMEM, without a partial task binding.
 * Lazy allocation requires task context without scheduler_lock. The task keeps
 * its own reference until reap/recycle; proc inodes keep independent references.
 */
int sched_task_identity_get(struct task_struct *task,struct pid **out);
/** @brief Retain a borrowed PID object even after its task has been reaped.
 * @param identity Caller-pinned PID object. No allocation or locking.
 * @return Zero with an independent reference, or -ESRCH/-EOVERFLOW.
 */
int sched_task_identity_retain(struct pid *identity);
/** @brief Retain an already prepared PID identity without allocating.
 * @param task Execution-owned live task. @param out Empty identity output.
 * @return Zero or -EINVAL/-ESRCH/-EOVERFLOW; success transfers one reference.
 */
int sched_task_identity_get_existing(struct task_struct *task, struct pid **out);
/** @brief Retain one OFD-owned PID reference and its stable anonymous inode.
 * @param identity Borrowed PID object under execution ownership.
 * @param ino Required kernel output receiving the stable inode number.
 * @return Zero, or -EINVAL/-ESRCH/-EOVERFLOW without retaining a reference.
 * Caller serializes identity access; no allocation or lock acquisition.
 */
int sched_task_pidfd_get(struct pid *identity, uint64_t *ino);
/** @brief Release one OFD's watch and retained PID reference on final close.
 * @param identity Owned pidfd reference, or NULL, under execution ownership.
 * Frees only the final reference; no I/O or additional locking.
 */
void sched_task_pidfd_put(struct pid *identity);
/** @brief Check whether any OFD watches this task's current identity.
 * @param task Borrowed task, or NULL, under execution ownership or scheduler_lock.
 * @return True for at least one pidfd OFD; aliases share their OFD's watch.
 * Does not acquire a lock or retain a reference.
 */
bool sched_task_pidfd_watched(const struct task_struct *task);

enum sched_pidfd_state { SCHED_PIDFD_LIVE, SCHED_PIDFD_EXITED, SCHED_PIDFD_REAPED };
/** @brief Snapshot exit and reap independently of PID or task-slot reuse.
 * @param identity Borrowed retained identity, or NULL for a reaped result.
 * @param thread Observe the leader alone rather than waiting for its group.
 * @return LIVE, EXITED for a quiescent waitable leader, or REAPED for a detached
 * identity or retired nonleader, independently of the requested scope.
 * Takes scheduler_lock internally; caller must not hold it. No refs escape.
 */
enum sched_pidfd_state sched_task_pidfd_state(const struct pid *identity, bool thread);
/** @brief Allocate an unbound PID identity before taking scheduler_lock.
 * @return One caller-owned identity, or NULL on allocation failure.
 */
struct pid *sched_task_identity_prepare(void);
/** @brief Bind a prepared identity to its unpublished task, consuming it.
 * @param task Unpublished task, nullable. @param identity Prepared owned identity,
 * nullable; a valid pair transfers the reference to the task under serialization.
 */
void sched_task_identity_bind(struct task_struct *task, struct pid *identity);
/** @brief Borrow the task currently carrying a retained PID identity.
 * @param identity Held identity, nullable, under execution ownership.
 * @return Borrowed task, or NULL after reap/recycle. Never a replacement task.
 */
struct task_struct *sched_task_identity_task(const struct pid *identity);
/** @brief Release one retained PID identity without touching task resources.
 * @param identity Owned identity, or NULL. Execution ownership required.
 * Only the last reference frees the identity; no backend I/O or allocation.
 */
void sched_task_identity_put(struct pid *identity);
/** @brief Invalidate a task's PID identity before reaping or reusing its record.
 * @param task Stable task under execution ownership or scheduler_lock, nullable.
 * Existing proc references become dead and cannot retarget a later task/PID.
 * Drops only the task's reference; no backend I/O or allocation.
 */
void sched_task_identity_detach(struct task_struct *task);
/** @brief Move retained PID identities together with exec's native PID swap.
 * @param left Stable task exchanging its PID under scheduler_lock.
 * @param right Other stable task exchanging its PID under scheduler_lock.
 * Neither pointer may be NULL. No allocation or reference-count changes;
 * retained proc identities continue to follow their original PID objects.
 */
void sched_task_identity_swap(struct task_struct *left,struct task_struct *right);

/** @brief Prepare current-task state and owned root/cwd paths for image commit.
 * @param task Current task under exclusive execution ownership; required.
 * @return Zero, a file-table error, or EAGAIN until remote siblings retire.
 * Detaches native shared FS state without losing object pins; no caller-held
 * scheduler_lock. Signal state updates take that lock internally.
 */
int sched_prepare_exec_current(struct task_struct *task);
void sched_signalfd_reconfigure(struct task_struct *task);
/** @brief Commit a prepared exec root and release the old MM ownership.
 * @param task Execution-owned current task. @param replacement Prepared root
 * whose ownership transfers to task. Releases a vfork parent and invalidates
 * OOM snapshots; caller holds no scheduler_lock across resource teardown.
 */
void sched_exec_replace_mm(struct task_struct *task, const struct mm_struct *replacement);

/* Inline storage is promoted on first sharing. All users of an ownership
 * domain must resolve through these accessors, including page-fault paths. */
/** @brief Resolve the process-wide resource limits shared by CLONE_THREAD. */
static inline struct task_rlimit_state *sched_task_limits(const struct task_struct *task)
{
    return task->shared_limits ? task->shared_limits : (struct task_rlimit_state *)&task->limits;
}

uint64_t sched_user_task_count(uint32_t uid);

static inline struct task_address_space_state *sched_task_mm(const struct task_struct *task)
{
    return task->shared_mm ? task->shared_mm : (struct task_address_space_state *)&task->address_space;
}

static inline struct mm_struct *sched_task_as(const struct task_struct *task)
{
    return &sched_task_mm(task)->as;
}

/**
 * @brief Reset shared-MM dumpability before a credential change becomes visible.
 * @param task Task changing credentials under the execution lock.
 * @param euid Next effective user ID.
 * @param egid Next effective group ID.
 * @param fsuid Next filesystem user ID.
 * @param fsgid Next filesystem group ID.
 * @param permitted Next permitted capability set.
 * Linux commit_creds uses suid_dumpable, whose default is zero.
 */
static inline void task_credentials_prepare(struct task_struct *task, uint32_t euid, uint32_t egid,
                                            uint32_t fsuid, uint32_t fsgid, uint64_t permitted)
{
    if (task->euid != euid || task->egid != egid || task->fsuid != fsuid ||
        task->fsgid != fsgid || (permitted & ~task->cap_permitted)) {
        sched_task_mm(task)->nondumpable = true;
        /* Linux commit_creds clears the parent-death signal on any effective
         * or filesystem ID change and on permitted capability gains. */
        task->pdeath_signal = 0;
        __atomic_thread_fence(__ATOMIC_RELEASE);
    }
}

static inline char *sched_task_cwd(const struct task_struct *task)
{
    return task->shared_fs ? task->shared_fs->cwd : (char *)task->cwd;
}

/** @brief Borrow the task's owned mount/root/cwd handles, honoring CLONE_FS.
 * @param task Stable task under execution ownership; required.
 * @return Mutable owned state; no references are transferred to the caller.
 */
static inline struct task_fs_paths *sched_task_paths(const struct task_struct *task)
{
    return task->shared_fs ? &task->shared_fs->paths : (struct task_fs_paths *)&task->fs_paths;
}

/** @brief Borrow the task's graph without inferring membership from its paths.
 * @param task Stable task under execution ownership, or NULL.
 * @return Its filesystem state's namespace or NULL, without taking a reference.
 */
static inline struct mnt_namespace *sched_task_namespace(const struct task_struct *task)
{
    return task ? sched_task_paths(task)->ns : NULL;
}

/** @brief Initialize an unpublished task's graph and root/cwd.
 * @param task Fresh filesystem state under execution ownership.
 * @param ns Published fallback namespace, retained unless state was inherited.
 * @return Zero, ENODEV before namespace publication, or EINVAL for partial
 * state. Fully initialized inherited state is preserved. No allocation/I/O;
 * may run while the scheduler excludes publication of the new task.
 */
int sched_task_fs_start(struct task_struct *task,struct mnt_namespace *ns);

/** @brief Copy independent graph and path references when creating an unshared task.
 * @param task New task with private filesystem state under execution ownership.
 * @param parent Stable source task whose graph and path references are borrowed.
 * No allocation; new pins are acquired before any old destination pins drop.
 */
void sched_task_fs_inherit(struct task_struct *task,const struct task_struct *parent);

/** @brief Check whether a separate process can change a task's CLONE_FS state.
 * @param task Current task under exclusive execution ownership; required.
 * @return True if any filesystem-state reference is held outside the task's
 * thread group. Borrows the scheduler task entries under execution ownership.
 */
bool sched_task_fs_shared_outside_group(const struct task_struct *task);

/** @brief Prepare a new namespace without modifying the task on failure. */
int sched_task_fs_snapshot(const struct task_struct *task, struct user_namespace *owner,
                           struct task_fs_paths *out);
/** @brief Install prepared root/cwd paths or detach shared paths in-place. */
void sched_task_fs_unshare(struct task_struct *task, struct task_fs_paths *prepared);

/** @brief Install a borrowed mount graph at its current visible root.
 * @param task Live caller under execution ownership, outside scheduler_lock.
 * @param ns Borrowed live target graph, retained before the old pins retire.
 * @return Zero, EINVAL if CLONE_FS has multiple holders, or the VFS root error.
 * Root and cwd become the new visible root; umask and descriptors stay intact.
 */
int sched_task_fs_join_namespace(struct task_struct *task, struct mnt_namespace *ns);

/** @brief Retire task graph/path pins or its one shared CLONE_FS reference.
 * @param task Quiescent task under execution ownership; nullable.
 * Clears ownership before final backend release, which may perform I/O.
 * Only the final shared holder releases the underlying graph, paths and state.
 */
void sched_task_fs_release(struct task_struct *task);

static inline uint32_t *sched_task_umask(const struct task_struct *task)
{
    return task->shared_fs ? &task->shared_fs->umask : (uint32_t *)&task->umask;
}

static inline char *sched_task_root_dir(const struct task_struct *task)
{
    return task->shared_fs ? task->shared_fs->root_dir : (char *)task->root_dir;
}

static inline const char *sched_task_root(const struct task_struct *task)
{
    const char *root = task ? sched_task_root_dir(task) : NULL;
    return root && root[0] ? root : "/";
}

static inline struct kernel_signal_action *sched_task_actions(const struct task_struct *task)
{
    return task->shared_sighand ? task->shared_sighand->actions :
        (struct kernel_signal_action *)task->signal_actions;
}

static inline uint32_t sched_task_tgid(const struct task_struct *task)
{
    return task->tgid ? task->tgid : task->pid;
}

static inline uint64_t *sched_task_process_pending(const struct task_struct *task)
{
    return task->shared_process_pending ? task->shared_process_pending :
        (uint64_t *)&task->process_pending_signals;
}

static inline uint64_t sched_task_pending(const struct task_struct *task)
{
    return task->pending_signals | *sched_task_process_pending(task);
}

static inline struct kernel_sigqueue *sched_task_process_signal_queue(struct task_struct *task)
{
    return task->shared_process_signal_queue ? task->shared_process_signal_queue :
        &task->process_signal_queue;
}

/** @brief Validate clone flags, namespace privilege and TLS before TID access.
 * @param flags Linux clone flags and optional exit signal. @param tls TLS base.
 * @return Zero or the scheduler's original validation errno; no locks or I/O.
 * Mount and UTS creation require current-scope CAP_SYS_ADMIN unless the same
 * operation creates a user namespace that owns the new scopes.
 */
int sched_clone_validate_flags(uint64_t flags,uint64_t tls);
/** @brief Clone or share a user's resources and owned filesystem paths.
 * @param frame Borrowed saved user frame, required.
 * @param flags Supported Linux clone flags and exit signal.
 * @param stack Optional new user stack, zero inherits.
 * @param parent_tid Optional writable parent-side TID address.
 * @param child_tid Optional writable child-side TID address.
 * @param tls User TLS base for CLONE_SETTLS.
 * @return Child PID or negative errno; rollback releases only child ownership.
 * Execution transaction required; takes scheduler_lock. CLONE_FS shares the
 * actual root/cwd owner; ordinary fork retains independent path references.
 * CLONE_NEWNS prepares a distinct graph before reserving a task ID.
 * User, UTS and network scopes are retained through publication or rollback.
 * NEWUSER creates an empty-map credential scope; NEWUTS copies current names.
 * NEWNET creates an empty network with a separate, initially down loopback.
 */
int64_t sched_clone_current(const struct trap_frame *frame, uint64_t flags,
                           uint64_t stack, uint64_t parent_tid,
                           uint64_t child_tid, uint64_t tls);
/**
 * @brief Native vfork(2): CLONE_VM|CLONE_VFORK|SIGCHLD through the shared
 * clone path so the caller waits for the child's exec or final exit.
 */
int64_t sched_vfork_current(const struct trap_frame *frame);
/**
 * @brief True while task is the parent blocked in a CLONE_VFORK wait.
 *
 * The link is published and cleared under scheduler_lock. Scheduler selection
 * also checks it, so an unrelated wakeup cannot return the parent to userspace.
 */
static inline bool sched_vfork_waiting(const struct task_struct *task)
{
    return task && task->vfork_child != NULL;
}
void sched_exit_group(uint32_t tgid, uint64_t code);

struct task_snapshot_info {
    uint32_t pid;
    uint32_t parent_pid;
    uint32_t state;
    uint32_t kind;
    uint32_t flags;
    uint32_t uid;
    uint32_t role;
    uint32_t session_id;
    uint32_t memory_kib;
    uint64_t cpu_ticks;
    int32_t priority;
    uint32_t pending_signals;
    uint64_t wake_tick;
    uint64_t entry;
    uint64_t cr3;
    uint64_t affinity_mask;
    char name[SCHED_TASK_NAME_LEN];
    char username[RELIEFOS_AUTH_USERNAME_LEN];
};


#endif
