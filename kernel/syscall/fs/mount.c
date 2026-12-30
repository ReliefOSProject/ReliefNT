/* SPDX-License-Identifier: Apache-2.0 */
#include "../internal.h"
#include <reliefnt/fuse.h>

/** @brief Resolve both endpoints of a mount move, including propagated moves.
 * @param ns Borrowed execution-owned namespace.
 * @param task Authorized caller with actual root/cwd and optional retry scope.
 * @param source User source pathname pointer, required.
 * @param target User destination pathname pointer, required.
 * @return Zero or lookup/type/cycle/busy/allocation errno; EAGAIN preserves scoped
 * operands. Local references retire on every path; no graph lock spans I/O.
 */
static int mount_move(struct mnt_namespace *ns,struct task_struct *task,uint64_t source,uint64_t target)
{
    struct vfs_lookup_result from={0},to={0};
    int rc=resolve_user_object_at_flags(ns,task,LINUX_AT_FDCWD,source,false,false,VFS_LOOKUP_FOLLOW,&from);
    if(!rc)storage_release_task_io(task->pid);
    if(!rc)rc=resolve_user_object_at_flags(ns,task,LINUX_AT_FDCWD,target,false,false,VFS_LOOKUP_FOLLOW,&to);
    if(!rc)rc=vfs_mount_move(ns,&from.path,&to.path);
    vfs_path_put(&from.path);vfs_path_put(&to.path);return rc;
}

/** @brief Resolve and retain both endpoints of a file or directory bind.
 * @param ns Authorized caller's execution-owned namespace.
 * @param task Caller with retry-stable user lookup operands.
 * @param source Required user source path. @param target Required user target.
 * @param recursive True to clone submounts beneath the resolved source.
 * @return Zero or negative lookup/type/busy/allocation errno. Local paths
 * always retire; successful attachment retains the actual source objects.
 */
static int mount_bind(struct mnt_namespace *ns,struct task_struct *task,uint64_t source,uint64_t target,
                       bool recursive)
{
    struct vfs_lookup_result from={0},to={0};
    int rc=resolve_user_object_at_flags(ns,task,LINUX_AT_FDCWD,source,false,false,VFS_LOOKUP_FOLLOW,&from);
    if(!rc)storage_release_task_io(task->pid);
    if(!rc)rc=resolve_user_object_at_flags(ns,task,LINUX_AT_FDCWD,target,false,false,VFS_LOOKUP_FOLLOW,&to);
    if(!rc)rc=recursive ? vfs_mount_bind_recursive(ns,&from.path,&to.path) :
        vfs_mount_bind(ns,&from.path,&to.path);
    vfs_path_put(&from.path);vfs_path_put(&to.path);return rc;
}

/** @brief Detach the selected visible mount and applicable propagation receivers.
 * @param ns Borrowed execution-owned namespace.
 * @param task Authorized caller retaining any retry scope.
 * @param target User target pathname pointer, required.
 * @param flags Low-32-bit Linux umount flags; nofollow is supported.
 * @return Zero or input/unsupported/lookup/busy/provider errno. MNT_DETACH
 * immediately disconnects the subtree and removable propagated mounts;
 * forced/expire operations are unsupported.
 * Only ordinary unmount can wait in sync; both discard redundant lookup refs
 * before detaching. The local path pins the provider across the operation.
 * Paths outside the mount root and inherited locked coverage return EINVAL
 * before a provider sync. Final
 * ordinary FUSE teardown waits for the daemon's DESTROY acknowledgment. A
 * disconnected FUSE mount can be detached without a persistence barrier.
 */
