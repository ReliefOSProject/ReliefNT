/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/net_namespace.h>
#include <reliefnt/user_namespace.h>
#include <reliefnt/heap.h>
#include <linux/errno.h>

/** @copydoc net_namespace_create */
int net_namespace_create(struct user_namespace *owner, struct net_namespace **out)
{
    if (!out) return -LINUX_EINVAL;
    *out = NULL;
    struct net_namespace *ns = kernel_malloc(sizeof(*ns));
    if (!ns) return -LINUX_ENOMEM;
    *ns = (struct net_namespace){.references = 1, .user_ns = user_namespace_get(owner)};
    *out = ns;
    return 0;
}

/** @copydoc net_namespace_get */
struct net_namespace *net_namespace_get(struct net_namespace *ns)
{
    if (ns) __atomic_add_fetch(&ns->references, 1, __ATOMIC_RELAXED);
    return ns;
}

/** @copydoc net_namespace_put */
void net_namespace_put(struct net_namespace *ns)
{
    if (!ns || __atomic_sub_fetch(&ns->references, 1, __ATOMIC_ACQ_REL)) return;
    user_namespace_put(ns->user_ns);
    kernel_free(ns);
}
