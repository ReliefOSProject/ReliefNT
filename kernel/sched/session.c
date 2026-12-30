#include <linux/spinlock.h>
#include "internal.h"
#include <linux/tty.h>
#include <linux/sched/signal.h>



/**
 * @brief Bounded, always-NUL-terminated copy used for username and home identity strings.
 */
void task_copy_identity_text(char *dst, size_t cap, const char *src)
{
    size_t i = 0;
    if (!dst || cap == 0) {
        return;
    }
    while (src && src[i] && i + 1 < cap) {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = 0;
}

/**
 * @brief Clear task identity and capabilities while retaining its namespaces.
 * @param task Execution-owned task, nullable. Releases supplemental groups.
 */
void task_clear_identity(struct task_struct *task)
{
    if (!task) {
        return;
    }
    task->flags &= ~TASK_FLAG_ELEVATED_ADMIN;
    task_groups_release(task);
    task->uid = 0;
    task->gid = 0;
    task->euid = 0;
    task->egid = 0;
    task->suid = 0;
    task->sgid = 0;
    task->fsuid = 0;
    task->fsgid = 0;
    task->cap_effective = 0;
    task->cap_permitted = 0;
    task->cap_inheritable = 0;
    task->cap_bset = (UINT64_C(1) << (CAP_LAST_CAP + 1)) - 1;
    task->cap_ambient = 0;
    task->securebits = 0;
    task->role = RELIEFOS_AUTH_ROLE_NONE;
    task->session_id = 0;
    task->username[0] = 0;
    task->home[0] = 0;
}

/**
 * @brief Inherit identity and independent filesystem references from a parent.
 * @param task New task with private filesystem state under execution ownership.
 * @param parent Stable source task; NULL leaves the destination unchanged.
 * Retains supplemental groups, user, UTS and network namespaces, and mount/dentry
 * references without allocating or resolving cached path strings. The destination initially
 * has no owned credential references. Caller serializes publication with scheduler_lock.
 */
void task_copy_identity_from_parent(struct task_struct *task, const struct task_struct *parent)
{
    if (!task || !parent) {
        return;
    }
    task->user_ns = get_user_ns(parent->user_ns);
    task->uid = parent->uid;
    task->gid = parent->gid;
    task->euid = parent->euid;
    task->egid = parent->egid;
    task->suid = parent->suid;
    task->sgid = parent->sgid;
    task->fsuid = parent->fsuid;
    task->fsgid = parent->fsgid;
    task->cap_effective = parent->cap_effective;
    task->cap_permitted = parent->cap_permitted;
    task->cap_inheritable = parent->cap_inheritable;
    task->cap_bset = parent->cap_bset;
    task->cap_ambient = parent->cap_ambient;
    task->securebits = parent->securebits;
    task->no_new_privs = parent->no_new_privs;
    task->groups = parent->groups;
    task_groups_retain(task->groups);
    task->role = parent->role;
    task->session_id = parent->session_id;
    task_copy_identity_text(task->username, sizeof(task->username), parent->username);
    task_copy_identity_text(task->home, sizeof(task->home), parent->home);
    task_copy_identity_text(sched_task_root_dir(task), RELIEFOS_FS_PATH_LEN, sched_task_root(parent));
    sched_task_fs_inherit(task,parent);
}

int64_t sched_process_group_session(uint32_t process_group)
{
    if (!process_group) return -LINUX_ESRCH;
    for (uint32_t i = 0; i < task_count; ++i) {
        const struct task_struct *task = tasks[i];
        if (task && task->kind == TASK_KIND_USER && task->process_group == process_group &&
            (task->state != TASK_EXITED || (task->flags & TASK_FLAG_WAITABLE_CHILD)))
            return task->process_session;
    }
    /* Linux tty_jobctrl.c also accepts a PID whose group has no members. */
    return sched_get_process_session(process_group);
}

int sched_process_group_orphaned(uint32_t process_group)
{
    for (uint32_t i = 0; i < task_count; ++i) {
        const struct task_struct *task = tasks[i];
        if (!task || task->kind != TASK_KIND_USER || task->state == TASK_EXITED ||
            task->process_group != process_group) continue;
        const struct task_struct *parent = sched_find(task->parent_pid);
        if (parent && parent->pid > 1 &&
            (parent->state != TASK_EXITED || thread_group_pending(sched_task_tgid(parent), parent)) &&
            parent->process_group != process_group && parent->process_session == task->process_session)
            return 0;
    }
    return 1;
}

/**
 * @brief Move a caller-controlled process and recheck affected child waits.
 * @param caller_pid Calling task ID. @param pid Target process, zero for caller.
 * @param process_group Destination process group, zero for target's own group.
 * @return Zero on success or negative Linux errno.
 */
int sched_set_process_group(uint32_t caller_pid, uint32_t pid,
                            uint32_t process_group)
{
    struct task_struct *caller = sched_find(caller_pid);
    if (!caller || caller->kind != TASK_KIND_USER) return -LINUX_ESRCH;
    uint32_t caller_group = sched_task_tgid(caller);
    if (!pid) pid = caller_group;
    if (!process_group) process_group = pid;
    if ((int32_t)process_group < 0) return -LINUX_EINVAL;
    uint64_t flags;
    int result = -LINUX_ESRCH;
    struct pid *old_pgrp = NULL;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    struct task_struct *target = sched_find(pid);
    if (!target || target->kind != TASK_KIND_USER ||
        (target->state == TASK_EXITED && !(target->flags & TASK_FLAG_WAITABLE_CHILD))) goto done;
    result = -LINUX_EINVAL;
    if (sched_task_tgid(target) != pid) goto done;
    struct task_struct *parent = sched_find(target->parent_pid);
    if (parent && sched_task_tgid(parent) == caller_group) {
        result = -LINUX_EPERM;
        if (target->process_session != caller->process_session) goto done;
        result = -LINUX_EACCES;
        if (!(target->flags & TASK_FLAG_FORK_NOEXEC)) goto done;
    } else {
        result = -LINUX_ESRCH;
        if (pid != caller_group) goto done;
    }
    result = -LINUX_EPERM;
    if (target->process_session == pid) goto done;
    struct pid *pgrp = task_pid(target);
    if (process_group != pid) {
        pgrp = NULL;
        for (uint32_t i = 0; i < task_count; ++i) {
            const struct task_struct *member = tasks[i];
            if (member && member->pid != 0 && member->kind == TASK_KIND_USER &&
                (member->state != TASK_EXITED || (member->flags & TASK_FLAG_WAITABLE_CHILD)) &&
                member->process_group == process_group &&
                member->process_session == target->process_session) {
                pgrp = task_pgrp(member);
                if (pgrp) break;
            }
        }
        if (!pgrp) goto done;
    }
    if (target->process_group != process_group) {
        if (target->signal) {
            old_pgrp = task_pgrp(target);
            target->signal->pids[PIDTYPE_PGID] = get_pid(pgrp);
        }
        for (uint32_t i = 0; i < task_count; ++i) {
            struct task_struct *member = tasks[i];
            if (!member || sched_task_tgid(member) != pid) continue;
            member->process_group = process_group;
            sched_child_wait_notify_locked(member);
        }
        sched_wake_child_waiters_locked(pid);
    }
    result = 0;
done:
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    put_pid(old_pgrp);
    return result;
}

int64_t sched_get_process_group(uint32_t pid)
{
    return sched_process_identity(pid, false);
}

/**
 * @brief Create a session and recheck waits affected by the new process group.
 * @param pid Calling task ID.
 * @return New session ID or negative Linux errno.
 */
int64_t sched_create_process_session(uint32_t pid)
{
    struct task_struct *task = sched_find(pid);
    if (!task || task->kind != TASK_KIND_USER || task->state == TASK_EXITED) return -LINUX_ESRCH;
    uint32_t tgid = sched_task_tgid(task);
    uint64_t flags;
    int64_t result = -LINUX_EPERM;
    struct pid *old_pgrp = NULL, *old_session = NULL, *old_tty_pgrp = NULL;
    struct tty_struct *tty = NULL;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    if (task->process_session == tgid) goto done;
    for (uint32_t i = 0; i < task_count; ++i) {
        const struct task_struct *member = tasks[i];
        if (member && member->kind == TASK_KIND_USER &&
            (member->state != TASK_EXITED || (member->flags & TASK_FLAG_WAITABLE_CHILD)) &&
            member->process_group == tgid) goto done;
    }
    struct pid *leader = task_tgid(task);
    if (!leader || !task->signal) goto done;
    old_session = task_session(task);
    old_pgrp = task_pgrp(task);
    old_tty_pgrp = task->signal->tty_old_pgrp;
    tty = task->signal->tty;
    task->signal->pids[PIDTYPE_PGID] = get_pid(leader);
    task->signal->pids[PIDTYPE_SID] = get_pid(leader);
    task->signal->tty_old_pgrp = NULL;
    task->signal->tty = NULL;
    for (uint32_t i = 0; i < task_count; ++i) {
        struct task_struct *member = tasks[i];
        if (member && sched_task_tgid(member) == tgid) {
            member->process_session = tgid;
            member->process_group = tgid;
            sched_child_wait_notify_locked(member);
        }
    }
    sched_wake_child_waiters_locked(tgid);
    result = tgid;
done:
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    put_pid(old_session);
    put_pid(old_pgrp);
    put_pid(old_tty_pgrp);
    if (tty) tty_kref_put(tty);
    return result;
}

/**
 * @brief Return the process session of pid, or a negative error.
 */
int64_t sched_get_process_session(uint32_t pid)
{
    return sched_process_identity(pid, true);
}

/**
 * @brief Set a task's uid/role/session/username/home from user, or clear it when user is empty.
 */
void sched_set_task_identity(uint32_t pid, const struct reliefos_user_info *user,
                             uint32_t session_id)
{
    struct task_struct *task = sched_find(pid);
    if (!task) {
        return;
    }
    task->flags &= ~TASK_FLAG_ELEVATED_ADMIN;
    if (!user || !user->uid) {
        task_credentials_prepare(task, 0, 0, 0, 0, 0);
        task_clear_identity(task);
        task_copy_cwd(task, "/");
        return;
    }
    task_credentials_prepare(task, user->uid, user->uid, user->uid, user->uid, 0);
    task->uid = user->uid;
    task->gid = user->uid;
    task->euid = user->uid;
    task->egid = user->uid;
    task->suid = user->uid;
    task->sgid = user->uid;
    task->fsuid = user->uid;
    task->fsgid = user->uid;
    if (user->uid == 0) {
        const uint64_t all = task->cap_bset;
        task->cap_effective = all;
        task->cap_permitted = all;
        task->cap_inheritable = 0;
    } else {
        task->cap_effective = 0;
        task->cap_permitted = 0;
        task->cap_inheritable = 0;
    }
    task->role = user->role;
    task->cap_ambient = 0;
    task->session_id = session_id;
    task_copy_identity_text(task->username, sizeof(task->username), user->username);
    task_copy_identity_text(task->home, sizeof(task->home), user->home);
    if (user->home[0]) {
        task_copy_cwd(task, user->home);
    }
}

/**
 * @brief Apply identity to the given task and its non-service children in a session.
 */
void sched_set_session_identity(uint32_t parent_pid, const struct reliefos_user_info *user,
                                uint32_t session_id)
{
    for (uint32_t i = 0; i < task_count; ++i) {
        struct task_struct *task = tasks[i];
        if ((task->flags & TASK_FLAG_SERVICE) == 0 &&
            (task->pid == parent_pid || task->parent_pid == parent_pid)) {
            sched_set_task_identity(task->pid, user, session_id);
        }
    }
}

/**
 * @brief Clear identity and reset cwd for every non-service task in this session.
 */
void sched_clear_session_identity(uint32_t session_id)
{
    if (!session_id) {
        return;
    }
    for (uint32_t i = 0; i < task_count; ++i) {
        if (tasks[i]->session_id == session_id &&
            (tasks[i]->flags & TASK_FLAG_SERVICE) == 0) {
            task_clear_identity(tasks[i]);
            task_copy_cwd(tasks[i], "/");
        }
    }
}

/**
 * @brief Return the next session id, wrapping past zero back to 1.
 */
uint32_t sched_next_session_id(void)
{
    if (next_session_id == 0) {
        next_session_id = 1;
    }
    return next_session_id++;
}

/** @brief Release one controlling reference per signal group, including shared threads. */
void session_clear_tty(struct tty_struct *tty)
{
    for (uint32_t i = 0; i < task_count; ++i) {
        struct signal_struct *sig = tasks[i] ? tasks[i]->signal : NULL;
        if (!sig || sig->tty != tty) continue;
        sig->tty = NULL;
        tty_kref_put(tty);
    }
}
