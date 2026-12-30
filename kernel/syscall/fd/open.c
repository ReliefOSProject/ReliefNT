/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/dcache.h>
#include "../internal.h"
#include <reliefnt/fsnotify_vfs.h>
#include <linux/inotify.h>

/** @brief Publish OPEN only after an authorized descriptor is installed.
 * @param task Owner of the published slot. @param fd Successful descriptor.
 * The description retains its path through final CLOSE; O_PATH has no events.
 */
static void inotify_open_published(struct task_struct *task, int fd)
{
    struct task_file *file = task_file_for_fd(task, fd);
    if (!file || (file->flags & TASK_FILE_FLAG_PATH) || !file->filp.f_path.mnt) return;
    file->notify_open = true;
    if (vfs_notify_event) vfs_notify_event(&file->filp.f_path, IN_OPEN);
}

/** @brief Apply open-time truncation with inode-wide writer admission.
 * @param file Newly authorized canonical description with an owned provider path.
 * @return Zero or negative errno; a temporary lease is always released and
 * the requested access flags are never changed. Anonymous shmem uses its seal
 * checks, including shrink denial. Generated inodes delegate zero-size
 * truncation to their retained provider. No pathname replay or graph lock across I/O.
 */
static int open_truncate_inode(struct task_file *file)
{
    if(!file->inode)return vfs_path_truncate(&file->filp.f_path,0);
    bool temporary=!file->inode_write_access;
    int rc=temporary ? storage_inode_write_get(file->inode) : 0;if(rc)return rc;
    rc=vfs_path_truncate(&file->filp.f_path,0);
    if(!rc)file->node=*vfs_path_node(&file->filp.f_path);
    if(temporary)storage_inode_write_put(file->inode);
    return rc;
}

/** @brief Publish an authorized inode open with its mount/provider lifetime.
 * @param task Current descriptor owner, borrowed under execution ownership.
 * @param path Held regular/directory/symlink path, borrowed until fd binding.
 * @param flags Sanitized native flags, including private O_PATH translation.
 * @param diagnostic Optional display name; never used for inode I/O.
 * @return Descriptor or negative errno with complete rollback. Writer admission
 * precedes truncation. A writable regular description owns its attachment's
 * writer charge, even without provider-private state. Optional provider state
 * and the charge roll back together. O_PATH acquires neither and never truncates.
 * No graph/module lock spans provider callbacks or I/O.
 */
static int open_inode_path(struct task_struct *task,const struct path *path,uint32_t flags,
                              const char *diagnostic)
{
    const struct storage_node *node=vfs_path_node(path);
    struct task_file *file=NULL;
    bool shmem=(node->flags&STORAGE_NODE_FLAG_MEMFD)!=0;
    int fd,rc=0;
    if(shmem) {
        fd=task_allocate_fd(task,0,&file);if(fd<0)return fd;
        file->flags=flags;task_fd_set_descriptor_flags(task, fd, flags&LINUX_O_CLOEXEC ? RELIEFOS_FD_CLOEXEC : 0);
        rc=task_shm_reopen(file,path);
    } else {
        fd=alloc_task_fd(task,node,flags,diagnostic);if(fd<0)return fd;
        file=task_file_for_fd(task,fd);task_file_bind_path(file,path);
    }
    if(!rc && !(flags&TASK_FILE_FLAG_PATH)) {
        if(node->type==RELIEFOS_FS_TYPE_FILE && file_can_write(file)) {
            rc=vfs_path_write_get(&file->filp.f_path);
            if(!rc)file->mount_write_access=true;
        }
        if (!rc && !shmem && node->type == RELIEFOS_FS_TYPE_FILE) {
            task_file_init_filp(file);
            rc = vfs_open(path, &file->filp);
        }
        if (!rc && !shmem && !file->filp.f_op)
            rc = vfs_file_open(path, flags, &file->provider_file);
        if(!rc && node->type==RELIEFOS_FS_TYPE_FILE && (flags&LINUX_O_TRUNC))rc=open_truncate_inode(file);
    }
    if(rc){task_discard_file_fd(task,fd);return rc;}
    if (!shmem && node->type == RELIEFOS_FS_TYPE_FILE) task_regular_file_init(file);
    return fd;
}

