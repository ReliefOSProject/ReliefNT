/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_USER_NAMESPACE_H
#define RELIEFNT_USER_NAMESPACE_H

#include <reliefnt/task/types.h>
#include <linux/capability.h>

/** @brief Reference-counted credential scope with immutable parent and owner.
 * NULL represents the initial namespace. IDs in task credentials remain global
 * kernel IDs. Each child retains its parent until its own final release.
 */
struct user_namespace {
    uint64_t references;
    struct user_namespace *parent;
    uint32_t owner;
    uint32_t level;
};

/** @brief Allocate a child credential scope without changing its creator.
 * @param creator Execution-owned source credentials, required.
 * @param out Empty output receiving one owned reference, NULL on failure.
 * @return Zero, -EINVAL, -ENOSPC at 32 levels, or -ENOMEM. No user access or
 * publication occurs. Caller holds execution ownership outside scheduler_lock.
 */
int user_namespace_create(const struct task *creator, struct user_namespace **out);

/** @brief Retain an existing namespace or the permanent initial scope.
 * @param ns Borrowed live namespace, nullable for the initial namespace.
 * @return The same pointer with one additional owned reference when non-NULL.
 * Atomic and allocation-free, including under scheduler_lock.
 */
struct user_namespace *user_namespace_get(struct user_namespace *ns);

/** @brief Release a namespace reference and any unreferenced ancestors.
 * @param ns Owned reference, nullable for the initial namespace.
 * Atomic reference retirement may free heap objects, with no provider I/O,
 * user access or scheduler lock acquisition.
 */
void user_namespace_put(struct user_namespace *ns);

/** @brief Read effective authority over initial-namespace resources.
 * @param task Borrowed stable credentials, NULL has no user capability.
 * @return Effective capabilities for the initial namespace, otherwise zero.
 * Local capabilities never grant authority over an ancestor. No references,
 * locks, allocation or user access. Trusted kernel callers handle NULL at
 * their own authorization boundary.
 */
static inline uint64_t task_initial_capabilities(const struct task *task)
{
    return task && !task->user_ns ? task->cap_effective : 0;
}

/** @brief Authorize a capability in the exact owning user namespace.
 * @param task Borrowed execution-owned caller, nullable.
 * @param ns Borrowed target scope, NULL selects the initial namespace.
 * @param capability Linux capability index.
 * @return True for a scoped effective capability or ownership of a child
 * scope. Effective capabilities extend to descendants. Neither descendants
 * nor siblings gain authority over an ancestor or each other. The caller
 * stabilizes both ancestry and credentials. No locks or references are taken.
 */
static inline bool task_ns_capable(const struct task *task,
                                    const struct user_namespace *ns,
                                    unsigned capability)
{
    if (!task || capability > CAP_LAST_CAP) return false;
    for (;;) {
        if (task->user_ns == ns)
            return (task->cap_effective & (UINT64_C(1) << capability)) != 0;
        if (!ns) return false;
        if (ns->parent == task->user_ns && ns->owner == task->euid) return true;
        ns = ns->parent;
    }
}

#endif
