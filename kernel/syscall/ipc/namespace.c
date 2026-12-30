/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/proc_ns.h>
#include <linux/ipc_namespace.h>
#include <reliefnt/sched.h>
#include <reliefnt/syscall_internal.h>
#include <linux/user_namespace.h>
#include "sysv_ids.h"

struct ipc_namespace_storage {
    struct ipc_namespace ns;
    struct sysv_msg_state messages;
    struct sysv_sem_state semaphores;
    struct sysv_shm_state shared_memory;
};

/** @copydoc ipc_namespace_create */
int ipc_namespace_create(struct user_namespace *owner, struct ipc_namespace **out)
{
    *out = NULL;
    struct ipc_namespace_storage *storage = kernel_malloc(sizeof(*storage));
    if (!storage) return -LINUX_ENOMEM;
    __builtin_memset(storage, 0, sizeof(*storage));
    storage->ns = (struct ipc_namespace){
        .ns = { .count = REFCOUNT_INIT(1), .ops = &ipcns_operations },
        .user_ns = get_user_ns(owner),
        .messages = &storage->messages,
        .semaphores = &storage->semaphores,
        .shared_memory = &storage->shared_memory,
    };
    int rc = ns_alloc_inum(&storage->ns.ns);
    if (rc) { ipc_namespace_destroy(&storage->ns); return rc; }
    *out = &storage->ns;
    return 0;
}

/** @copydoc ipc_namespace_destroy */
void ipc_namespace_destroy(struct ipc_namespace *ns)
{
    sysv_msg_namespace_clear(ns->messages);
    sysv_sem_namespace_clear(ns->semaphores);
    sysv_shm_namespace_clear(ns->shared_memory);
    ns_free_inum(&ns->ns);
    put_user_ns(ns->user_ns);
    kernel_free((struct ipc_namespace_storage *)ns);
}
