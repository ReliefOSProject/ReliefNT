/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_IPC_NAMESPACE_H
#define _LINUX_IPC_NAMESPACE_H

#include <linux/ns_common.h>
#include <reliefnt/types.h>

struct task_struct;
struct user_namespace;
struct sysv_msg_state;
struct sysv_sem_state;
struct sysv_shm_state;

/* The permanent initial namespace is represented by NULL. Live tasks and
 * namespace file descriptors own references under kernel execution ownership. */
extern struct ipc_namespace init_ipc_ns;
struct ipc_namespace {
    struct ns_common ns;
    struct user_namespace *user_ns;
    struct sysv_msg_state *messages;
    struct sysv_sem_state *semaphores;
    struct sysv_shm_state *shared_memory;
};

/** @brief Create an empty IPC namespace owned by the given user scope.
 * @param owner Borrowed user namespace, nullable for the initial owner.
 * @param out Owned output on success. @return Zero or negative errno.
 */
int ipc_namespace_create(struct user_namespace *owner, struct ipc_namespace **out)
    __attribute__((weak));

/** @brief Destroy the objects of an unreferenced IPC namespace.
 * @param ns Owned final reference, already removed from task and nsfs access.
 */
void ipc_namespace_destroy(struct ipc_namespace *ns) __attribute__((weak));

/** @brief Retain an IPC namespace under execution ownership.
 * @param ns Borrowed namespace, nullable. @return The retained namespace.
 */
static inline struct ipc_namespace *get_ipc_ns(struct ipc_namespace *ns)
{
    if (ns) refcount_inc(&ns->ns.count);
    return ns;
}

/** @brief Release an IPC namespace under execution ownership.
 * @param ns Owned namespace, nullable. Final release retires its IPC objects.
 */
static inline void put_ipc_ns(struct ipc_namespace *ns)
{
    if (ns && refcount_dec_and_test(&ns->ns.count) && ipc_namespace_destroy) ipc_namespace_destroy(ns);
}

/** @brief Borrow the user namespace that governs permissions on IPC objects. */
static inline struct user_namespace *ipc_namespace_owner(const struct ipc_namespace *ns)
{
    return ns ? ns->user_ns : NULL;
}

#endif