/** @brief Create and open one Linux O_TMPFILE inode in a retained directory.
 * @param ns Caller namespace. @param task Descriptor-table/credential owner.
 * @param dirfd Relative directory descriptor or AT_FDCWD. @param pathname Directory path.
 * @param flags Validated native open flags. @param mode Requested file mode.
 * @param lookup_policy Additional restrictions on traversal.
 * @return Descriptor or negative errno. No visible member is created; path,
 * inode and provider ownership roll back through their normal final-close path.
 */
static int64_t open_tmpfile_object(struct mnt_namespace *ns,struct task_struct *task,int32_t dirfd,
                                   uint64_t pathname,uint32_t flags,uint32_t mode,
                                   unsigned lookup_policy)
{
    struct vfs_lookup_result directory={0};
    unsigned lookup=lookup_policy | (flags&LINUX_O_NOFOLLOW ? 0 : VFS_LOOKUP_FOLLOW);
    int rc=resolve_user_object_at_flags(ns,task,dirfd,pathname,false,false,lookup,&directory);
    if(rc)return rc;
    if(vfs_path_node(&directory.path)->type!=RELIEFOS_FS_TYPE_DIR)rc=-RELIEFOS_ENOTDIR;
    struct reliefos_permissions value;
    if(!rc)rc=syscall_creation_mode(task,&directory.path,S_IFREG,mode,&value);
    struct path file_path={0};
    uint64_t tmp_access = (flags & LINUX_O_ACCMODE) == LINUX_O_WRONLY ? LANDLOCK_ACCESS_FS_WRITE_FILE :
        LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_WRITE_FILE;
    if (!rc) rc = landlock_check_access(task, &directory.path, tmp_access);
    if(!rc)rc=vfs_path_create_tmpfile(&directory.path,&value,*sched_task_umask(task),
                                      !(flags&LINUX_O_EXCL),&file_path);
    if(!rc)rc=open_inode_path(task,&file_path,
        (flags&~(LINUX_O_EXCL|LINUX_O_TRUNC|LINUX_O_NOCTTY))|LINUX_O_LARGEFILE,"");
    if (rc >= 0) task_file_for_fd(task, rc)->landlock_denied =
        landlock_denied_access(task, &directory.path, LANDLOCK_ACCESS_FS_TRUNCATE);
    if(rc>=0)inotify_open_published(task,(int)rc);
    vfs_path_put(&file_path);vfs_path_put(&directory.path);return rc;
}

/** @brief Open one user pathname through retained task/mount/inode objects.
 * @param ns Borrowed shared namespace under execution ownership.
 * @param task Current task and descriptor table, required.
 * @param dirfd Relative directory fd or AT_FDCWD; absolute input ignores it.
 * @param pathname User text, copied once by the syscall lookup scope.
 * @param flags User open/openat flags; unknown bits are ignored as on Linux.
 * @param mode Permission bits used only when creating a regular file.
 * @param lookup_policy Restrictions already validated by openat2, or zero.
 * @return Descriptor, negative errno or FIFO blocking sentinel. Existing
 * O_CREAT files keep their metadata; dangling links create at their actual
 * target, O_EXCL never follows the final link, and O_PATH avoids inode/device
 * open side effects. Namespace handles reject write access and truncation
 * before DAC. A writable regular OFD holds a writer charge on its
 * selected attachment until the last reference retires.
 * A successful asynchronous creation pins the created inode until OPEN retires.
 * Canonical file descriptions and pending FIFO endpoints retain their opening
 * Landlock truncate permissions. Terminal descriptions use the PTY lifecycle.
 */