static int mount_unmount(struct mnt_namespace *ns,struct task_struct *task,uint64_t target,uint32_t flags)
{
    if(flags&~(MNT_FORCE|MNT_DETACH|MNT_EXPIRE|UMOUNT_NOFOLLOW))return -RELIEFOS_EINVAL;
    if((flags&MNT_EXPIRE) && (flags&(MNT_FORCE|MNT_DETACH)))return -RELIEFOS_EINVAL;
    if(flags&(MNT_FORCE|MNT_EXPIRE))return -RELIEFOS_EOPNOTSUPP;
#ifdef CONFIG_FUSE_FS
    if (task->fuse_unmount) return fuse_unmount_finish(task,NULL,0);
    struct fuse_connection *fuse=NULL;
#endif
    struct vfs_lookup_result found={0};
    int rc=resolve_user_object_at_flags(ns,task,LINUX_AT_FDCWD,target,false,false,
        flags&UMOUNT_NOFOLLOW ? 0 : VFS_LOOKUP_FOLLOW,&found);
    if(!rc && (!vfs_path_is_mount_root(&found.path) || vfs_path_mount_locked(&found.path)))rc=-LINUX_EINVAL;
    if(!rc && !(flags&MNT_DETACH))rc=vfs_path_sync(&found.path,true,false);
#ifdef CONFIG_FUSE_FS
    if ((rc==-ENOTCONN || rc==-ENODEV) && fuse_mount_disconnected(&found.path)) rc=0;
#endif
    if(!rc) {
        /* Dropping the redundant path references may drop the scope's graph
         * too. Hold our own graph reference until the detach is complete. */
        get_mnt_ns(ns);
        task_lookup_scope_cancel(task);
#ifdef CONFIG_FUSE_FS
        if (!(flags&MNT_DETACH)) {
            fuse=fuse_unmount_hold(&found.path);
            if (fuse) fuse_task_cancel(task);
        }
#endif
        rc=flags&MNT_DETACH ? vfs_mount_unmount_lazy(ns,&found.path) : vfs_mount_unmount(ns,&found.path);
        put_mnt_ns(ns);
    }
    vfs_path_put(&found.path);
#ifdef CONFIG_FUSE_FS
    if (fuse) return fuse_unmount_finish(task,fuse,rc);
#endif
    return rc;
}

/** @brief Resolve only the target and apply bind-remount attachment policy.
 * @param ns Borrowed execution-owned namespace.
 * @param task Authorized caller with retry-stable lookup operands.
 * @param target Required user mountpoint pathname.
 * @param flags Final requested flags excluding MS_BIND and MS_REMOUNT.
 * @return Zero or negative lookup/policy/busy errno. No source, filesystem
 * type or data argument is read and the shared backend is not reconfigured.
 */
static int mount_bind_remount(struct mnt_namespace *ns,struct task_struct *task,uint64_t target,uint64_t flags)
{
    struct vfs_lookup_result found={0};
    int rc=resolve_user_object_at_flags(ns,task,LINUX_AT_FDCWD,target,false,false,VFS_LOOKUP_FOLLOW,&found);
    if(!rc)rc=vfs_path_bind_remount(&found.path,flags);
    vfs_path_put(&found.path);return rc;
}

/** @brief Apply a propagation type to the selected mount or its subtree.
 * @param ns Borrowed namespace under execution ownership.
 * @param task Authorized caller with retry-stable pathname state.
 * @param target Required user mountpoint pathname, following final symlinks.
 * @param flags Propagation selector and optional recursion.
 * @return Zero or negative lookup/type errno. No other arguments are read.
 */
static int mount_propagation(struct mnt_namespace *ns,struct task_struct *task,uint64_t target,uint64_t flags)
{
    struct vfs_lookup_result found={0};
    int rc=resolve_user_object_at_flags(ns,task,LINUX_AT_FDCWD,target,false,false,VFS_LOOKUP_FOLLOW,&found);
    if(!rc)rc=vfs_mount_set_propagation(ns,&found.path,flags);
    vfs_path_put(&found.path);return rc;
}

