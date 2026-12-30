/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_DCACHE_H
#define _LINUX_DCACHE_H
#include <reliefnt/storage.h>

struct mount;
struct dentry;
struct inode;
struct dentry_operations {
    void (*d_prune)(struct dentry *);
    char *(*d_dname)(struct dentry *, char *, int);
};

struct dentry {
    struct inode *d_inode;
    struct super_block *d_sb;
    const struct dentry_operations *d_op;
    struct dentry *parent,*children,*next,*notify_next;
    struct dentry **notify_link;
    struct mount *notify_mount;
    struct storage_node node;
    void *backend_pin;
    void *d_fsdata;
    uint64_t references;
    bool disconnected,notify_deleted,notify_recheck;
    bool tmpfile_linkable;
    char *name;
};
static inline struct inode *d_inode(const struct dentry *dentry) { return dentry->d_inode; }
static inline struct inode *d_backing_inode(const struct dentry *dentry) { return d_inode(dentry); }
#endif
