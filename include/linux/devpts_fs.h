/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_DEVPTS_FS_H
#define _LINUX_DEVPTS_FS_H

struct pts_fs_info;
struct file;
struct vfsmount;
struct vfsmount *devpts_mntget(struct file *file, struct pts_fs_info *fsi);
struct dentry;
struct tty_struct;

struct pts_fs_info *devpts_acquire(struct file *file);
void devpts_release(struct pts_fs_info *fsi);
int devpts_new_index(struct pts_fs_info *fsi);
void devpts_kill_index(struct pts_fs_info *fsi, int index);
struct dentry *devpts_pty_new(struct pts_fs_info *fsi, int index, void *priv);
void *devpts_get_priv(struct dentry *dentry);
void devpts_pty_kill(struct dentry *dentry);
int ptm_open_peer(struct file *master, struct tty_struct *tty, int flags);
#endif