int64_t syscall_open_object_resolve(struct mnt_namespace *ns,struct task_struct *task,int32_t dirfd,
                                  uint64_t pathname,uint32_t flags,uint32_t mode,
                                  unsigned lookup_policy)
{
    if(!task)return -RELIEFOS_ESRCH;
    if(task->fifo_open_file) {
        int fd = task_fifo_open(task,NULL,0,NULL);
        if(fd >= 0)inotify_open_published(task,fd);
        return fd;
    }
    flags&=LINUX_O_ACCMODE|LINUX_O_CREAT|LINUX_O_EXCL|LINUX_O_NOCTTY|LINUX_O_TRUNC|
        LINUX_O_APPEND|LINUX_O_NONBLOCK|LINUX_O_DSYNC|LINUX_O_ASYNC|LINUX_O_DIRECT|
        LINUX_O_LARGEFILE|LINUX_O_DIRECTORY|LINUX_O_NOFOLLOW|LINUX_O_NOATIME|
        LINUX_O_CLOEXEC|LINUX_O_SYNC|LINUX_O_PATH|LINUX_O_TMPFILE;
    if (flags & (LINUX_O_SYNC & ~LINUX_O_DSYNC)) flags |= LINUX_O_DSYNC;
    if(flags&LINUX_O_PATH)flags&=LINUX_O_PATH|LINUX_O_DIRECTORY|LINUX_O_NOFOLLOW|LINUX_O_CLOEXEC;
    bool tmpfile=(flags&(LINUX_O_TMPFILE&~LINUX_O_DIRECTORY))!=0;
    if(tmpfile && (!(flags&LINUX_O_DIRECTORY) ||
                   (flags&LINUX_O_ACCMODE)==LINUX_O_RDONLY))return -RELIEFOS_EINVAL;
    if((flags&(LINUX_O_CREAT|LINUX_O_DIRECTORY))==(LINUX_O_CREAT|LINUX_O_DIRECTORY))return -RELIEFOS_EINVAL;
    flags=(flags&~(uint32_t)(LINUX_O_PATH|TASK_FILE_FLAG_PATH))|
        (flags&LINUX_O_PATH ? TASK_FILE_FLAG_PATH : 0);
    if(tmpfile)return open_tmpfile_object(ns,task,dirfd,pathname,flags,mode,lookup_policy);
    bool exclusive=(flags&(LINUX_O_CREAT|LINUX_O_EXCL))==(LINUX_O_CREAT|LINUX_O_EXCL);
    unsigned lookup=lookup_policy |
        (flags&LINUX_O_NOFOLLOW || exclusive ? 0 : VFS_LOOKUP_FOLLOW);
    if(flags&LINUX_O_CREAT)lookup|=VFS_LOOKUP_MISSING;
    struct vfs_lookup_result found={0};
    int rc=resolve_user_object_at_flags(ns,task,dirfd,pathname,false,false,lookup,&found);
    if(rc){return rc;}
    if ((lookup & VFS_LOOKUP_CACHED) &&
        !(vfs_path_node(&found.path)->flags & STORAGE_NODE_FLAG_TMPFS)) {
        vfs_path_put(&found.path);
        return KERNEL_SYSCALL_PATH_RETRY;
    }
    bool created=false;
#ifdef CONFIG_FUSE_FS
    if (task->lookup_scope.created.mnt) {
        vfs_path_put(&found.path);
        vfs_path_get(&task->lookup_scope.created,&found.path);
        created=true;
    }
#endif
    if(!created && found.missing) {
        struct reliefos_permissions value;
        if(found.trailing)rc=-RELIEFOS_EISDIR;
        else rc=syscall_creation_mode(task,&found.path,S_IFREG,mode,&value);
        if(!rc) {
            struct path file={0};
            rc=vfs_path_create_masked(&found.path,found.last,S_IFREG,&value,NULL,0,
                                      *sched_task_umask(task),&file);
            if(!rc) {
                vfs_path_put(&found.path);
                found.path=file;
                created=true;
#ifdef CONFIG_FUSE_FS
                if (task->lookup_scope.armed &&
                    (vfs_path_node(&file)->flags&STORAGE_NODE_FLAG_FUSE))
                    vfs_path_get(&file,&task->lookup_scope.created);
#endif
            }
        }
    } else if(!created && exclusive)rc=-RELIEFOS_EEXIST;
    const struct storage_node *node=vfs_path_node(&found.path);
    if(!rc && (flags&LINUX_O_DIRECTORY) && node->type!=RELIEFOS_FS_TYPE_DIR)rc=-RELIEFOS_ENOTDIR;
    if(!rc && !(flags&TASK_FILE_FLAG_PATH) && node->type==RELIEFOS_FS_TYPE_SYMLINK)rc=-LINUX_ELOOP;
    if (!rc && !(flags & TASK_FILE_FLAG_PATH)) {
        uint64_t access = node->type == RELIEFOS_FS_TYPE_DIR ? LANDLOCK_ACCESS_FS_READ_DIR :
            (flags & LINUX_O_ACCMODE) == LINUX_O_RDONLY ? LANDLOCK_ACCESS_FS_READ_FILE :
            (flags & LINUX_O_ACCMODE) == LINUX_O_WRONLY ? LANDLOCK_ACCESS_FS_WRITE_FILE :
            LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_WRITE_FILE;
        if (flags & LINUX_O_TRUNC) access |= LANDLOCK_ACCESS_FS_TRUNCATE;
        rc = landlock_check_access(task, &found.path, access);
    }
    if(!rc && !(flags&TASK_FILE_FLAG_PATH)) {
        struct inode *inode = d_inode(found.path.dentry);
        if (inode && IS_IMMUTABLE(inode) &&
            (flags & (LINUX_O_ACCMODE | LINUX_O_TRUNC))) rc = -EPERM;
        if(node->type==RELIEFOS_FS_TYPE_DIR && (flags&LINUX_O_ACCMODE)!=LINUX_O_RDONLY)rc=-RELIEFOS_EISDIR;
        uint32_t access=(flags&LINUX_O_ACCMODE)==LINUX_O_RDONLY ? FS_ACCESS_READ :
            (flags&LINUX_O_ACCMODE)==LINUX_O_WRONLY ? FS_ACCESS_WRITE : FS_ACCESS_READ|FS_ACCESS_WRITE;
        if(flags&LINUX_O_TRUNC)access|=FS_ACCESS_WRITE;
        if(!rc && !created)rc=fs_permissions_check_path(task,&found.path,access,false);
        struct reliefos_permissions value;
        if(!rc)rc=vfs_path_permissions(&found.path,&value,false);
        if(!rc && (flags&LINUX_O_NOATIME) && task->fsuid!=value.uid &&
           !(task_initial_capabilities(task)&(1ULL<<CAP_FOWNER)))rc=-RELIEFOS_EPERM;
        if(!rc && (node->type==RELIEFOS_FS_TYPE_SOCKET || (value.mode&S_IFMT)==S_IFSOCK))rc=-LINUX_ENXIO;
    }
    char diagnostic[SCHED_TASK_FILE_PATH_LEN]={0};
    if(!rc) {
        struct path root={0};
        if(!vfs_namespace_root(ns,&root)) {
            (void)vfs_path_format(ns,&root,&found.path,diagnostic,sizeof(diagnostic));vfs_path_put(&root);
        }
        if(flags&TASK_FILE_FLAG_PATH)rc=open_inode_path(task,&found.path,flags,diagnostic);
        else if(node->flags&STORAGE_NODE_FLAG_DEV_NODE)rc=task_open_device_path(task,&found.path,flags,diagnostic);
        /* Permissions contain chmod bits, not the inode's S_IF* type. Use
         * the resolved inode so named pipes retain their rendezvous and
         * stream semantics on both memory and disk filesystems. */
        else if(node->type==RELIEFOS_FS_TYPE_FIFO) {
            if(node->flags&STORAGE_NODE_FLAG_PIPEFS)rc=task_pipe_open(task,&found.path,flags);
            else {
                rc=task_fifo_open(task,node,flags,diagnostic);
                if(task->fifo_open_file)task_file_bind_path(task->fifo_open_file,&found.path);
                else if(rc>=0)task_file_bind_path(task_file_for_fd(task,rc),&found.path);
            }
        } else rc=open_inode_path(task,&found.path,flags,diagnostic);
    }
    struct task_file *opened_file = rc >= 0 ? task_file_for_fd(task, rc) : task->fifo_open_file;
    if (opened_file) opened_file->landlock_denied =
        landlock_denied_access(task, &found.path, LANDLOCK_ACCESS_FS_TRUNCATE);
    if(rc >= 0)inotify_open_published(task,rc);
    vfs_path_put(&found.path);return rc;
}

/** @copydoc syscall_open_object */
int64_t syscall_open_object(struct mnt_namespace *ns,struct task_struct *task,int32_t dirfd,
                            uint64_t pathname,uint32_t flags,uint32_t mode)
{
    return syscall_open_object_resolve(ns,task,dirfd,pathname,flags,mode,0);
}
