/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _FS_INTERNAL_H
#define _FS_INTERNAL_H
#include <linux/types.h>
struct seq_file;
int filesystems_proc_show(struct seq_file *m, void *v);
struct pipe_inode_info;
void pipe_consume(struct pipe_inode_info *pipe, unsigned int bytes);
void pipe_notify_readers(struct pipe_inode_info *pipe);
struct path;
struct inode;
struct dentry;
struct vfsmount;
struct stashed_operations {
    void (*put_data)(void *data);
    int (*init_inode)(struct inode *inode, void *data);
};
/** @brief Consume data and pin a shared anonymous inode, including failure cleanup. */
int path_from_stashed(struct dentry **stashed, struct vfsmount *mnt, void *data, struct path *path);
void stashed_dentry_prune(struct dentry *dentry);
struct fs_context;
struct mount;
struct path fs_context_root(struct fs_context *fc);
void vfs_clean_context(struct fs_context *fc);
int finish_clean_context(struct fs_context *fc);
int vfs_reconfigure_super(struct mount *mount, unsigned long flags, const char *options);
struct mnt_namespace;
struct task_struct;
int open_tree(struct mnt_namespace *ns, struct task_struct *task, int dfd,
              unsigned long pathname, unsigned int flags);
int mount_setattr(struct mnt_namespace *ns, struct task_struct *task, int dfd,
                  unsigned long pathname, unsigned int flags, unsigned long uattr, size_t usize);
int mount_attr_flags(unsigned long long attr, bool set_atime);
int fs_context_mount(const char *name, const char *source, const char *options,
                     unsigned int flags, struct mount **out);
#endif
