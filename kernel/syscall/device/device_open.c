/* SPDX-License-Identifier: Apache-2.0 */
#include "../internal.h"
#include <reliefnt/devfs.h>
#include <reliefnt/file.h>
#include <linux/blkdev.h>

/** @brief Open an already authorized character/block device by inode identity.
 * @param task Current task, borrowed under execution ownership.
 * @param path Borrowed held device path, retained before driver callbacks.
 * @param flags Sanitized status/descriptor flags; O_PATH is handled by caller.
 * @param diagnostic Optional display name, never used for device selection.
 * @return Descriptor or negative errno. PTY/DRM/audio ownership and failure
 * rollback use the existing device lifecycles. Devpts slaves resolve through
 * their held instance/inode identity before global device-number dispatch.
 * A filesystem owned by a child user namespace rejects device access except
 * its native devpts PTYs, independently of attachment nodev policy.
 * No mount/module registry spinlock spans any driver callback or wait.
 */
int task_open_device_path(struct task_struct *task,const struct path *path,uint32_t flags,
                             const char *diagnostic)
{
    const struct storage_node *node=vfs_path_node(path);
    if(!node)return -RELIEFOS_EINVAL;
    if((vfs_path_mount_flags(path)&MS_NODEV) ||
       (vfs_path_user_namespace(path) && !(node->flags&STORAGE_NODE_FLAG_DEVPTS)))
        return -RELIEFOS_EACCES;
    struct storage_node device;bool native=(node->flags&STORAGE_NODE_FLAG_RDEV)!=0;
    bool devpts = (node->flags & STORAGE_NODE_FLAG_DEVPTS) != 0;
    if(native && !devpts) {
        struct kstat status;int rc=vfs_path_stat(path,&status);
        if(!rc)rc=devfs_lookup_rdev(status.mode&S_IFMT,new_encode_dev(status.rdev),&device);
        if(rc)return rc;
        node=&device;
    }
    uint32_t kind=TASK_FILE_FLAG_DEV_NODE;
    if(node->flags&STORAGE_NODE_FLAG_DEV_BLOCK) {
        if(flags&LINUX_O_EXCL) {
            int busy=storage_disk_block_busy(STORAGE_BLOCK_DISK_ID(node->volume_id),STORAGE_BLOCK_PARTITION(node->volume_id));
            if(busy)return busy<0 ? busy : -LINUX_EBUSY;
        }
        kind|=TASK_FILE_FLAG_DEV_BLOCK;
    }
    int fd=alloc_task_fd(task,node,flags|kind,diagnostic);if(fd<0)return fd;
    struct task_file *file=task_file_for_fd(task,fd);task_file_bind_path(file,path);
    int rc=0;
    if (node->flags & STORAGE_NODE_FLAG_DEV_BLOCK) {
        /* An exclusive file is itself the holder. Promote it before open so
         * a subsequent dup or fork cannot change the holder address. */
        struct task_file *opened = task_file_get(file);
        if (!opened) {
            task_discard_file_fd(task, fd);
            return -ENOMEM;
        }
        file = opened;
        task_file_init_filp(file);
        struct file *filp = &file->filp;
        struct inode *inode = file_inode(filp);
        inode->i_rdev = new_decode_dev(storage_block_rdev(node->volume_id));
        inode->i_mode = S_IFBLK;
        filp->f_flags |= flags & LINUX_O_EXCL;
        rc = def_blk_fops.open(inode, filp);
        filp->f_flags &= ~LINUX_O_EXCL;
        if (!rc)
            filp->f_op = &def_blk_fops;
        task_file_put(opened);
    }
    if (!rc && !(node->flags & STORAGE_NODE_FLAG_DEV_BLOCK)) {
        /* Use the same devfs/native dev_t encoding exported by stat(2), not
         * the generated provider's undecorated generic inode attributes. */
        struct kstat status;rc=linux_stat_from_path(&status,path);
        if(!rc)rc=character_file_open_fd(new_encode_dev(status.rdev),task,file);
    }
    if(rc){task_discard_file_fd(task,fd);return rc;}
    return fd;
}
