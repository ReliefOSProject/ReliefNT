/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_KERNFS_H
#define _LINUX_KERNFS_H
#include <linux/atomic.h>
#include <linux/compiler.h>
#include <linux/rbtree.h>
#include <linux/rwsem.h>
#include <linux/uidgid.h>
#include <linux/wait.h>

struct file;
struct lock_class_key;
struct kernfs_syscall_ops;
struct kernfs_node;
struct kernfs_root;

enum kernfs_node_type {
    KERNFS_DIR = 0x0001,
    KERNFS_FILE = 0x0002,
    KERNFS_LINK = 0x0004,
};
enum kernfs_root_flag { KERNFS_ROOT_EXTRA_OPEN_PERM_CHECK = 0x0002 };
enum kernfs_node_flag {
    KERNFS_ACTIVATED = 0x0010,
    KERNFS_SUICIDAL = 0x0400,
    KERNFS_SUICIDED = 0x0800,
    KERNFS_REMOVING = 0x4000,
};
#define KERNFS_TYPE_MASK 0x000f

struct kernfs_open_file {
    struct kernfs_node *kn;
    struct file *file;
    void *priv;
    int event;
};

struct kernfs_ops {
    int (*open)(struct kernfs_open_file *);
    void (*release)(struct kernfs_open_file *);
    ssize_t (*read)(struct kernfs_open_file *, char *, size_t, loff_t);
    ssize_t (*write)(struct kernfs_open_file *, char *, size_t, loff_t);
    size_t atomic_write_len;
    bool prealloc;
};

struct kernfs_elem_dir {
    unsigned long subdirs;
    struct rb_root children;
    struct kernfs_root *root;
};
struct kernfs_elem_symlink { struct kernfs_node *target_kn; };
struct kernfs_elem_attr {
    const struct kernfs_ops *ops;
    loff_t size;
    atomic_t event;
    wait_queue_head_t poll;
};

struct kernfs_node {
    atomic_t count, active;
    struct kernfs_node *parent;
    const char *name;
    struct rb_node rb;
    const void *ns;
    union {
        struct kernfs_elem_dir dir;
        struct kernfs_elem_symlink symlink;
        struct kernfs_elem_attr attr;
    };
    void *priv;
    u64 id;
    unsigned short flags;
    umode_t mode;
    kuid_t uid;
    kgid_t gid;
};

struct kernfs_root {
    struct kernfs_node *kn;
    unsigned int flags;
    struct rw_semaphore kernfs_rwsem;
    wait_queue_head_t deactivate_waitq;
};

static inline enum kernfs_node_type kernfs_type(const struct kernfs_node *kn)
{
    return kn->flags & KERNFS_TYPE_MASK;
}
static inline struct kernfs_root *kernfs_root(const struct kernfs_node *kn)
{
    return kernfs_type(kn) == KERNFS_DIR ? kn->dir.root : kn->parent->dir.root;
}
static inline struct kernfs_node *kernfs_root_to_node(struct kernfs_root *root)
{
    return root->kn;
}

struct kernfs_root *kernfs_create_root(struct kernfs_syscall_ops *ops, unsigned int flags, void *priv);
void kernfs_destroy_root(struct kernfs_root *root);
struct kernfs_node *kernfs_create_dir_ns(struct kernfs_node *parent, const char *name, umode_t mode,
                                       kuid_t uid, kgid_t gid, void *priv, const void *ns);
struct kernfs_node *__kernfs_create_file(struct kernfs_node *parent, const char *name, umode_t mode,
                                        kuid_t uid, kgid_t gid, loff_t size,
                                        const struct kernfs_ops *ops, void *priv, const void *ns,
                                        struct lock_class_key *key);
struct kernfs_node *kernfs_create_link(struct kernfs_node *parent, const char *name,
                                      struct kernfs_node *target);
void kernfs_get(struct kernfs_node *kn);
void kernfs_put(struct kernfs_node *kn);
struct kernfs_node *kernfs_get_active(struct kernfs_node *kn);
void kernfs_put_active(struct kernfs_node *kn);
int kernfs_name(struct kernfs_node *kn, char *buf, size_t buflen);
struct kernfs_node *kernfs_get_parent(struct kernfs_node *kn);
int kernfs_rename_ns(struct kernfs_node *kn, struct kernfs_node *parent,
                     const char *name, const void *ns);
static inline int kernfs_rename(struct kernfs_node *kn, struct kernfs_node *parent,
                                const char *name)
{
    return kernfs_rename_ns(kn, parent, name, NULL);
}
void kernfs_remove(struct kernfs_node *kn);
bool kernfs_remove_self(struct kernfs_node *kn);
void kernfs_break_active_protection(struct kernfs_node *kn);
void kernfs_unbreak_active_protection(struct kernfs_node *kn);
int kernfs_remove_by_name_ns(struct kernfs_node *parent, const char *name, const void *ns);
struct kernfs_node *kernfs_find_and_get_ns(struct kernfs_node *parent, const char *name, const void *ns);
struct kernfs_node *kernfs_walk_and_get_ns(struct kernfs_node *parent, const char *path, const void *ns);
void kernfs_notify(struct kernfs_node *kn);
int kernfs_path_from_node(struct kernfs_node *to, struct kernfs_node *from, char *buf, size_t size);
static inline int kernfs_path(struct kernfs_node *kn, char *buf, size_t size)
{
    return kernfs_path_from_node(kn, NULL, buf, size);
}

static inline struct kernfs_node *kernfs_find_and_get(struct kernfs_node *parent, const char *name)
{
    return kernfs_find_and_get_ns(parent, name, NULL);
}
static inline struct kernfs_node *kernfs_walk_and_get(struct kernfs_node *parent, const char *path)
{
    return kernfs_walk_and_get_ns(parent, path, NULL);
}
static inline int kernfs_remove_by_name(struct kernfs_node *parent, const char *name)
{
    return kernfs_remove_by_name_ns(parent, name, NULL);
}
#endif
