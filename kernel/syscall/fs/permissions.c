/* SPDX-License-Identifier: Apache-2.0 */
#include "../internal.h"
#include <reliefnt/time.h>
#include <reliefnt/user_namespace.h>

/** @brief Translate both ownership inputs before any provider mutation.
 * @param task Borrowed calling task with stable user namespace credentials.
 * @param uid In/out local user ID, replaced by its global ID on success.
 * @param gid In/out local group ID, replaced by its global ID on success.
 * @return Zero or EINVAL for an unmapped specified ID. UINT32_MAX preserves
 * its no-change meaning. Allocation-free and leaves both inputs on failure.
 */
static int permissions_chown_ids(const struct task *task,uint32_t *uid,uint32_t *gid)
{
    uint32_t mapped_uid=user_namespace_id_to_kernel(task->user_ns,false,*uid);
    uint32_t mapped_gid=user_namespace_id_to_kernel(task->user_ns,true,*gid);
    if((*uid!=UINT32_MAX && mapped_uid==UINT32_MAX) ||
       (*gid!=UINT32_MAX && mapped_gid==UINT32_MAX))return -RELIEFOS_EINVAL;
    *uid=mapped_uid;*gid=mapped_gid;return 0;
}

/** @brief Change the anonymous socket inode, never the bound pathname inode.
 * @param task Borrowed caller with stable filesystem credentials.
 * @param file Canonical socket OFD, stable against final close.
 * @param mode Requested permission and special bits.
 * @return Zero with mode and ctime updated, or EPERM without mutation.
 * CAP_FOWNER needs an owner UID mapped into the caller's user namespace.
 * CAP_FSETID needs both IDs mapped to retain SGID on an unrelated group.
 * Exclusive kernel execution serializes updates with stat and bind.
 */
static int permissions_chmod_socket(const struct task *task, struct task_file *file, uint32_t mode)
{
    struct reliefos_permissions *value = &file->socket_permissions;
    bool uid_mapped = user_namespace_id_from_kernel(task->user_ns, false, value->uid) != UINT32_MAX;
    if (task->fsuid != value->uid && !(uid_mapped && task_ns_capable(task, task->user_ns, CAP_FOWNER)))
        return -RELIEFOS_EPERM;
    mode &= 07777u;
    if ((mode & 02000u) && !task_in_group(task, value->gid, false) &&
        !(uid_mapped && task_ns_capable(task, task->user_ns, CAP_FSETID) &&
          user_namespace_id_from_kernel(task->user_ns, true, value->gid) != UINT32_MAX))
        mode &= ~02000u;
    value->mode = mode;
    time_realtime_snapshot(&file->socket_ctime);
    return 0;
}

/** @brief Apply chmod/chown to the original descriptor without name replay.
 * @param task Borrowed calling task with dispatcher-owned OFD/PTY admission.
 * @param fd Descriptor number, possibly closed/reused since admission.
 * @param chmod Select mode change instead of ownership change.
 * @param value Mode or namespace-local user ID.
 * @param gid Namespace-local group ID; UINT32_MAX preserves it.
 * @return Zero or negative errno. O_PATH is rejected for descriptor variants.
 * Builtin implicit terminals and materialized builtin device descriptions use
 * their admitted inode identity, independent of a displayed pathname;
 * chmod on a socket updates its anonymous inode, not the bind path;
 * all opened path objects retain the provider across metadata I/O. The original
 * descriptor is validated before both ownership inputs are mapped to global
 * IDs, preserving descriptor/type error precedence.
 */
static int permissions_fd(struct task *task,int fd,bool chmod,uint32_t value,uint32_t gid)
{
    struct task_file *file=task_file_for_io(task,fd);
    const struct vfs_path *path=NULL;
    if(file) {
        if(file->flags&TASK_FILE_FLAG_PATH)return -RELIEFOS_EBADF;
        if(chmod && file->socket_ino)return permissions_chmod_socket(task,file,value);
        path=&file->path_ref;
    } else {
        struct task_pty_fd *endpoint=task_pty_for_io(task,fd);
        if(endpoint && endpoint->description)path=&endpoint->description->path_ref;
    }
    bool held_path=path && vfs_path_node(path);
    struct storage_node node;const char *intrinsic="builtin-device";
    if(!held_path) {
        if(file) {
            if(!(file->flags&(TASK_FILE_FLAG_DEV_NODE|TASK_FILE_FLAG_DEV_NULL)) ||
               !(file->node.flags&STORAGE_NODE_FLAG_DEV_NODE))return -RELIEFOS_EOPNOTSUPP;
            node=file->node;
        } else {
            int rc=task_pty_node_for_fd(task,fd,&node,&intrinsic);
            if(rc)return rc;
        }
    }
    if(!chmod) {
        if(held_path && (vfs_path_mount_flags(path)&MS_RDONLY))return -RELIEFOS_EROFS;
        int rc=permissions_chown_ids(task,&value,&gid);
        if(rc)return rc;
    }
    if(held_path)return chmod ? fs_permissions_chmod_path(task,path,value) :
        fs_permissions_chown_path(task,path,value,gid);
    return chmod ? fs_virtual_chmod(task,intrinsic,&node,value) :
        fs_virtual_chown(task,intrinsic,&node,value,gid);
}

