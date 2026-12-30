/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/kernfs.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/slab.h>
#include <linux/stat.h>
#include <linux/string.h>
#include "kernfs-internal.h"

static atomic64_t next_id = ATOMIC64_INIT(0);

void kernfs_get(struct kernfs_node *kn)
{
    if (kn) atomic_inc(&kn->count);
}
EXPORT_SYMBOL_GPL(kernfs_get);

void kernfs_put(struct kernfs_node *kn)
{
    while (kn && atomic_dec_and_test(&kn->count)) {
        struct kernfs_node *parent = kn->parent;
        if (kernfs_type(kn) == KERNFS_LINK) kernfs_put(kn->symlink.target_kn);
        if (!parent) kfree(kn->dir.root);
        if (kn->name != (const char *)(kn + 1)) kfree(kn->name);
        kfree(kn);
        kn = parent;
    }
}
EXPORT_SYMBOL_GPL(kernfs_put);

/* An open fd retains the node, but only an active operation can call the
 * provider. Removal unlinks first and drains outstanding callbacks. */
struct kernfs_node *kernfs_get_active(struct kernfs_node *kn)
{
    if (!kn) return NULL;
    struct kernfs_root *root = kernfs_root(kn);
    down_read(&root->kernfs_rwsem);
    if (kn->flags & KERNFS_REMOVING) kn = NULL;
    else atomic_inc(&kn->active);
    up_read(&root->kernfs_rwsem);
    return kn;
}

void kernfs_put_active(struct kernfs_node *kn)
{
    if (kn && atomic_dec_and_test(&kn->active) && (READ_ONCE(kn->flags) & KERNFS_REMOVING))
        wake_up_all(&kernfs_root(kn)->deactivate_waitq);
}

struct kernfs_node *kernfs_new_node(struct kernfs_node *parent, const char *name, umode_t mode,
                                    kuid_t uid, kgid_t gid, unsigned int type, void *priv,
                                    const void *ns)
{
    if (!name || (parent && (!*name || kernfs_type(parent) != KERNFS_DIR)))
        return ERR_PTR(-EINVAL);
    size_t length = strlen(name);
    if (length > 255) return ERR_PTR(-ENAMETOOLONG);
    if (strchr(name, '/') || !strcmp(name, ".") || !strcmp(name, "..")) return ERR_PTR(-EINVAL);
    struct kernfs_node *kn = kzalloc(sizeof(*kn) + length + 1, GFP_KERNEL);
    if (!kn) return ERR_PTR(-ENOMEM);
    atomic_set(&kn->count, 1);
    atomic_set(&kn->active, 0);
    kn->id = atomic64_inc_return(&next_id);
    kn->name = memcpy(kn + 1, name, length + 1);
    kn->priv = priv;
    kn->ns = ns;
    kn->mode = mode;
    kn->flags = type;
    kn->uid = uid;
    kn->gid = gid;
    kn->parent = parent;
    kernfs_get(parent);
    RB_CLEAR_NODE(&kn->rb);
    return kn;
}

static int compare_name(const struct kernfs_node *kn, const char *name, size_t len, const void *ns)
{
    int rc = strncmp(name, kn->name, len);
    if (rc) return rc;
    if (kn->name[len]) return -1;
    return (uintptr_t)ns < (uintptr_t)kn->ns ? -1 : ns != kn->ns;
}

static int link_node(struct kernfs_node *kn)
{
    struct kernfs_node *parent = kn->parent;
    if (parent->flags & KERNFS_REMOVING) return -ENOENT;
    struct rb_node *prev = NULL, **link = &parent->dir.children.rb_node;
    size_t length = strlen(kn->name);
    while (*link) {
        prev = *link;
        struct kernfs_node *other = rb_entry(prev, struct kernfs_node, rb);
        int order = compare_name(other, kn->name, length, kn->ns);
        if (!order) return -EEXIST;
        link = order < 0 ? &prev->rb_left : &prev->rb_right;
    }
    rb_link_node(&kn->rb, prev, link);
    rb_insert_color(&kn->rb, &parent->dir.children);
    if (kernfs_type(kn) == KERNFS_DIR) ++parent->dir.subdirs;
    kn->flags |= KERNFS_ACTIVATED;
    return 0;
}

