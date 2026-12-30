/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/fs.h>
#include <linux/slab.h>
#include <linux/stat.h>
#include "internal.h"
#include "vfs/mount_internal.h"

/* Every lookup and final dentry release is serialized with the VFS graph.
 * The slot is weak and must not keep the namespace or PID alive. */
void stashed_dentry_prune(struct dentry *dentry)
{
    struct dentry **slot = dentry->d_fsdata;
    if (slot && *slot == dentry) *slot = NULL;
}

int path_from_stashed(struct dentry **stashed, struct vfsmount *mnt, void *data,
                      struct path *path)
{
    const struct stashed_operations *ops = mnt->mnt_sb->s_fs_info;
    *path = (struct path){0};
    if (*stashed) {
        *path = (struct path){ .mnt = mnt, .dentry = *stashed };
        path_get(path);
        ops->put_data(data);
        return 0;
    }

    struct inode *inode = kzalloc(sizeof(*inode), GFP_KERNEL);
    if (!inode) {
        ops->put_data(data);
        return -ENOMEM;
    }
    inode->i_sb = mnt->mnt_sb;
    inode->i_mode = S_IFREG;
    inode->i_flags = S_IMMUTABLE;
    int err = ops->init_inode(inode, data);
    if (!err) {
        struct storage_node node = { .type = RELIEFOS_FS_TYPE_FILE, .entry_id = inode->i_ino };
        err = vfs_path_anonymous(real_mount(mnt), &node, path);
    }
    if (err) {
        if (inode->i_sb->s_op && inode->i_sb->s_op->evict_inode)
            inode->i_sb->s_op->evict_inode(inode);
        kfree(inode);
        return err;
    }
    path->dentry->d_inode = inode;
    path->dentry->d_fsdata = stashed;
    path->dentry->d_op = inode->i_sb->s_d_op;
    *stashed = path->dentry;
    return 0;
}
