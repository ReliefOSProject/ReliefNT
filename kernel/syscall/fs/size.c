/* SPDX-License-Identifier: Apache-2.0 */
#include "../internal.h"
#include <reliefnt/file_limits.h>
#include <reliefnt/swap.h>

/** @brief Resize an authorized inode while excluding executable writers.
 * @param task Execution-owned caller whose file-size limit applies.
 * @param path Borrowed held inode retaining its provider through I/O.
 * @param length Validated nonnegative logical size.
 * @return Zero or negative errno. Acquires a temporary inode/write lease
 * before truncation for stored files, releasing it on every outcome. Generated
 * cgroup and FUSE providers validate truncation without a native inode lease.
 * No text lookup or graph/module spinlock spans the provider callback.
 */
static int truncate_inode_path(struct task_struct *task,const struct path *path,uint64_t length)
{
    const struct storage_node *node=vfs_path_node(path);
    if(!node)return -RELIEFOS_EINVAL;
    if(node->type==RELIEFOS_FS_TYPE_DIR)return -RELIEFOS_EISDIR;
    if(node->type!=RELIEFOS_FS_TYPE_FILE)return -RELIEFOS_EINVAL;
    if(node->flags&STORAGE_NODE_FLAG_CGROUP)return vfs_path_truncate(path,length);
    int limited=task_file_limit_size(task,length);if(limited)return limited;
    if(node->flags&STORAGE_NODE_FLAG_FUSE)return vfs_path_truncate(path,length);
    struct storage_inode_ref *inode=NULL;
    int rc=storage_inode_get(node,&inode);if(rc)return rc;
    if(!inode)return -RELIEFOS_EOPNOTSUPP;
    rc=storage_inode_write_get(inode);
    if(!rc) {
        rc=vfs_path_truncate(path,length);
        storage_inode_write_put(inode);
    }
    (void)storage_inode_put(inode);return rc;
}

/** @brief Implement truncate/ftruncate using retained inode objects.
 * @param ns Borrowed shared namespace under execution ownership.
 * @param task Borrowed caller with dispatcher-owned OFD admission.
 * @param number Linux TRUNCATE or FTRUNCATE number.
 * @param operand User pathname or signed descriptor respectively.
 * @param length Signed Linux logical length encoded in one register.
 * @return Zero or negative errno. Pathname calls check write DAC; descriptor
 * calls honor original open access and reject O_PATH. Provider callbacks
 * preserve shmem seals and filesystem readonly policy. Common retry state
 * retains the original inode/OFD without name replay or locks across I/O.
 */
int64_t syscall_truncate_object(struct mnt_namespace *ns,struct task_struct *task,uint64_t number,
                                  uint64_t operand,uint64_t length)
{
    if((int64_t)length<0)return -RELIEFOS_EINVAL;
    if(!task)return -RELIEFOS_ESRCH;
    struct vfs_lookup_result found={0};struct task_file *file=NULL;int rc;
    if(number==LINUX_SYS_FTRUNCATE) {
        file=task_file_for_io(task,(int32_t)operand);
        if(!file || (file->flags&TASK_FILE_FLAG_PATH) || !file_can_write(file))return -RELIEFOS_EBADF;
        if(file->node.type!=RELIEFOS_FS_TYPE_FILE)return -RELIEFOS_EINVAL;
        if(file->landlock_denied & LANDLOCK_ACCESS_FS_TRUNCATE)return -RELIEFOS_EACCES;
        if(!vfs_path_node(&file->filp.f_path))return -RELIEFOS_EINVAL;
        vfs_path_get(&file->filp.f_path,&found.path);rc=0;
    } else if(number==LINUX_SYS_TRUNCATE) {
        rc=resolve_user_object_at_flags(ns,task,LINUX_AT_FDCWD,operand,false,false,VFS_LOOKUP_FOLLOW,&found);
        if(!rc)rc=fs_permissions_check_path(task,&found.path,FS_ACCESS_WRITE,false);
        if(!rc)rc=landlock_check_access(task,&found.path,LANDLOCK_ACCESS_FS_TRUNCATE);
    } else return -RELIEFOS_ENOSYS;
    if(!rc)rc=truncate_inode_path(task,&found.path,length);
    if(!rc && file) {
        file->node=*vfs_path_node(&found.path);file->read_cursor.valid=0;
    }
    vfs_path_put(&found.path);
    return rc == SWAP_STORAGE_CONTENDED ? KERNEL_SYSCALL_SWAP_CONTENDED : rc;
}

/** @brief Preallocate through the original admitted writable description.
 * @param task Borrowed caller under execution ownership with OFD admission.
 * @param fd Signed user descriptor, never re-looked-up on a suspended retry.
 * @param mode Linux allocation flags as a 32-bit syscall int.
 * @param offset Signed starting offset encoded in a register.
 * @param length Positive signed byte count encoded in a register.
 * @return Zero or negative Linux errno; original access mode, inode writer
 * exclusion, provider seals and readonly policy remain authoritative. The
 * path pins callback code through allocation/I/O without graph/module locks.
 */
int64_t syscall_fallocate_object(struct task_struct *task,int32_t fd,uint32_t mode,uint64_t offset,uint64_t length)
{
    struct task_file *file=task_file_for_io(task,fd);
    if(!file || (file->flags&TASK_FILE_FLAG_PATH) || !file_can_write(file))return -RELIEFOS_EBADF;
    if((int64_t)offset<0 || (int64_t)length<=0)return -RELIEFOS_EINVAL;
    if(length>(uint64_t)INT64_MAX-offset)return -RELIEFOS_EFBIG;
    if(mode&~(1u|2u|8u|16u|32u|64u))return -RELIEFOS_EOPNOTSUPP;
    if((mode&2u) && !(mode&1u))return -RELIEFOS_EOPNOTSUPP;
    if(((mode&2u) && (mode&~3u)) || ((mode&8u) && mode!=8u) ||
       ((mode&32u) && mode!=32u) || ((mode&64u) && (mode&~65u)))return -RELIEFOS_EINVAL;
    if(file->node.type==RELIEFOS_FS_TYPE_DIR)return -RELIEFOS_EISDIR;
    if(file->node.type==RELIEFOS_FS_TYPE_FIFO || (file->flags&TASK_FILE_FLAG_PIPE))return -LINUX_ESPIPE;
    if(file->node.type!=RELIEFOS_FS_TYPE_FILE || !vfs_path_node(&file->filp.f_path))return -RELIEFOS_ENODEV;
    if(!(mode&(1u|2u|8u))) {
        struct kstat status;
        int checked=vfs_path_stat(&file->filp.f_path,&status);if(checked)return checked;
        if(status.size<0)return -RELIEFOS_EIO;
        uint64_t size=(uint64_t)status.size;
        uint64_t end=offset+length;
        if(mode&32u) {
            if(length>(uint64_t)INT64_MAX-size)return -RELIEFOS_EFBIG;
            end=size+length;
        }
        if(end>size) {checked=task_file_limit_size(task,end);if(checked)return checked;}
    }
    struct storage_inode_ref *inode=NULL;
    int rc=storage_inode_get(vfs_path_node(&file->filp.f_path),&inode);if(rc)return rc;
    if(!inode)return -RELIEFOS_EOPNOTSUPP;
    rc=storage_inode_write_get(inode);
    if(!rc) {
        rc=vfs_path_fallocate(&file->filp.f_path,mode,offset,length);
        storage_inode_write_put(inode);
    }
    (void)storage_inode_put(inode);
    if(!rc){file->node=*vfs_path_node(&file->filp.f_path);file->read_cursor.valid=0;}
    return rc;
}
