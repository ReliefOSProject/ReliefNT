/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <linux/proc_ns.h>
#include <linux/idr.h>
#include <linux/slab.h>
#include <linux/export.h>
#include <linux/string.h>
#include <reliefos/fs_abi.h>

static DEFINE_MUTEX(proc_subdir_lock);
static struct proc_dir_entry proc_root = { .low_ino = 1, .mode = S_IFDIR | 0555 };

static void pde_get(struct proc_dir_entry *de)
{
    if (de && de != &proc_root) refcount_inc(&de->refcnt);
}

void pde_put(struct proc_dir_entry *de)
{
    while (de && de != &proc_root && refcount_dec_and_test(&de->refcnt)) {
        struct proc_dir_entry *parent = de->parent;
        proc_free_inum(de->low_ino);
        mutex_destroy(&de->pde_unload_lock);
        kfree(de);
        de = parent;
    }
}

static int proc_match(const char *name, size_t len, struct proc_dir_entry *de)
{
    if (len != de->namelen) return len < de->namelen ? -1 : 1;
    return memcmp(name, de->name, len);
}

static struct proc_dir_entry *pde_subdir_find(struct proc_dir_entry *dir, const char *name, size_t len)
{
    if (!dir || !S_ISDIR(dir->mode) || dir->removed) return NULL;
    struct rb_node *node = dir->subdir.rb_node;
    while (node) {
        struct proc_dir_entry *de = rb_entry(node, struct proc_dir_entry, subdir_node);
        int cmp = proc_match(name, len, de);
        if (!cmp) return de;
        node = cmp < 0 ? node->rb_left : node->rb_right;
    }
    return NULL;
}

static struct proc_dir_entry *pde_lookup(struct proc_dir_entry *dir, const char *path)
{
    if (!dir) dir = &proc_root;
    while (dir && *path) {
        const char *end = strchr(path, '/');
        size_t len = end ? (size_t)(end - path) : strlen(path);
        dir = pde_subdir_find(dir, path, len);
        if (!end) break;
        path = end + 1;
    }
    return dir;
}

struct proc_dir_entry *proc_lookup_de(const char *path)
{
    if (!path || strncmp(path, "/proc/", 6) || !path[6]) return NULL;
    mutex_lock(&proc_subdir_lock);
    struct proc_dir_entry *de = pde_lookup(&proc_root, path + 6);
    if (de && !proc_sys_is_seen(de)) de = NULL;
    pde_get(de);
    mutex_unlock(&proc_subdir_lock);
    return de;
}

static struct proc_dir_entry *proc_register(const char *path, umode_t mode,
                                            struct proc_dir_entry *parent,
                                            const struct proc_ops *ops, void *data,
                                            const struct seq_operations *seq_ops,
                                            unsigned int size,
                                            int (*show)(struct seq_file *, void *))
{
    if (!path || !*path || *path == '/') return NULL;
    if (!parent) parent = &proc_root;
    mutex_lock(&proc_subdir_lock);
    const char *separator;
    while ((separator = strchr(path, '/'))) {
        parent = pde_subdir_find(parent, path, separator - path);
        if (!parent) goto fail;
        path = separator + 1;
    }
    size_t len = strlen(path);
    if (!len || len > 255 || !strcmp(path, ".") || !strcmp(path, "..") ||
        !S_ISDIR(parent->mode) || parent->removed) goto fail;
    if (parent == &proc_root) {
        size_t i = 0;
        while (path[i] >= '0' && path[i] <= '9') ++i;
        if (i == len) goto fail;
    }
    struct rb_node **link = &parent->subdir.rb_node, *up = NULL;
    while (*link) {
        up = *link;
        int cmp = proc_match(path, len, rb_entry(up, struct proc_dir_entry, subdir_node));
        if (!cmp) goto fail;
        link = cmp < 0 ? &up->rb_left : &up->rb_right;
    }
    struct proc_dir_entry *de = kzalloc(sizeof(*de) + len + 1, GFP_KERNEL);
    if (!de) goto fail;
    if (proc_alloc_inum(&de->low_ino)) { kfree(de); goto fail; }
    refcount_set(&de->refcnt, 1);
    atomic_set(&de->in_use, 0);
    INIT_LIST_HEAD(&de->pde_openers);
    init_waitqueue_head(&de->pde_unload_wait);
    mutex_init(&de->pde_unload_lock);
    de->mode = mode;
    de->uid = parent->uid;
    de->gid = parent->gid;
    de->proc_ops = ops;
    de->flags = ops ? ops->proc_flags : 0;
    if (show) de->single_show = show;
    else de->seq_ops = seq_ops;
    de->state_size = size;
    de->data = data;
    de->namelen = len;
    memcpy(de->name, path, len + 1);
    de->parent = parent;
    pde_get(parent);
    rb_link_node(&de->subdir_node, up, link);
    rb_insert_color(&de->subdir_node, &parent->subdir);
    mutex_unlock(&proc_subdir_lock);
    return de;
fail:
    mutex_unlock(&proc_subdir_lock);
    return NULL;
}

