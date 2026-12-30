/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <linux/sched/signal.h>
#include <linux/pid.h>
#include <reliefnt/export.h>

/** @brief Optionally invalidate OOM scans after identity changes.
 * The production scheduler supplies this allocation-free notification; small
 * independent PID fixtures may omit the scheduler's OOM object.
 */
extern void sched_oom_membership_changed(void) __attribute__((weak));

static uint64_t last_pidfd_inode;

/** @brief Allocate one unbound PID object before scheduler locking.
 * @return One caller-owned identity, or NULL on allocation failure.
 */
struct pid *sched_task_identity_prepare(void)
{
    struct pid *identity=kernel_malloc(sizeof(*identity));
    if (identity)
        *identity = (struct pid){ .count = REFCOUNT_INIT(1) };
    return identity;
}

/** @brief Transfer a prepared PID identity to one unpublished task.
 * @param task Unpublished task, nullable. @param identity Prepared reference,
 * nullable. A valid pair transfers ownership to task under serialization and
 * invalidates any in-progress OOM holder scan without acquiring another lock.
 */
void sched_task_identity_bind(struct task_struct *task, struct pid *identity)
{
    if (!task || !identity) return;
    identity->numbers[0] = (struct upid){ .nr = (int)task->pid };
    identity->level = task->pid_map_count;
    for (unsigned int i = 0; i < identity->level; ++i) {
        const struct task_pid_number *number = &task->pid_numbers[i];
        identity->numbers[i + 1] = (struct upid){ .nr = (int)number->tid, .ns = number->namespace };
    }
    if (identity->level)
        get_pid_ns(ns_of_pid(identity));
    identity->task = task;
    task->identity_token = identity;
    if (sched_oom_membership_changed) sched_oom_membership_changed();
}

/** @copydoc sched_task_identity_retain */
int sched_task_identity_retain(struct pid *identity)
{
    if (!identity) return -ESRCH;
    if (refcount_read(&identity->count) >= REFCOUNT_MAX) return -EOVERFLOW;
    return refcount_inc_not_zero(&identity->count) ? 0 : -ESRCH;
}

/** @brief Retain only a previously prepared PID identity, without heap work.
 * @param task Execution-owned task. @param out Empty required identity output.
 * @return Zero with one owned reference or -EINVAL/-ESRCH/-EOVERFLOW.
 */
int sched_task_identity_get_existing(struct task_struct *task, struct pid **out)
{
    if(!out)return -EINVAL;
    *out=NULL;
    if(!task || !task->pid || !task->identity_token)return -ESRCH;
    int rc = sched_task_identity_retain(task->identity_token);
    if (!rc) *out = task->identity_token;
    return rc;
}

/** @copydoc sched_task_pidfd_get */
int sched_task_pidfd_get(struct pid *identity, uint64_t *ino)
{
    if (!ino) return -EINVAL;
    int rc = sched_task_identity_retain(identity);
    if (rc) return rc;
    if (!identity->pidfd_inode) {
        if (last_pidfd_inode == UINT64_MAX) {
            sched_task_identity_put(identity);
            return -EOVERFLOW;
        }
        identity->pidfd_inode = ++last_pidfd_inode;
    }
    ++identity->pidfd_files;
    *ino = identity->pidfd_inode;
    return 0;
}

/** @brief Drop one OFD's watch and owned PID reference after its final close.
 * @param identity Owned pidfd reference, or NULL, under execution ownership.
 * Frees the identity only after its last reference; no I/O or lock acquisition.
 */
void sched_task_pidfd_put(struct pid *identity)
{
    if (!identity) return;
    --identity->pidfd_files;
    sched_task_identity_put(identity);
}

/** @brief Test whether an OFD watches this task's current PID identity.
 * @param task Borrowed task, or NULL, under execution ownership or scheduler_lock.
 * @return True when at least one pidfd OFD retains its identity.
 * Does not acquire locks or references; descriptor aliases share one watch.
 */
bool sched_task_pidfd_watched(const struct task_struct *task)
{
    return task && task->identity_token && task->identity_token->pidfd_files;
}

/** @brief Acquire an independent stable PID-object reference for proc lookup.
 * @param task Borrowed live task or waitable zombie under execution ownership.
 * @param out Empty destination receiving one reference, empty on failure.
 * @return Zero or negative EINVAL/ESRCH/ENOMEM. Lazy allocation runs without
 * scheduler_lock, and publishes only a completely initialized identity.
 */
int sched_task_identity_get(struct task_struct *task,struct pid **out)
{
    if(!out)return -EINVAL;
    *out=NULL;
    if(!task || !task->pid || (task->state==TASK_EXITED &&
        !(task->flags&TASK_FLAG_WAITABLE_CHILD)))return -ESRCH;
    if (!task->identity_token) {
        struct pid *identity = sched_task_identity_prepare();
        if (!identity)
            return -ENOMEM;
        sched_task_identity_bind(task, identity);
    }
    return sched_task_identity_get_existing(task, out);
}

/** @brief Resolve a retained PID object while task records are serialized.
 * @param identity Borrowed retained identity, nullable.
 * @return Borrowed task or NULL after identity invalidation; no new references.
 */
struct task_struct *sched_task_identity_task(const struct pid *identity)
{return identity ? identity->task : NULL;}

/** @brief Drop one owned identity reference, freeing only the final owner.
 * @param identity Owned identity or NULL, serialized by execution ownership
 * or scheduler_lock. Performs no backend calls or allocation.
 */
