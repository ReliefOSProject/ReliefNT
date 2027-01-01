/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"

/** @brief Attach the fallback graph and root/cwd to an unpublished task.
 * @param task New task under execution ownership, not yet runnable.
 * @param ns Borrowed published namespace, retained for fresh state only.
 * @return Zero, EINVAL for partial state or ENODEV without a namespace. Fully
 * inherited state remains unchanged. No allocation or filesystem I/O.
 */
int sched_task_fs_start(struct task *task,struct vfs_namespace *ns)
{
    if(!task)return -22;
    struct task_fs_paths *paths=sched_task_paths(task);
    bool root=vfs_path_node(&paths->root)!=NULL,cwd=vfs_path_node(&paths->cwd)!=NULL;
    if(root && cwd && paths->ns)return 0;
    if(root || cwd || paths->ns)return -22;
    if(!ns || !ns->root)return -19;
    struct vfs_path initial={0};int rc=vfs_namespace_root(ns,&initial);if(rc)return rc;
    paths->ns=vfs_namespace_get(ns);
    paths->root=initial;vfs_path_get(&initial,&paths->cwd);return 0;
}

/** @brief Release path and namespace ownership after detaching the state.
 * @param paths Owned state, possibly empty. Final puts may invoke providers.
 */
void sched_task_fs_paths_put(struct task_fs_paths *paths)
{
    struct task_fs_paths old = *paths;
    *paths = (struct task_fs_paths){0};
    vfs_path_put(&old.root);
    vfs_path_put(&old.cwd);
    vfs_namespace_put(old.ns);
}

/** @brief Retain existing filesystem paths without copying their graph.
 * @param source Borrowed filesystem state. @return Independent owned handles.
 */
static struct task_fs_paths task_fs_paths_get(const struct task_fs_paths *source)
{
    struct task_fs_paths paths = {.ns = vfs_namespace_get(source->ns)};
    vfs_path_get(&source->root, &paths.root);
    vfs_path_get(&source->cwd, &paths.cwd);
    return paths;
}

/** @brief Retain a graph and exact root/cwd, including covered or detached paths.
 * @param task New task with private filesystem state; execution-owned.
 * @param parent Stable source task, borrowed, including shared CLONE_FS state.
 * Acquires all references before releasing old destination handles. No allocation;
 * source lifetime remains independent of child creation or later rollback.
 */
void sched_task_fs_inherit(struct task *task,const struct task *parent)
{
    struct task_fs_paths next = task_fs_paths_get(sched_task_paths(parent));
    struct task_fs_paths *target = sched_task_paths(task), old = *target;
    *target = next;
    sched_task_fs_paths_put(&old);
}

/** @brief Stage a new mount namespace while retaining the exact source paths.
 * @param task Borrowed source, including any CLONE_FS shared state.
 * @param owner Borrowed user scope to own the new graph, NULL for initial.
 * @param out Empty destination for the owned cloned state.
 * @return Zero or negative errno. On failure all tentative references are put.
 */
int sched_task_fs_snapshot(const struct task *task, struct user_namespace *owner,
                           struct task_fs_paths *out)
{
    const struct task_fs_paths *source = sched_task_paths(task);
    if (!source->ns) return -LINUX_ENODEV;
    struct task_fs_paths paths = {0};
    vfs_path_get(&source->root, &paths.root);
    vfs_path_get(&source->cwd, &paths.cwd);
    int rc = vfs_namespace_clone_owned(source->ns, owner, &paths.root, &paths.cwd, &paths.ns);
    if (rc) sched_task_fs_paths_put(&paths);
    else *out = paths;
    return rc;
}

/** @brief Drop one shared filesystem-state reference, including its final pins.
 * @param shared Detached shared state owned by this reference, or NULL.
 */
static void task_shared_fs_put(struct task_fs_state *shared)
{
    if (!shared || __atomic_sub_fetch(&shared->references, 1, __ATOMIC_SEQ_CST)) return;
    sched_task_fs_paths_put(&shared->paths);
    kernel_free(shared);
}

/** @brief Replace only the calling task's filesystem state after preparation.
 * @param task Execution-owned caller with validated flags and capability.
 * @param new_namespace Snapshot the mount graph as well as separating CLONE_FS.
 * @param owner Borrowed authority scope for a new graph, ignored for CLONE_FS.
 * @return Zero or negative errno; failures leave every old owner unchanged.
 */
int sched_task_fs_unshare(struct task *task, bool new_namespace, struct user_namespace *owner)
{
    struct task_fs_state *shared = task->shared_fs;
    struct task_fs_paths next = {0};
    if (new_namespace) {
        int rc = sched_task_fs_snapshot(task, owner, &next);
        if (rc) return rc;
    } else {
        if (!shared) return 0;
        next = task_fs_paths_get(&shared->paths);
    }

    if (shared) {
        task->umask = shared->umask;
        __builtin_memcpy(task->cwd, shared->cwd, sizeof(task->cwd));
        __builtin_memcpy(task->root_dir, shared->root_dir, sizeof(task->root_dir));
    }
    struct task_fs_paths old = task->fs_paths;
    task->fs_paths = next;
    task->shared_fs = NULL;
    sched_task_fs_paths_put(&old);
    task_shared_fs_put(shared);
    return 0;
}

/** @brief Replace the caller's graph and paths after pinning the target root.
 * @param task Live caller under execution ownership outside scheduler_lock.
 * @param ns Borrowed target graph.
 * @return Zero or negative errno without changing paths on failure.
 */
int sched_task_fs_join_namespace(struct task *task, struct vfs_namespace *ns)
{
    if (task->shared_fs && task->shared_fs->references != 1) return -LINUX_EINVAL;
    struct task_fs_paths next = {.ns = vfs_namespace_get(ns)};
    int rc = vfs_namespace_root(next.ns, &next.root);
    if (rc) { sched_task_fs_paths_put(&next); return rc; }
    vfs_path_get(&next.root, &next.cwd);

    struct task_fs_paths *paths = sched_task_paths(task), old = *paths;
    *paths = next;
    task_copy_identity_text(sched_task_root_dir(task), sizeof(task->root_dir), "/");
    task_copy_cwd(task, "/");
    sched_task_fs_paths_put(&old);
    return 0;
}

/** @brief Check whether a separate process can change a task's CLONE_FS state.
 * @param task Current task under exclusive execution ownership; required.
 * @return True if any filesystem-state reference is held outside the task's
 * thread group. Borrows the scheduler task entries under execution ownership.
 */
bool sched_task_fs_shared_outside_group(const struct task *task)
{
    const struct task_fs_state *shared = task->shared_fs;
    if (!shared || shared->references == 1) return false;

    uint32_t group = sched_task_tgid(task);
    for (uint32_t i = 0; i < task_count; ++i) {
        const struct task *peer = tasks[i];
        if (peer->shared_fs == shared && sched_task_tgid(peer) != group)
            return true;
    }
    return false;
}

/** @brief Release the task's graph and path ownership, honoring CLONE_FS.
 * @param task Quiescent task under execution ownership, or NULL.
 * Detaches state before final path and graph puts, which may perform I/O.
 * Nonfinal shared holders drop only their shared state reference.
 */
void sched_task_fs_release(struct task *task)
{
    if(!task)return;
    struct task_fs_state *shared = task->shared_fs;
    task->shared_fs = NULL;
    if (shared) task_shared_fs_put(shared);
    else sched_task_fs_paths_put(&task->fs_paths);
}