/** @brief Validate and apply policy to the actual selected filesystem root.
 * @param ns Borrowed execution-owned namespace.
 * @param task Graph-authorized caller with retry-stable lookup scope.
 * @param target User target pathname pointer, required.
 * @param flags Final requested policy with MS_REMOUNT already stripped.
 * @param options_user Optional user filesystem data copied before use.
 * @return Zero or lookup/type/unsupported/busy/provider errno. Linux retains
 * existing atime policy when remount supplies none of its controlling bits.
 * Local path owns provider lifetime; no graph/module lock spans the callback.
 * Filesystem-owner CAP_SYS_ADMIN is checked against the resolved backend.
 * UID/GID inputs use the caller's user namespace before atomic reconfiguration.
 */
static int mount_remount(struct mnt_namespace *ns,struct task_struct *task,uint64_t target,uint64_t flags,
                         uint64_t options_user)
{
    struct vfs_lookup_result found={0};
    struct task_user_text options={0};
    char *mapped=NULL;
    int rc=task_lookup_user_text(task,options_user,VFS_PATH_MAX,true,&options);
    if(!rc)rc=resolve_user_object_at_flags(ns,task,LINUX_AT_FDCWD,target,false,false,VFS_LOOKUP_FOLLOW,&found);
    if(!rc && !task_ns_capable(task,vfs_path_user_namespace(&found.path),CAP_SYS_ADMIN))
        rc=-RELIEFOS_EPERM;
    if(!rc) {
        uint32_t node_flags=vfs_path_node(&found.path)->flags;
        const char *type=node_flags&STORAGE_NODE_FLAG_DEVPTS ? "devpts" :
            node_flags&STORAGE_NODE_FLAG_TMPFS ? "tmpfs" : node_flags&STORAGE_NODE_FLAG_PROC ? "proc" : "";
        rc=syscall_mount_options(task,vfs_path_user_namespace(&found.path),type,options.text,&mapped);
    }
    if(!rc) {
        const uint64_t atime=MS_NOATIME|MS_NODIRATIME|MS_RELATIME|MS_STRICTATIME;
        if(!(flags&atime))flags|=vfs_path_mount_flags(&found.path)&atime;
        rc=vfs_path_remount_options(&found.path,flags,mapped ? mapped : options.text);
    }
    vfs_path_put(&found.path);kernel_free(mapped);kernel_free(options.allocation);return rc;
}


/** @brief Apply a Linux mount operation using retry-stable actual objects.
 * @param ns Borrowed live namespace under execution ownership.
 * @param task Calling task, required; graph operations check graph-owner CAP_SYS_ADMIN.
 * @param number Linux MOUNT, UMOUNT2 or filesystem-context operation number.
 * @param a0 User source/label, or unmount target pointer; ignored for remount
 * and propagation changes.
 * @param a1 Mount target pointer, or unmount low-32-bit flags.
 * @param a2 User filesystem type; ignored for bind/remount/move/propagation/unmount.
 * @param a3 Native mount flags; ignored for unmount. Legacy magic and the
 * MS_SILENT diagnostic hint never become attachment policy or move selectors.
 * @param a4 Optional user mount data; ignored for bind, bind remount, move
 * propagation changes and unmount.
 * @return Zero or negative Linux errno/internal EAGAIN. Text and lookup state
 * remain scope-owned across waits; temporary unscoped allocations are always
 * freed. The resulting graph owns backend lifetime, without target prefixes.
 * tmpfs/devpts creation captures the caller's user scope. sysfs captures the
 * current network's user owner. Other backends use their initial resource
 * owner. Remount authorizes the actual backend owner.
 * Context parameter writes are descriptor operations; commit checks its owner.
 */
