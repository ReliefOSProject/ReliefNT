/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/ipc_namespace.h>
#include <reliefnt/sched.h>
#include <reliefnt/syscall_internal.h>
#include <reliefnt/user_namespace.h>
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
        .references = 1,
        .owner = user_namespace_get(owner),
        .messages = &storage->messages,
        .semaphores = &storage->semaphores,
        .shared_memory = &storage->shared_memory,
    };
    *out = &storage->ns;
    return 0;
}

/** @copydoc ipc_namespace_destroy */
void ipc_namespace_destroy(struct ipc_namespace *ns)
{
    sysv_msg_namespace_clear(ns->messages);
    sysv_sem_namespace_clear(ns->semaphores);
    sysv_shm_namespace_clear(ns->shared_memory);
    user_namespace_put(ns->owner);
    kernel_free((struct ipc_namespace_storage *)ns);
}

/** @copydoc ipc_namespace_install */
void ipc_namespace_install(struct task *task, struct ipc_namespace *ns)
{
    task_sysv_sem_exit(task);
    task_sysv_msg_cancel(task);
    struct ipc_namespace *old = task->ipc_ns;
    task->ipc_ns = ns;
    ipc_namespace_put(old);
}
