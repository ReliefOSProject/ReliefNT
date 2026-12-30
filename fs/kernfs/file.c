/* SPDX-License-Identifier: Apache-2.0 */
#include "kernfs-internal.h"
#include <linux/err.h>
#include <linux/export.h>
#include <linux/stat.h>
#include <reliefnt/wait.h>

struct kernfs_node *__kernfs_create_file(struct kernfs_node *parent, const char *name, umode_t mode,
                                        kuid_t uid, kgid_t gid, loff_t size,
                                        const struct kernfs_ops *ops, void *priv, const void *ns,
                                        struct lock_class_key *key)
{
    (void)key;
    if (!parent || !ops || size < 0) return ERR_PTR(-EINVAL);
    struct kernfs_node *kn = kernfs_new_node(parent, name, S_IFREG | (mode & 07777), uid, gid,
                                            KERNFS_FILE, priv, ns);
    if (IS_ERR(kn)) return kn;
    kn->attr.ops = ops;
    kn->attr.size = size;
    atomic_set(&kn->attr.event, 1);
    init_waitqueue_head(&kn->attr.poll);
    int rc = kernfs_add_one(kn);
    if (rc) { kernfs_put(kn); return ERR_PTR(rc); }
    return kn;
}

/** @brief Notify poll users of an attribute change or removal. */
void kernfs_notify(struct kernfs_node *kn)
{
    if (!kn || kernfs_type(kn) != KERNFS_FILE) return;
    atomic_inc(&kn->attr.event);
    if (waitqueue_active(&kn->attr.poll)) wake_up_interruptible_all(&kn->attr.poll);
    if (atomic_read(&kn->count) > 1) kernel_poll_readiness_notify();
}
EXPORT_SYMBOL_GPL(kernfs_notify);
