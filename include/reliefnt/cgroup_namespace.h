/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_CGROUP_NAMESPACE_H
#define RELIEFNT_CGROUP_NAMESPACE_H

#include <reliefnt/types.h>

struct cgroup;
struct task;
struct user_namespace;

/** @brief Immutable cgroup namespace root and owner. NULL represents the initial view. */
struct cgroup_namespace {
    uint64_t references, nsfs_inode;
    struct cgroup *root;
    struct user_namespace *owner;
};

/** @brief Capture the task's membership under scheduler_lock; return an owned view. */
int cgroup_namespace_create(const struct task *task, struct user_namespace *owner,
                            struct cgroup_namespace **out) __attribute__((weak));
void cgroup_namespace_destroy(struct cgroup_namespace *ns) __attribute__((weak));

static inline struct cgroup_namespace *cgroup_namespace_get(struct cgroup_namespace *ns)
{
    if (ns) ++ns->references;
    return ns;
}

static inline void cgroup_namespace_put(struct cgroup_namespace *ns)
{
    if (ns && !--ns->references && cgroup_namespace_destroy)
        cgroup_namespace_destroy(ns);
}

static inline struct user_namespace *cgroup_namespace_owner(const struct cgroup_namespace *ns)
{
    return ns ? ns->owner : NULL;
}

#endif