/** @brief Dispatch Linux DAC checks and permission/ownership changes.
 * @param ns Borrowed shared namespace under execution ownership.
 * @param task Borrowed calling task with stable credentials.
 * @param number ACCESS/FACCESSAT/FACCESSAT2 or chmod/chown family number.
 * @param a0 Path address or descriptor, according to the Linux ABI.
 * @param a1 Mode/user ID or at-path address.
 * @param a2 Group ID, at-mode or at-user ID.
 * @param a3 At-group ID or extended chmod/access flags.
 * @param a4 FCHOWNAT flags.
 * @return Zero or negative errno. Search checks and final authorization use
 * actual retained objects; real IDs are used by access unless AT_EACCESS.
 * Ownership inputs are namespace-local and both are translated after lookup
 * succeeds. Unmapped specified IDs return EINVAL before provider mutation.
 * Empty-path fchmodat2 can address a socket's anonymous inode directly.
 * Common resolver state retains operands across I/O, with no graph/module
 * spinlock held by this dispatcher or across provider callbacks.
 */
int64_t syscall_permissions(struct vfs_namespace *ns,struct task *task,uint64_t number,
                              uint64_t a0,uint64_t a1,uint64_t a2,uint64_t a3,uint64_t a4)
{
    if(!task)return -RELIEFOS_ESRCH;
    if(number==LINUX_SYS_FCHMOD || number==LINUX_SYS_FCHOWN)
        return permissions_fd(task,(int32_t)a0,number==LINUX_SYS_FCHMOD,(uint32_t)a1,(uint32_t)a2);
    bool access=number==LINUX_SYS_ACCESS || number==LINUX_SYS_FACCESSAT || number==LINUX_SYS_FACCESSAT2;
    bool chmod=number==LINUX_SYS_CHMOD || number==LINUX_SYS_FCHMODAT || number==LINUX_SYS_FCHMODAT2;
    bool at=number==LINUX_SYS_FACCESSAT || number==LINUX_SYS_FACCESSAT2 ||
        number==LINUX_SYS_FCHMODAT || number==LINUX_SYS_FCHMODAT2 || number==LINUX_SYS_FCHOWNAT;
    if(!access && !chmod && number!=LINUX_SYS_CHOWN && number!=LINUX_SYS_LCHOWN && number!=LINUX_SYS_FCHOWNAT)
        return -RELIEFOS_ENOSYS;
    uint32_t flags=number==LINUX_SYS_FCHOWNAT ? (uint32_t)a4 :
        number==LINUX_SYS_FACCESSAT2 || number==LINUX_SYS_FCHMODAT2 ? (uint32_t)a3 : 0;
    uint32_t supported=LINUX_AT_SYMLINK_NOFOLLOW|LINUX_AT_EMPTY_PATH;
    if(access)supported|=LINUX_AT_EACCESS;
    if(flags&~supported)return -RELIEFOS_EINVAL;
    uint32_t value=(uint32_t)(at ? a2 : a1),gid=(uint32_t)(at ? a3 : a2);
    if(access && (value&~7u))return -RELIEFOS_EINVAL;
    bool real_ids=access && !(flags&LINUX_AT_EACCESS);
    uint32_t follow=number==LINUX_SYS_LCHOWN || (flags&LINUX_AT_SYMLINK_NOFOLLOW) ? 0 : VFS_LOOKUP_FOLLOW;
    struct vfs_lookup_result found={0};
    int rc;
    if(number==LINUX_SYS_FCHMODAT2 && (flags&LINUX_AT_EMPTY_PATH)) {
        int32_t dirfd=(int32_t)a0;
        struct task_user_text text={0};
        rc=task_lookup_user_text(task,a1,VFS_PATH_MAX,false,&text);
        if(!rc) {
            struct task_file *file=dirfd!=LINUX_AT_FDCWD && !text.text[0] ?
                task_file_for_io(task,dirfd) : NULL;
            if(file && file->socket_ino) {
                kernel_free(text.allocation);
                return permissions_chmod_socket(task,file,value);
            }
            rc=resolve_kernel_object_at_flags(ns,task,dirfd,text.text,true,false,follow,&found);
        }
        kernel_free(text.allocation);
    } else {
        rc=resolve_user_object_at_flags(ns,task,at ? (int32_t)a0 : LINUX_AT_FDCWD,
            at ? a1 : a0,(flags&LINUX_AT_EMPTY_PATH)!=0,real_ids,follow,&found);
    }
    if(!rc && !access && !chmod)rc=(vfs_path_mount_flags(&found.path)&MS_RDONLY) ?
        -RELIEFOS_EROFS : permissions_chown_ids(task,&value,&gid);
    if(!rc)rc=access ? fs_permissions_check_path(task,&found.path,value,real_ids) :
        chmod ? fs_permissions_chmod_path(task,&found.path,value) :
        fs_permissions_chown_path(task,&found.path,value,gid);
    vfs_path_put(&found.path);return rc;
}
