/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_ANON_INODES_H
#define _LINUX_ANON_INODES_H
#include <linux/fs.h>

struct file *anon_inode_getfile(const char *name, const struct file_operations *fops,
                                void *priv, int flags);
struct file *anon_inode_getfile_fmode(const char *name, const struct file_operations *fops,
                                      void *priv, int flags, fmode_t f_mode);
int anon_inode_getfd(const char *name, const struct file_operations *fops,
                     void *priv, int flags);
#endif
