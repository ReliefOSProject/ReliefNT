/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/user_namespace.h>
#include <reliefnt/heap.h>
#include <linux/errno.h>

/** @copydoc user_namespace_get */
struct user_namespace *user_namespace_get(struct user_namespace *ns)
{
    if (ns) __atomic_add_fetch(&ns->references, 1, __ATOMIC_RELAXED);
    return ns;
}

/** @copydoc user_namespace_put */
void user_namespace_put(struct user_namespace *ns)
{
    while (ns && !__atomic_sub_fetch(&ns->references, 1, __ATOMIC_ACQ_REL)) {
        struct user_namespace *parent = ns->parent;
        kernel_free(ns);
        ns = parent;
    }
}

/** @copydoc user_namespace_create */
int user_namespace_create(const struct task *creator, struct user_namespace **out)
{
    if (!out) return -LINUX_EINVAL;
    *out = NULL;
    if (!creator) return -LINUX_EINVAL;
    uint32_t level = creator->user_ns ? creator->user_ns->level + 1 : 1;
    if (level > 32) return -LINUX_ENOSPC;
    struct user_namespace *ns = kernel_malloc(sizeof(*ns));
    if (!ns) return -LINUX_ENOMEM;
    *ns = (struct user_namespace){.references = 1,
        .parent = user_namespace_get(creator->user_ns),
        .owner = creator->euid, .level = level};
    *out = ns;
    return 0;
}