int64_t syscall_mount_control(struct mnt_namespace *ns,struct task_struct *task,uint64_t number,
                                 uint64_t a0,uint64_t a1,uint64_t a2,uint64_t a3,uint64_t a4)
{
    if(!task)return -RELIEFOS_EPERM;
    if(number==__NR_fsconfig || number==__NR_open_tree || number==__NR_mount_setattr)
        return syscall_new_mount_control(ns,task,number,a0,a1,a2,a3,a4);
    if(!task || !task_ns_capable(task,ns ? ns->user_ns : NULL,CAP_SYS_ADMIN))return -RELIEFOS_EPERM;
    if(!ns)return -RELIEFOS_ENOENT;
    if(number==__NR_fsopen || number==__NR_fspick || number==__NR_fsmount || number==__NR_move_mount) {
        return syscall_new_mount_control(ns,task,number,a0,a1,a2,a3,a4);
    }
    if (task->landlock_domain) return -RELIEFOS_EPERM;
    if(number==LINUX_SYS_UMOUNT2)return mount_unmount(ns,task,a0,(uint32_t)a1);
    if(number!=LINUX_SYS_MOUNT)return -RELIEFOS_ENOSYS;
    if((a3&MS_MGC_MSK)==MS_MGC_VAL)a3&=~MS_MGC_MSK;
    a3&=~MS_SILENT;
    if(a3&MS_REMOUNT) {
        if(a3&MS_BIND)return mount_bind_remount(ns,task,a1,a3&~(MS_REMOUNT|MS_BIND));
        return mount_remount(ns,task,a1,a3&~MS_REMOUNT,a4);
    }
    if(a3&MS_BIND)return a3&~(MS_BIND|MS_REC) ? -RELIEFOS_EOPNOTSUPP :
        mount_bind(ns,task,a0,a1,(a3&MS_REC)!=0);
    if(a3&VFS_PROPAGATION_MASK)return mount_propagation(ns,task,a1,a3);
    if(a3&MS_MOVE)return a3!=MS_MOVE ? -RELIEFOS_EOPNOTSUPP : mount_move(ns,task,a0,a1);
    const uint64_t supported=MS_RDONLY|MS_NOSUID|MS_NODEV|MS_NOEXEC|MS_NOSYMFOLLOW|MS_SYNCHRONOUS|MS_DIRSYNC|
        MS_NOATIME|MS_NODIRATIME|MS_RELATIME|MS_STRICTATIME|MS_LAZYTIME;
    if(a3&~supported)return -RELIEFOS_EOPNOTSUPP;
    struct task_user_text type={0},source={0},options={0};struct vfs_lookup_result target={0};
    struct mount *mount=NULL;
    int rc=task_lookup_user_text(task,a2,VFS_NAME_MAX+1,false,&type);
    if(!rc)rc=task_lookup_user_text(task,a0,VFS_PATH_MAX,true,&source);
    if(!rc)rc=task_lookup_user_text(task,a4,VFS_PATH_MAX,true,&options);
    if(!rc)rc=resolve_user_object_at_flags(ns,task,LINUX_AT_FDCWD,a1,false,false,VFS_LOOKUP_FOLLOW,&target);
    if(!rc && vfs_path_node(&target.path)->type!=RELIEFOS_FS_TYPE_DIR)rc=-RELIEFOS_ENOTDIR;
    uint64_t flags=a3;
    if(!(flags&MS_NOATIME))flags|=MS_RELATIME;
    if(flags&MS_STRICTATIME)flags&=~(MS_NOATIME|MS_RELATIME);
    storage_set_io_async_context(false);
    if(!rc)storage_release_task_io(task->pid);
    if(!rc)rc=fs_context_mount(type.text,source.text,options.text,flags,&mount);
    if(!rc)rc=vfs_mount_set_flags(mount,flags&(VFS_MOUNT_POLICY_MASK|MS_STRICTATIME));
    if(!rc)rc=vfs_mount_attach(ns,mount,&target.path);
    vfs_mount_put(mount);vfs_path_put(&target.path);
    kernel_free(type.allocation);kernel_free(source.allocation);kernel_free(options.allocation);return rc;
}
