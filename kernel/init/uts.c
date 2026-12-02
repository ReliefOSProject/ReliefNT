/* SPDX-License-Identifier: Apache-2.0 */
/* Namespaced UTS state for uname, hostname syscalls, and procfs. */
#include <reliefnt/uts.h>
#include <reliefnt/lock.h>
#include <reliefnt/sched.h>
#include <reliefnt/user_namespace.h>
#include <reliefnt/heap.h>
#include <linux/errno.h>

static struct kernel_spinlock uts_lock = KERNEL_SPINLOCK_INIT;
static struct uts_namespace initial_uts = {
    .hostname = "reliefos", .domainname = "(none)",
};

/** @copydoc uts_namespace_get */
struct uts_namespace *uts_namespace_get(struct uts_namespace *ns)
{
    if (ns) __atomic_add_fetch(&ns->references, 1, __ATOMIC_RELAXED);
    return ns;
}

/** @copydoc uts_namespace_put */
void uts_namespace_put(struct uts_namespace *ns)
{
    if (!ns || __atomic_sub_fetch(&ns->references, 1, __ATOMIC_ACQ_REL)) return;
    user_namespace_put(ns->user_ns);
    kernel_free(ns);
}

/** @copydoc uts_namespace_create */
int uts_namespace_create(const struct uts_namespace *source, struct user_namespace *owner,
                         struct uts_namespace **out)
{
    if (!out) return -LINUX_EINVAL;
    *out = NULL;
    struct uts_namespace *ns = kernel_malloc(sizeof(*ns));
    if (!ns) return -LINUX_ENOMEM;
    *ns = (struct uts_namespace){.references = 1, .user_ns = user_namespace_get(owner)};
    if (!source) source = &initial_uts;
    uint64_t flags;
    kernel_spin_lock_irqsave(&uts_lock, &flags);
    __builtin_memcpy(ns->hostname, source->hostname, sizeof(ns->hostname));
    __builtin_memcpy(ns->domainname, source->domainname, sizeof(ns->domainname));
    kernel_spin_unlock_irqrestore(&uts_lock, flags);
    *out = ns;
    return 0;
}

/** @brief Select the execution-owned caller's live identity or initial scope.
 * @return Borrowed scope, stable until the execution transaction completes.
 */
static struct uts_namespace *uts_current(void)
{
    struct task *task = sched_current_task();
    return task && task->uts_ns ? task->uts_ns : &initial_uts;
}

/** @copydoc linux_uts_names */
void linux_uts_names(char hostname[65], char domainname[65])
{
    struct uts_namespace *ns = uts_current();
    uint64_t flags;
    kernel_spin_lock_irqsave(&uts_lock, &flags);
    __builtin_memcpy(hostname, ns->hostname, 65);
    __builtin_memcpy(domainname, ns->domainname, 65);
    kernel_spin_unlock_irqrestore(&uts_lock, flags);
}

/** @copydoc linux_uts_set */
int linux_uts_set(const char *name, uint32_t length, int domain)
{
    char value[65] = {0};
    uint64_t flags;
    if (length > 64 || (!name && length)) return -22;
    if (length) __builtin_memcpy(value, name, length);
    struct uts_namespace *ns = uts_current();
    kernel_spin_lock_irqsave(&uts_lock, &flags);
    __builtin_memcpy(domain ? ns->domainname : ns->hostname, value, sizeof(value));
    kernel_spin_unlock_irqrestore(&uts_lock, flags);
    return 0;
}

/** @copydoc linux_uts_write */
int linux_uts_write(const void *buffer, uint32_t length, uint64_t offset,
                    int domain, uint32_t *written)
{
    if (!written) return -LINUX_EINVAL;
    *written = 0;
    if (!buffer && length) return -LINUX_EINVAL;
    if (!length) return 0;
    struct uts_namespace *ns = uts_current();
    const char *bytes = buffer;
    uint64_t flags;
    kernel_spin_lock_irqsave(&uts_lock, &flags);
    char *name = domain ? ns->domainname : ns->hostname;
    uint32_t end = 0;
    while (end < 64 && name[end]) ++end;
    if (offset <= end) {
        uint32_t position = (uint32_t)offset, consumed = 0;
        while (position < 64 && consumed < length && bytes[consumed] && bytes[consumed] != '\n')
            name[position++] = bytes[consumed++];
        __builtin_memset(name + position, 0, 65 - position);
    }
    kernel_spin_unlock_irqrestore(&uts_lock, flags);
    *written = length;
    return 0;
}