struct proc_dir_entry *proc_mkdir_data(const char *name, umode_t mode, struct proc_dir_entry *parent,
                                       void *data)
{
    if (!(mode & 0777)) mode |= 0555;
    return proc_register(name, S_IFDIR | (mode & 07777), parent, NULL, data, NULL, 0, NULL);
}
EXPORT_SYMBOL(proc_mkdir_data);

struct proc_dir_entry *proc_mkdir_mode(const char *name, umode_t mode, struct proc_dir_entry *parent)
{
    return proc_mkdir_data(name, mode, parent, NULL);
}
EXPORT_SYMBOL(proc_mkdir_mode);

struct proc_dir_entry *proc_mkdir(const char *name, struct proc_dir_entry *parent)
{
    return proc_mkdir_data(name, 0555, parent, NULL);
}
EXPORT_SYMBOL(proc_mkdir);

static umode_t proc_reg_mode(umode_t mode)
{
    if (!(mode & 0777)) mode |= 0444;
    return S_IFREG | (mode & 07777);
}

struct proc_dir_entry *proc_create_data(const char *name, umode_t mode, struct proc_dir_entry *parent,
                                         const struct proc_ops *ops, void *data)
{
    if (!ops || ((mode & S_IFMT) && !S_ISREG(mode))) return NULL;
    return proc_register(name, proc_reg_mode(mode), parent, ops, data, NULL, 0, NULL);
}
EXPORT_SYMBOL(proc_create_data);

struct proc_dir_entry *proc_create(const char *name, umode_t mode, struct proc_dir_entry *parent,
                                    const struct proc_ops *ops)
{
    return proc_create_data(name, mode, parent, ops, NULL);
}
EXPORT_SYMBOL(proc_create);

struct proc_dir_entry *proc_create_seq_private(const char *name, umode_t mode,
                                               struct proc_dir_entry *parent,
                                               const struct seq_operations *ops,
                                               unsigned int state_size, void *data)
{
    if (!ops) return NULL;
    return proc_register(name, proc_reg_mode(mode), parent, &proc_seq_ops, data, ops, state_size, NULL);
}
EXPORT_SYMBOL(proc_create_seq_private);

struct proc_dir_entry *proc_create_single_data(const char *name, umode_t mode,
                                               struct proc_dir_entry *parent,
                                               int (*show)(struct seq_file *, void *), void *data)
{
    if (!show) return NULL;
    return proc_register(name, proc_reg_mode(mode), parent, &proc_single_ops, data, NULL, 0, show);
}
EXPORT_SYMBOL(proc_create_single_data);

void proc_set_size(struct proc_dir_entry *de, loff_t size)
{
    if (de) WRITE_ONCE(de->size, size);
}
EXPORT_SYMBOL(proc_set_size);

