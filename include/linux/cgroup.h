/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_CGROUP_H
#define _LINUX_CGROUP_H

#include <linux/ns_common.h>
#include <reliefnt/types.h>

struct cgroup;
struct task_struct;
struct user_namespace;

/** @brief Immutable cgroup namespace root and owner. NULL represents the initial view. */
extern struct cgroup_namespace init_cgroup_ns;
struct cgroup_namespace {
    struct ns_common ns;
    struct cgroup *root;
    struct user_namespace *user_ns;
};

/** @brief Capture the task's membership under scheduler_lock; return an owned view. */
int cgroup_namespace_create(const struct task_struct *task, struct user_namespace *owner,
                            struct cgroup_namespace **out) __attribute__((weak));
void cgroup_namespace_destroy(struct cgroup_namespace *ns) __attribute__((weak));

static inline void get_cgroup_ns(struct cgroup_namespace *ns)
{
    if (ns) refcount_inc(&ns->ns.count);
}

static inline void put_cgroup_ns(struct cgroup_namespace *ns)
{
    if (ns && refcount_dec_and_test(&ns->ns.count) && cgroup_namespace_destroy)
        cgroup_namespace_destroy(ns);
}

static inline struct user_namespace *cgroup_namespace_owner(const struct cgroup_namespace *ns)
{
    return ns ? ns->user_ns : NULL;
}

#endif