void sched_task_identity_put(struct pid *identity)
{
    put_pid(identity);
}

/** @brief Consume one PID reference, including its namespace on final release.
 * @param pid Owned PID or NULL. Serialized with task detach and namespace teardown.
 */
void put_pid(struct pid *pid)
{
    if (!pid || !refcount_dec_and_test(&pid->count))
        return;
    if (pid->level)
        put_pid_ns(ns_of_pid(pid));
    kernel_free(pid);
}
EXPORT_SYMBOL(put_pid);

/** @brief Disconnect a recycled/reaped task from every previously held proc inode.
 * @param task Stable task under execution ownership or scheduler_lock, nullable.
 * Clears ownership and the target before releasing the task's reference; also
 * invalidates an OOM holder scan. No I/O or additional lock is taken.
 */
void sched_task_identity_detach(struct task_struct *task)
{
    if(!task || !task->identity_token)return;
    struct pid *identity=task->identity_token;task->identity_token=NULL;
    identity->task=NULL;sched_task_identity_put(identity);
    if (sched_oom_membership_changed) sched_oom_membership_changed();
}

/** @brief Exchange identity targets with the PIDs of a de-threading exec.
 * @param left Stable task under scheduler_lock, required.
 * @param right Stable task under scheduler_lock, required.
 * No references are created/dropped; existing holders follow their same PID.
 * Invalidates an in-progress OOM holder scan without acquiring another lock.
 */
void sched_task_identity_swap(struct task_struct *left,struct task_struct *right)
{
    struct pid *old=left->identity_token;
    left->identity_token=right->identity_token;right->identity_token=old;
    if(left->identity_token)left->identity_token->task=left;
    if(right->identity_token)right->identity_token->task=right;
    if (sched_oom_membership_changed) sched_oom_membership_changed();
}

/** @brief Borrow the leader's stable PID while task publication is serialized.
 * @param task Live task, nullable. @return Group PID or NULL for an absent leader.
 */
struct pid *task_tgid(const struct task_struct *task)
{
    if (!task)
        return NULL;
    uint32_t group = sched_task_tgid(task);
    return task_pid(task->pid == group ? task : sched_find(group));
}
EXPORT_SYMBOL(task_tgid);

/** @brief Pin a task or thread-group identity under execution ownership.
 * @param task Borrowed live task. @param type PID, TGID, PGID or SID.
 * @return One reference for put_pid, or NULL for absent or unsupported scopes.
 */
struct pid *get_task_pid(struct task_struct *task, enum pid_type type)
{
    if (type == PIDTYPE_PID)
        return get_pid(task_pid(task));
    if (type == PIDTYPE_PGID)
        return get_pid(task_pgrp(task));
    if (type == PIDTYPE_SID)
        return get_pid(task_session(task));
    return type == PIDTYPE_TGID ? get_pid(task_tgid(task)) : NULL;
}
EXPORT_SYMBOL(get_task_pid);

/** @brief Resolve a stable identity without following reuse of its numeric ID.
 * @param pid Borrowed identity. @param type PID, TGID, PGID or SID. @return Borrowed task
 * while execution ownership is held, NULL after detach or for other scopes.
 */
struct task_struct *pid_task(struct pid *pid, enum pid_type type)
{
    struct task_struct *task = sched_task_identity_task(pid);
    if (type == PIDTYPE_PID)
        return task;
    if (pid && (type == PIDTYPE_PGID || type == PIDTYPE_SID)) {
        for (unsigned int i = 0; i < task_count; i++) {
            struct task_struct *member = tasks[i];
            if (member && member->signal && member->signal->pids[type] == pid)
                return member;
        }
        return NULL;
    }
    return type == PIDTYPE_TGID && task && task->pid == sched_task_tgid(task) ? task : NULL;
}
EXPORT_SYMBOL(pid_task);

/** @brief Borrow a PID visible in a particular namespace under execution ownership.
 * @param nr Positive local number. @param ns Viewer, NULL for the initial namespace.
 * @return Live identity or NULL. No allocation or reference change.
 */
struct pid *find_pid_ns(int nr, struct pid_namespace *ns)
{
    if (nr <= 0) return NULL;
    struct pid *pid = task_pid(pid_namespace_find_task(ns, (uint32_t)nr, true));
    if (pid) return pid;
    /* A process group or session keeps its PID alive after its leader exits. */
    for (unsigned int i = 0; i < task_count; ++i) {
        struct task_struct *member = tasks[i];
        if (pid_nr_ns(task_pgrp(member), ns) == nr) return task_pgrp(member);
        if (pid_nr_ns(task_session(member), ns) == nr) return task_session(member);
    }
    return NULL;
}
EXPORT_SYMBOL(find_pid_ns);

/** @brief Borrow a PID in the caller's namespace.
 * @param nr Local number. @return Identity or NULL under execution ownership.
 */
struct pid *find_vpid(int nr)
{
    return find_pid_ns(nr, task_active_pid_ns(sched_current_task()));
}
EXPORT_SYMBOL(find_vpid);

/** @brief Pin a PID in the caller's namespace across task-slot reuse.
 * @param nr Local number. @return Identity for put_pid or NULL.
 */
struct pid *find_get_pid(int nr)
{
    return get_pid(find_vpid(nr));
}
EXPORT_SYMBOL(find_get_pid);