void proc_set_user(struct proc_dir_entry *de, kuid_t uid, kgid_t gid)
{
    if (!de) return;
    de->uid = uid;
    de->gid = gid;
}
EXPORT_SYMBOL(proc_set_user);

void *proc_get_parent_data(const struct inode *inode)
{
    return PDE(inode)->parent->data;
}
EXPORT_SYMBOL_GPL(proc_get_parent_data);

int proc_readdir_de(const char *name, u64 *pos, struct reliefos_dir_entry *entry)
{
    if (strncmp(name, "/proc/", 6)) return -ENOTDIR;
    int rc = -ENOTDIR;
    mutex_lock(&proc_subdir_lock);
    struct proc_dir_entry *dir = pde_lookup(&proc_root, name + 6);
    if (dir && S_ISDIR(dir->mode) && proc_sys_is_seen(dir)) {
        u64 index = 0;
        rc = 0;
        for (struct rb_node *node = rb_first(&dir->subdir); node; node = rb_next(node)) {
            struct proc_dir_entry *de = rb_entry(node, struct proc_dir_entry, subdir_node);
            if (!proc_sys_is_seen(de) || index++ != *pos) continue;
            if (de->namelen >= sizeof(entry->name)) { rc = -ENAMETOOLONG; break; }
            entry->type = S_ISDIR(de->mode) ? RELIEFOS_FS_TYPE_DIR : RELIEFOS_FS_TYPE_FILE;
            memcpy(entry->name, de->name, de->namelen + 1);
            *pos = index;
            rc = 1;
            break;
        }
    }
    mutex_unlock(&proc_subdir_lock);
    return rc;
}

/* Detach first so no new lookup sees an entry during rundown. Children
 * retain a reference to their parent even if a file outlives the subtree. */
static void remove_locked(struct proc_dir_entry *de)
{
    rb_erase(&de->subdir_node, &de->parent->subdir);
    WRITE_ONCE(de->removed, true);
    while (!RB_EMPTY_ROOT(&de->subdir)) {
        struct rb_node *node = rb_first(&de->subdir);
        remove_locked(rb_entry(node, struct proc_dir_entry, subdir_node));
    }
    mutex_unlock(&proc_subdir_lock);
    proc_entry_rundown(de);
    pde_put(de);
    mutex_lock(&proc_subdir_lock);
}

void proc_remove(struct proc_dir_entry *de)
{
    if (!de || de == &proc_root) return;
    mutex_lock(&proc_subdir_lock);
    if (!de->removed && !(de->flags & PROC_ENTRY_PERMANENT)) remove_locked(de);
    mutex_unlock(&proc_subdir_lock);
}
EXPORT_SYMBOL(proc_remove);

int remove_proc_subtree(const char *name, struct proc_dir_entry *parent)
{
    if (!name || !*name) return -EINVAL;
    mutex_lock(&proc_subdir_lock);
    struct proc_dir_entry *de = pde_lookup(parent, name);
    int rc = -ENOENT;
    if (de && de != &proc_root && !(de->flags & PROC_ENTRY_PERMANENT)) {
        remove_locked(de);
        rc = 0;
    }
    mutex_unlock(&proc_subdir_lock);
    return rc;
}
EXPORT_SYMBOL(remove_proc_subtree);

void remove_proc_entry(const char *name, struct proc_dir_entry *parent)
{
    remove_proc_subtree(name, parent);
}
EXPORT_SYMBOL(remove_proc_entry);

static DEFINE_IDA(proc_inum_ida);

/** @copydoc proc_alloc_inum */
int proc_alloc_inum(unsigned int *inum)
{
    int id = ida_alloc_max(&proc_inum_ida, 0x0fffffff, GFP_KERNEL);
    if (id < 0) return id;
    *inum = 0xf0000000U + id;
    return 0;
}

/** @copydoc proc_free_inum */
void proc_free_inum(unsigned int inum)
{
    if (inum >= 0xf0000000U) ida_free(&proc_inum_ida, inum - 0xf0000000U);
}