static void unlink_node(struct kernfs_node *kn)
{
    if (!kn->parent || RB_EMPTY_NODE(&kn->rb)) return;
    rb_erase(&kn->rb, &kn->parent->dir.children);
    RB_CLEAR_NODE(&kn->rb);
    if (kernfs_type(kn) == KERNFS_DIR) --kn->parent->dir.subdirs;
}

int kernfs_add_one(struct kernfs_node *kn)
{
    struct kernfs_root *root = kernfs_root(kn);
    down_write(&root->kernfs_rwsem);
    int rc = link_node(kn);
    up_write(&root->kernfs_rwsem);
    return rc;
}

struct kernfs_root *kernfs_create_root(struct kernfs_syscall_ops *ops, unsigned int flags, void *priv)
{
    (void)ops;
    struct kernfs_root *root = kzalloc(sizeof(*root), GFP_KERNEL);
    if (!root) return ERR_PTR(-ENOMEM);
    root->flags = flags;
    init_rwsem(&root->kernfs_rwsem);
    init_waitqueue_head(&root->deactivate_waitq);
    struct kernfs_node *kn = kernfs_new_node(NULL, "", S_IFDIR | 0755, GLOBAL_ROOT_UID,
                                             GLOBAL_ROOT_GID, KERNFS_DIR, priv, NULL);
    if (IS_ERR(kn)) { kfree(root); return ERR_CAST(kn); }
    root->kn = kn;
    kn->dir.root = root;
    kn->flags |= KERNFS_ACTIVATED;
    return root;
}

void kernfs_destroy_root(struct kernfs_root *root)
{
    if (root) kernfs_remove(root->kn);
}

struct kernfs_node *kernfs_create_dir_ns(struct kernfs_node *parent, const char *name, umode_t mode,
                                       kuid_t uid, kgid_t gid, void *priv, const void *ns)
{
    if (!parent) return ERR_PTR(-ENOENT);
    struct kernfs_node *kn = kernfs_new_node(parent, name, S_IFDIR | (mode & 07777),
                                            uid, gid, KERNFS_DIR, priv, ns);
    if (IS_ERR(kn)) return kn;
    kn->dir.root = parent->dir.root;
    int rc = kernfs_add_one(kn);
    if (rc) { kernfs_put(kn); return ERR_PTR(rc); }
    return kn;
}

struct kernfs_node *kernfs_create_link(struct kernfs_node *parent, const char *name,
                                     struct kernfs_node *target)
{
    if (!parent || !target || kernfs_root(parent) != kernfs_root(target)) return ERR_PTR(-EINVAL);
    struct kernfs_node *kn = kernfs_new_node(parent, name, S_IFLNK | 0777, GLOBAL_ROOT_UID,
                                             GLOBAL_ROOT_GID, KERNFS_LINK, NULL, NULL);
    if (IS_ERR(kn)) return kn;
    kernfs_get(target);
    kn->symlink.target_kn = target;
    int rc = kernfs_add_one(kn);
    if (rc) { kernfs_put(kn); return ERR_PTR(rc); }
    return kn;
}

static struct kernfs_node *lookup(struct kernfs_node *dir, const char *name, size_t len, const void *ns)
{
    if (kernfs_type(dir) != KERNFS_DIR || (dir->flags & KERNFS_REMOVING)) return NULL;
    struct rb_node *rb = dir->dir.children.rb_node;
    while (rb) {
        struct kernfs_node *kn = rb_entry(rb, struct kernfs_node, rb);
        int order = compare_name(kn, name, len, ns);
        if (!order) return kn;
        rb = order < 0 ? rb->rb_left : rb->rb_right;
    }
    return NULL;
}

struct kernfs_node *kernfs_find_and_get_ns(struct kernfs_node *parent, const char *name, const void *ns)
{
    if (!parent || !name) return NULL;
    struct kernfs_root *root = kernfs_root(parent);
    down_read(&root->kernfs_rwsem);
    struct kernfs_node *kn = lookup(parent, name, strlen(name), ns);
    kernfs_get(kn);
    up_read(&root->kernfs_rwsem);
    return kn;
}
EXPORT_SYMBOL_GPL(kernfs_find_and_get_ns);

