/* SPDX-License-Identifier: Apache-2.0 */
#include "mount_internal.h"
#include <linux/fs.h>
#include <linux/err.h>

/** @brief Bind a path-pinned inode to its file operations for the OFD lifetime.
 * The caller owns the dentry and mount until after the release callback. */
int vfs_open(const struct path *path, struct file *file)
{
    if (!vfs_path_valid(path) || !file) return -EINVAL;
    const struct vfs_backend_ops *ops = real_mount(path->mnt)->ops;
    struct inode *inode = d_inode(path->dentry);
    if (!inode && ops->get_inode)
        inode = ops->get_inode(real_mount(path->mnt)->context, &path->dentry->node);
    if (IS_ERR(inode)) return PTR_ERR(inode);
    if (!inode || !inode->i_fop) return 0;
    const struct file_operations *fops = fops_get(inode->i_fop);
    if (!fops) return -ENODEV;
    file->f_inode = inode;
    file->f_mapping = inode->i_mapping;
    file->f_op = fops;
    file->f_mode |= FMODE_ATOMIC_POS;
    int rc = fops->open ? fops->open(inode, file) : 0;
    if (rc) {
        fops_put(file->f_op);
        file->f_op = NULL;
        return rc;
    }
    if (file->f_op->read || file->f_op->read_iter) file->f_mode |= FMODE_CAN_READ;
    if (file->f_op->write || file->f_op->write_iter) file->f_mode |= FMODE_CAN_WRITE;
    if (!file->f_op->llseek) file->f_mode &= ~FMODE_LSEEK;
    file->f_mode |= FMODE_OPENED;
    return 0;
}

/** @brief Capture optional authorized per-open provider state transactionally.
 * @param path Borrowed actual inode, already authorized for sanitized flags.
 * @param flags Sanitized open status flags; caller bypasses this for O_PATH.
 * @param out Required owned output, NULL for ordinary stateless providers.
 * @return Zero or negative errno; failure leaves no state/path/provider pin.
 * The private capture callback can request a retry. A successful handle owns its
 * provider path until close, independently of the caller's path reference.
 * Execution ownership required; no graph/module lock spans callbacks.
 */
int vfs_file_open(const struct path *path,uint32_t flags,struct vfs_open_file **out)
{
    if(!out)return -EINVAL;*out=NULL;
    if(!vfs_path_valid(path))return -EINVAL;
    const struct vfs_backend_ops *ops=real_mount(path->mnt)->ops;
    if(!ops->file_open)return 0;
    if(!ops->file_close || (!ops->file_read && !ops->file_write))return -EINVAL;
    void *state=NULL;int rc=ops->file_open(real_mount(path->mnt)->context,&path->dentry->node,flags,&state);
    if(rc || !state) {
        if(state)ops->file_close(real_mount(path->mnt)->context,&path->dentry->node,state);
        return rc;
    }
    struct vfs_open_file *file=kernel_malloc_accounted(sizeof(*file));
    if(!file){ops->file_close(real_mount(path->mnt)->context,&path->dentry->node,state);return -ENOMEM;}
    *file=(struct vfs_open_file){.state=state};vfs_path_get(path,&file->path);*out=file;return 0;
}

/** @brief Read positional bytes through one retained per-open provider state.
 * @param file Borrowed live handle returned by vfs_file_open, required.
 * @param offset Linux byte position; handle ownership is unchanged.
 * @param buffer Kernel-accessible output, nullable only for zero capacity.
 * @param capacity Available output bytes.
 * @param read Required actual byte output, zero on validation/protocol error.
 * @return Provider status or negative EINVAL/EIO. The handle pins code and
 * inode even if an external identity (for example PID) has since retired.
 * Captures without a read callback fall back to the retained path.
 * Execution ownership required; no graph/module lock spans the callback.
 */
int vfs_file_read(struct vfs_open_file *file,uint64_t offset,void *buffer,uint32_t capacity,uint32_t *read)
{
    if(!read)return -EINVAL;*read=0;
    if(!file || (!buffer && capacity))return -EINVAL;
    const struct path *path=&file->path;char empty;
    if(!real_mount(path->mnt)->ops->file_read)return vfs_path_read(path,offset,buffer,capacity,read);
    int rc=real_mount(path->mnt)->ops->file_read(real_mount(path->mnt)->context,&path->dentry->node,file->state,
        offset,buffer ? buffer : &empty,capacity,read,vfs_path_mount_flags(path));
    if(*read>capacity){*read=0;return -EIO;}
    return rc;
}

/** @copydoc vfs_file_readdir */
int vfs_file_readdir(struct vfs_open_file *file,uint64_t *cursor,char *name,struct kstat *out)
{
    if (!file || !real_mount(file->path.mnt)->ops->file_readdir) return -EOPNOTSUPP;
    const struct path *path=&file->path;
    return real_mount(path->mnt)->ops->file_readdir(real_mount(path->mnt)->context,&path->dentry->node,file->state,
                                        cursor,name,out);
}

/** @copydoc vfs_file_sync */
int vfs_file_sync(struct vfs_open_file *file,bool data_only)
{
    if (!file) return -EINVAL;
    const struct path *path=&file->path;
    if (!real_mount(path->mnt)->ops->file_sync) return vfs_path_sync(path,false,data_only);
    return real_mount(path->mnt)->ops->file_sync(real_mount(path->mnt)->context,&path->dentry->node,file->state,data_only);
}

/** @brief Query a retained provider's optional OFD readiness.
 * @param file Borrowed capture or NULL. @param events Requested poll bits.
 * @param consume Acknowledge pending events after the query when true.
 * @param generation Optional provider input generation output.
 * @param ready Required filtered readiness output.
 * @return True when handled; false preserves the regular-file fallback.
 * Runs under execution ownership, with no graph lock across the callback.
 */
bool vfs_file_poll(struct vfs_open_file *file,short events,bool consume,
                   uint64_t *generation,short *ready)
{
    if(generation)*generation=0;
    if(!ready)return false;
    *ready=0;
    if(!file)return false;
    const struct path *path=&file->path;
    if(!real_mount(path->mnt)->ops->file_poll)return false;
    return real_mount(path->mnt)->ops->file_poll(real_mount(path->mnt)->context,&path->dentry->node,
                                       file->state,events,consume,generation,ready);
}

/** @brief Retire private open state before releasing its provider path/code.
 * @param file Owned optional handle; NULL does nothing. Caller clears its
 * stored pointer before entry so nested cleanup cannot release it twice.
 * @return None. Runs once per canonical OFD, after in-flight I/O completes.
 * Execution ownership required; callbacks may perform I/O without any graph,
 * scheduler or module-table spinlock held by this function.
 */
void vfs_file_close(struct vfs_open_file *file)
{
    if(!file)return;
    struct path *path=&file->path;
    real_mount(path->mnt)->ops->file_close(real_mount(path->mnt)->context,&path->dentry->node,file->state);
    vfs_path_put(path);kernel_free(file);
}
