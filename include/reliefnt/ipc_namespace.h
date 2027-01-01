/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_IPC_NAMESPACE_H
#define RELIEFNT_IPC_NAMESPACE_H

#include <reliefnt/types.h>

struct task;
struct user_namespace;
struct sysv_msg_state;
struct sysv_sem_state;
struct sysv_shm_state;

/* The permanent initial namespace is represented by NULL. Live tasks and
 * namespace file descriptors own references under kernel execution ownership. */
struct ipc_namespace {
    uint64_t references, nsfs_inode;
    struct user_namespace *owner;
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
static inline struct ipc_namespace *ipc_namespace_get(struct ipc_namespace *ns)
{
    if (ns) ++ns->references;
    return ns;
}

/** @brief Release an IPC namespace under execution ownership.
 * @param ns Owned namespace, nullable. Final release retires its IPC objects.
 */
static inline void ipc_namespace_put(struct ipc_namespace *ns)
{
    if (ns && !--ns->references && ipc_namespace_destroy) ipc_namespace_destroy(ns);
}

/** @brief Borrow the user namespace that governs permissions on IPC objects. */
static inline struct user_namespace *ipc_namespace_owner(const struct ipc_namespace *ns)
{
    return ns ? ns->owner : NULL;
}

/** @brief Apply SEM_UNDO for the old state and install an owned IPC reference.
 * @param task Execution-owned task. @param ns Owned new namespace, nullable.
 */
void ipc_namespace_install(struct task *task, struct ipc_namespace *ns) __attribute__((weak));

#endif