struct kernfs_node *kernfs_walk_and_get_ns(struct kernfs_node *parent, const char *path, const void *ns)
{
    if (!parent || !path) return NULL;
    struct kernfs_root *root = kernfs_root(parent);
    down_read(&root->kernfs_rwsem);
    struct kernfs_node *kn = parent;
    while (kn && *path) {
        if (*path == '/') { ++path; continue; }
        const char *end = strchr(path, '/');
        size_t len = end ? (size_t)(end - path) : strlen(path);
        kn = lookup(kn, path, len, ns);
        path += len;
    }
    kernfs_get(kn);
    up_read(&root->kernfs_rwsem);
    return kn;
}

/* Enter with the tree write lock. A child callback may itself need that
 * lock during teardown, so drain only after unlinking and dropping it. */
static void remove_locked(struct kernfs_node *kn)
{
    struct kernfs_root *root = kernfs_root(kn);
    if (kn->flags & KERNFS_REMOVING) {
        up_write(&root->kernfs_rwsem);
        return;
    }
    kn->flags |= KERNFS_REMOVING;
    kn->flags &= ~KERNFS_ACTIVATED;
    unlink_node(kn);
    while (kernfs_type(kn) == KERNFS_DIR && !RB_EMPTY_ROOT(&kn->dir.children)) {
        struct kernfs_node *child = rb_entry(rb_first(&kn->dir.children), struct kernfs_node, rb);
        kernfs_get(child);
        up_write(&root->kernfs_rwsem);
        kernfs_remove(child);
        kernfs_put(child);
        down_write(&root->kernfs_rwsem);
    }
    up_write(&root->kernfs_rwsem);
    if (kernfs_type(kn) == KERNFS_FILE) kernfs_notify(kn);
    if (atomic_read(&kn->active))
        wait_event(root->deactivate_waitq, !atomic_read(&kn->active));
    kernfs_put(kn);
}

void kernfs_remove(struct kernfs_node *kn)
{
    if (!kn) return;
    down_write(&kernfs_root(kn)->kernfs_rwsem);
    remove_locked(kn);
}

void kernfs_break_active_protection(struct kernfs_node *kn)
{
    kernfs_put_active(kn);
}

void kernfs_unbreak_active_protection(struct kernfs_node *kn)
{
    atomic_inc(&kn->active);
}

/** @brief Let a store callback withdraw its own file and elect one teardown owner. */
bool kernfs_remove_self(struct kernfs_node *kn)
{
    struct kernfs_root *root = kernfs_root(kn);
    down_write(&root->kernfs_rwsem);
    kernfs_break_active_protection(kn);
    bool owner = !(kn->flags & (KERNFS_SUICIDAL | KERNFS_REMOVING));
    if (owner) {
        kn->flags |= KERNFS_SUICIDAL;
        remove_locked(kn);
        down_write(&root->kernfs_rwsem);
        kn->flags |= KERNFS_SUICIDED;
    } else if (kn->flags & KERNFS_SUICIDAL) {
        up_write(&root->kernfs_rwsem);
        wait_event(root->deactivate_waitq,
                   (READ_ONCE(kn->flags) & KERNFS_SUICIDED) && !atomic_read(&kn->active));
        down_write(&root->kernfs_rwsem);
    }
    kernfs_unbreak_active_protection(kn);
    up_write(&root->kernfs_rwsem);
    return owner;
}

int kernfs_remove_by_name_ns(struct kernfs_node *parent, const char *name, const void *ns)
{
    struct kernfs_node *kn = kernfs_find_and_get_ns(parent, name, ns);
    if (!kn) return -ENOENT;
    kernfs_remove(kn);
    kernfs_put(kn);
    return 0;
}

/** @brief Take a parent reference while directory moves are excluded. */
struct kernfs_node *kernfs_get_parent(struct kernfs_node *kn)
{
    struct kernfs_root *root = kernfs_root(kn);
    down_read(&root->kernfs_rwsem);
    struct kernfs_node *parent = kn->parent;
    kernfs_get(parent);
    up_read(&root->kernfs_rwsem);
    return parent;
}

