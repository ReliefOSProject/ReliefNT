/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/cgroup.h>
#include <reliefnt/devpts.h>
#include <reliefnt/pstore.h>
#include "../internal.h"
#include <reliefnt/devfs.h>
#include <reliefnt/procfs.h>
#include <reliefnt/pid_namespace.h>
#include <reliefnt/inventory.h>
#include <reliefnt/net_namespace.h>
#include <reliefnt/fat_options.h>
#include <reliefnt/fuse.h>

/** @brief Resolve both endpoints of a mount move, including propagated moves.
 * @param ns Borrowed execution-owned namespace.
 * @param task Authorized caller with actual root/cwd and optional retry scope.
 * @param source User source pathname pointer, required.
 * @param target User destination pathname pointer, required.
 * @return Zero or lookup/type/cycle/busy/allocation errno; EAGAIN preserves scoped
 * operands. Local references retire on every path; no graph lock spans I/O.
 */
static int mount_move(struct vfs_namespace *ns,struct task *task,uint64_t source,uint64_t target)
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
static int mount_bind(struct vfs_namespace *ns,struct task *task,uint64_t source,uint64_t target,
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
static int mount_unmount(struct vfs_namespace *ns,struct task *task,uint64_t target,uint32_t flags)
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
        vfs_namespace_get(ns);
        task_lookup_scope_cancel(task);
#ifdef CONFIG_FUSE_FS
        if (!(flags&MNT_DETACH)) {
            fuse=fuse_unmount_hold(&found.path);
            if (fuse) fuse_task_cancel(task);
        }
#endif
        rc=flags&MNT_DETACH ? vfs_mount_unmount_lazy(ns,&found.path) : vfs_mount_unmount(ns,&found.path);
        vfs_namespace_put(ns);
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
static int mount_bind_remount(struct vfs_namespace *ns,struct task *task,uint64_t target,uint64_t flags)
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
static int mount_propagation(struct vfs_namespace *ns,struct task *task,uint64_t target,uint64_t flags)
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
static int mount_remount(struct vfs_namespace *ns,struct task *task,uint64_t target,uint64_t flags,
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


/** @brief Construct one supported backend without publishing a pathname alias.
 * @param ns Borrowed execution-owned namespace for block-source resolution.
 * @param task Authorized caller whose fsuid/fsgid own a new tmpfs/devpts root.
 * @param source Copied kernel source label; its user pointer is passed separately.
 * @param source_user Original user source pathname for a disk filesystem.
 * @param type Copied filesystem type, empty for existing native detection.
 * @param options Copied filesystem-specific options.
 * @param flags Final mount policy without operation bits.
 * @param out Receives one owned detached mount, empty on failure.
 * @return Zero or unsupported/device/lookup/provider errno. Source resolution
 * retains its actual standard block node across waits; no name parsing to
 * choose a disk. Disk metadata I/O is synchronous and no graph lock is held.
 */
static int mount_backend(struct vfs_namespace *ns,struct task *task,const char *source,uint64_t source_user,
                             const char *type,const char *options,uint64_t flags,struct vfs_mount **out)
{
#ifdef CONFIG_FUSE_FS
    int fuse_type=fuse_mount_type(type);
    if (fuse_type==1) return fuse_mount(task,source,type,options,flags,NULL,out);
    if (fuse_type==2) {
        struct vfs_lookup_result found={0};
        int rc=resolve_user_object_at_flags(ns,task,LINUX_AT_FDCWD,source_user,false,false,VFS_LOOKUP_FOLLOW,&found);
        if (!rc) {
            const struct storage_node *node=vfs_path_node(&found.path);
            struct storage_node device;
            if (node->flags&STORAGE_NODE_FLAG_RDEV) {
                struct linux_stat_abi status;
                rc=vfs_path_stat(&found.path,&status);
                if (!rc && (status.st_mode&LINUX_S_IFMT)!=LINUX_S_IFBLK) rc=-LINUX_ENOTBLK;
                if (!rc) rc=devfs_lookup_rdev(LINUX_S_IFBLK,status.st_rdev,&device);
                if (!rc) node=&device;
            }
            if (!rc) rc=fuse_mount(task,source,type,options,flags,node,out);
        }
        vfs_path_put(&found.path);
        return rc;
    }
#endif
    if(!__builtin_strcmp(type,"cgroup2"))return cgroup2_create_vfs_mount(source,flags,options,out);
    if(!__builtin_strcmp(type,"devpts"))return devpts_create_vfs_mount(source,flags,options,task->fsuid,task->fsgid,out);
    if(!__builtin_strcmp(type,"devtmpfs"))return devtmpfs_create_vfs_mount(source,flags,options,out);
#ifdef CONFIG_PSTORE
    if(!__builtin_strcmp(type,"pstore"))return pstore_create_mount(source,flags,options,out);
#endif
    if(!__builtin_strcmp(type,"tmpfs"))return storage_new_tmpfs_mount(source,flags,options,task->fsuid,task->fsgid,out);
    if(!__builtin_strcmp(type,"proc")) {
        if(flags&(VFS_SUPER_POLICY_MASK&~MS_RDONLY))return -RELIEFOS_EOPNOTSUPP;
        return proc_create_vfs_mount_in_namespace(task->pid_ns,options,out);
    }
    /* The ext3 engine always uses ordered metadata transactions. Consume only
     * that supported mode before the common FAT option validation/application. */
    if (!__builtin_strcmp(type,"ext3") && !__builtin_strcmp(options,"data=ordered"))
        options="";
    if (options[0]) {
        if (__builtin_strcmp(type,"vfat") && __builtin_strcmp(type,"exfat"))
            return -RELIEFOS_EOPNOTSUPP;
        struct fat_mount_options parsed = {0};
        int result = fat_options_parse(options, &parsed);
        if (result) return result;
    }
    int rc;
    if(!__builtin_strcmp(type,"sysfs"))rc=sysfs_create_vfs_mount(out);
    else if(!__builtin_strcmp(type,"devfs"))rc=devfs_create_vfs_mount(out);
    else {
        struct vfs_lookup_result found={0};
        rc=resolve_user_object_at_flags(ns,task,LINUX_AT_FDCWD,source_user,false,false,VFS_LOOKUP_FOLLOW,&found);
        if(!rc) {
            const struct storage_node *node=vfs_path_node(&found.path);
            struct storage_node device;
            if(node->flags&STORAGE_NODE_FLAG_RDEV) {
                struct linux_stat_abi status;rc=vfs_path_stat(&found.path,&status);
                if(!rc && (status.st_mode&LINUX_S_IFMT)!=LINUX_S_IFBLK)rc=-LINUX_ENOTBLK;
                if(!rc)rc=devfs_lookup_rdev(LINUX_S_IFBLK,status.st_rdev,&device);
                if(!rc)node=&device;
            }
            if(!rc && !(node->flags&STORAGE_NODE_FLAG_DEV_BLOCK))rc=-LINUX_ENOTBLK;
            if(!rc) {
                int32_t partition=STORAGE_BLOCK_PARTITION(node->volume_id);
                rc=storage_new_block_mount(STORAGE_BLOCK_DISK_ID(node->volume_id),
                    (uint32_t)partition,type[0] ? type : NULL,flags,out);
                if (!rc) rc = storage_mount_fat_options(*out, options, task->fsuid, task->fsgid,
                                                       *sched_task_umask(task));
                if (rc && *out) { vfs_mount_put(*out); *out = NULL; }
            }
        }
        vfs_path_put(&found.path);return rc;
    }
    /* Generated providers can carry independent attachment restrictions.
     * They expose no mutable shared sync/dirsync/lazytime backend policy. */
    if(!rc && (flags&(VFS_SUPER_POLICY_MASK&~MS_RDONLY))) {
        rc=-RELIEFOS_EOPNOTSUPP;
        if(rc){vfs_mount_put(*out);*out=NULL;}
    }
    return rc;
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
int64_t syscall_mount_control(struct vfs_namespace *ns,struct task *task,uint64_t number,
                                 uint64_t a0,uint64_t a1,uint64_t a2,uint64_t a3,uint64_t a4)
{
    if(!task)return -RELIEFOS_EPERM;
    if(number==__NR_fsconfig)
        return syscall_new_mount_control(ns,task,number,a0,a1,a2,a3,a4);
    if(!task || !task_ns_capable(task,ns ? ns->user_ns : NULL,CAP_SYS_ADMIN))return -RELIEFOS_EPERM;
    if(!ns)return -RELIEFOS_ENOENT;
    if(number==__NR_fsopen || number==__NR_fsmount || number==__NR_move_mount) {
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
    const uint64_t supported=MS_RDONLY|MS_NOSUID|MS_NODEV|MS_NOEXEC|MS_SYNCHRONOUS|MS_DIRSYNC|
        MS_NOATIME|MS_NODIRATIME|MS_RELATIME|MS_STRICTATIME|MS_LAZYTIME;
    if(a3&~supported)return -RELIEFOS_EOPNOTSUPP;
    struct task_user_text type={0},source={0},options={0};struct vfs_lookup_result target={0};
    struct vfs_mount *mount=NULL;
    char *mapped=NULL;
    struct user_namespace *owner=NULL;
    int rc=task_lookup_user_text(task,a2,VFS_NAME_MAX+1,true,&type);
    if(!rc) {
        if(!__builtin_strcmp(type.text,"tmpfs") || !__builtin_strcmp(type.text,"devpts"))
            owner=task->user_ns;
        else if(!__builtin_strcmp(type.text,"proc"))
            owner=task->pid_ns ? task->pid_ns->owner : NULL;
        else if(!__builtin_strcmp(type.text,"sysfs"))
            owner=task->net_ns ? task->net_ns->user_ns : NULL;
        else if(!__builtin_strcmp(type.text,"cgroup2"))
            owner=cgroup_namespace_owner(task->cgroup_ns);
        if(!task_ns_capable(task,owner,CAP_SYS_ADMIN))rc=-RELIEFOS_EPERM;
    }
    if(!rc)rc=task_lookup_user_text(task,a0,VFS_PATH_MAX,true,&source);
    if(!rc)rc=task_lookup_user_text(task,a4,VFS_PATH_MAX,true,&options);
    if(!rc)rc=syscall_mount_options(task,owner,type.text,options.text,&mapped);
    if(!rc)rc=resolve_user_object_at_flags(ns,task,LINUX_AT_FDCWD,a1,false,false,VFS_LOOKUP_FOLLOW,&target);
    if(!rc && vfs_path_node(&target.path)->type!=RELIEFOS_FS_TYPE_DIR)rc=-RELIEFOS_ENOTDIR;
    uint64_t flags=a3;
    if(!(flags&MS_NOATIME))flags|=MS_RELATIME;
    if(flags&MS_STRICTATIME)flags&=~(MS_NOATIME|MS_RELATIME);
    storage_set_io_async_context(false);
    if(!rc)storage_release_task_io(task->pid);
    if(!rc)rc=mount_backend(ns,task,source.text,a0,type.text,mapped ? mapped : options.text,flags,&mount);
    if(!rc)rc=vfs_mount_set_user_namespace(mount,owner);
    if(!rc)rc=vfs_mount_set_flags(mount,flags&(VFS_MOUNT_POLICY_MASK|MS_STRICTATIME));
    if(!rc)rc=vfs_mount_attach(ns,mount,&target.path);
    vfs_mount_put(mount);vfs_path_put(&target.path);
    kernel_free(mapped);kernel_free(type.allocation);kernel_free(source.allocation);kernel_free(options.allocation);return rc;
}