int kernfs_name(struct kernfs_node *kn, char *buf, size_t buflen)
{
    if (!kn) return strscpy(buf, "(null)", buflen);
    struct kernfs_root *root = kernfs_root(kn);
    down_read(&root->kernfs_rwsem);
    int len = strscpy(buf, kn->parent ? kn->name : "/", buflen);
    up_read(&root->kernfs_rwsem);
    return len;
}

/** @brief Preserve node identity, children and existing open files across a move. */
int kernfs_rename_ns(struct kernfs_node *kn, struct kernfs_node *parent,
                     const char *name, const void *ns)
{
    if (!kn || !kn->parent || !parent || kernfs_type(parent) != KERNFS_DIR ||
        kernfs_root(parent) != kernfs_root(kn) || !name) return -EINVAL;
    struct kernfs_root *root = kernfs_root(kn);
    struct kernfs_node *old_parent = NULL;
    const char *old_name = NULL;
    int rc = -ENOENT;
    down_write(&root->kernfs_rwsem);
    if ((kn->flags | parent->flags) & KERNFS_REMOVING) goto out;
    rc = -EINVAL;
    if (!*name || strchr(name, '/') || !strcmp(name, ".") || !strcmp(name, "..")) goto out;
    for (struct kernfs_node *p = parent; p; p = p->parent)
        if (p == kn) goto out;
    size_t length = strlen(name);
    if (length > 255) { rc = -ENAMETOOLONG; goto out; }
    struct kernfs_node *other = lookup(parent, name, length, ns);
    if (other) { rc = other == kn ? 0 : -EEXIST; goto out; }
    if (strcmp(name, kn->name)) {
        char *copy = kmalloc(length + 1, GFP_KERNEL);
        if (!copy) { rc = -ENOMEM; goto out; }
        old_name = kn->name;
        kn->name = memcpy(copy, name, length + 1);
    }
    unlink_node(kn);
    old_parent = kn->parent;
    kernfs_get(parent);
    kn->parent = parent;
    kn->ns = ns;
    rc = link_node(kn);
out:
    up_write(&root->kernfs_rwsem);
    kernfs_put(old_parent);
    if (old_name != (const char *)(kn + 1)) kfree(old_name);
    return rc;
}

static int kernfs_path_from_node_locked(struct kernfs_node *to, struct kernfs_node *from,
                                        char *buf, size_t size)
{
    struct kernfs_node *common = from;
    unsigned int up = 0;
    for (;;) {
        struct kernfs_node *kn = to;
        while (kn && kn != common) kn = kn->parent;
        if (kn) break;
        common = common->parent;
        ++up;
    }
    size_t len = 1 + up * 3;
    for (struct kernfs_node *kn = to; kn != common; kn = kn->parent)
        len += strlen(kn->name) + (kn != to);
    if (to == common && up) --len;
    if (!buf || len >= size) return (int)len;
    buf[len] = 0;
    buf[0] = '/';
    for (unsigned int i = 0; i < up; ++i) {
        buf[3 * i + 1] = buf[3 * i + 2] = '.';
        if (3 * i + 3 < len) buf[3 * i + 3] = '/';
    }
    size_t pos = len;
    for (struct kernfs_node *kn = to; kn != common; kn = kn->parent) {
        size_t n = strlen(kn->name);
        if (kn != to) buf[--pos] = '/';
        pos -= n;
        memcpy(buf + pos, kn->name, n);
    }
    return len;
}

int kernfs_path_from_node(struct kernfs_node *to, struct kernfs_node *from, char *buf, size_t size)
{
    if (!to) return strscpy(buf, "(null)", size);
    struct kernfs_root *root = kernfs_root(to);
    if (!from) from = root->kn;
    if (kernfs_root(from) != root) return -EINVAL;
    down_read(&root->kernfs_rwsem);
    int len = kernfs_path_from_node_locked(to, from, buf, size);
    up_read(&root->kernfs_rwsem);
    return len;
}
