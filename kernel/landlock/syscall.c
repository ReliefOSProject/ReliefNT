/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <reliefnt/heap.h>
#include <reliefnt/syscall_internal.h>
#include <reliefnt/syscall.h>
#include <linux/user_namespace.h>
#include <linux/errno.h>
#include <linux/syscall.h>

_Static_assert(sizeof(struct landlock_ruleset_attr) == 8, "Landlock ABI 1 ruleset");
_Static_assert(sizeof(struct landlock_path_beneath_attr) == 12, "packed Landlock rule");
_Static_assert(offsetof(struct landlock_path_beneath_attr, parent_fd) == 8, "Landlock fd offset");

/** @brief Copy a bounded binary operand through the common demand-paging path.
 * @param task Borrowed caller. @param pointer User virtual address.
 * @param size Required number of bytes. @param out Kernel destination.
 * @return Zero, usercopy retry or negative errno. Temporary memory is released. */
static int copy_operand(struct task_struct *task, uint64_t pointer, uint32_t size, void *out)
{
    struct task_user_text bytes = {0};
    int rc = task_lookup_user_bytes(task, pointer, size, &bytes);
    if (!rc) __builtin_memcpy(out, bytes.text, size);
    kernel_free(bytes.allocation);
    return rc;
}

/** @brief Retrieve a mutable ruleset from the original admitted canonical OFD.
 * @param task Calling descriptor-table owner. @param fd Signed native fd.
 * @param out Required borrowed ruleset output.
 * @return Zero, EBADF for an absent fd, or EBADFD for another descriptor type. */
static int ruleset_from_fd(struct task_struct *task, int32_t fd, struct landlock_ruleset **out)
{
    struct task_file *file = task_file_for_io(task, fd);
    if (!file) return -EBADF;
    if (file->kind != TASK_FILE_KIND_LANDLOCK || !file->aux) return -EBADFD;
    *out = (struct landlock_ruleset *)(uintptr_t)file->aux;
    return 0;
}

/** @brief Create a ruleset or answer a Linux Landlock ABI-version query.
 * @param task Calling task. @param pointer User attributes, NULL for version.
 * @param size User structure size. @param flags Linux create selector.
 * @return CLOEXEC read/write ruleset fd, version 3, or negative errno. */
static int64_t create_ruleset(struct task_struct *task, uint64_t pointer, uint64_t size, uint32_t flags)
{
    if (flags) {
        if (flags != LANDLOCK_CREATE_RULESET_VERSION || pointer || size) return -EINVAL;
        return 3;
    }
    if (size < sizeof(struct landlock_ruleset_attr)) return -EINVAL;
    if (size > 4096) return -E2BIG;
    struct task_user_text bytes = {0};
    int rc = task_lookup_user_bytes(task, pointer, (uint32_t)size, &bytes);
    if (rc) return rc;
    struct landlock_ruleset_attr attr;
    __builtin_memcpy(&attr, bytes.text, sizeof(attr));
    for (size_t i = sizeof(attr); i < size; ++i)
        if (bytes.text[i]) { rc = -E2BIG; break; }
    kernel_free(bytes.allocation);
    if (rc) return rc;
    if (attr.handled_access_fs & ~LANDLOCK_FS_ALL) return -EINVAL;
    if (!attr.handled_access_fs) return -ENOMSG;
    struct landlock_ruleset *ruleset = landlock_ruleset_new(attr.handled_access_fs);
    if (!ruleset) return -ENOMEM;
    struct task_file *file = NULL;
    int fd = task_allocate_fd(task, 0, &file);
    if (fd < 0) { landlock_ruleset_free(ruleset); return fd; }
    file->kind = TASK_FILE_KIND_LANDLOCK;
    file->node.type = RELIEFOS_FS_TYPE_DEVICE;
    file->flags = LINUX_O_RDWR;
    task_fd_set_descriptor_flags(task, fd, RELIEFOS_FD_CLOEXEC);
    file->aux = (uint64_t)(uintptr_t)ruleset;
    return fd;
}

/** @brief Add one inode-based path rule to a mutable ruleset descriptor.
 * @param task Calling task. @param fd Ruleset fd.
 * @param type Linux rule selector. @param pointer User rule attributes.
 * @param flags Must be zero. @return Zero or negative Linux errno/retry. */
static int64_t add_rule(struct task_struct *task, int32_t fd, uint32_t type, uint64_t pointer, uint32_t flags)
{
    if (flags || type != LANDLOCK_RULE_PATH_BENEATH) return -EINVAL;
    struct landlock_ruleset *ruleset = NULL;
    int rc = ruleset_from_fd(task, fd, &ruleset);
    if (rc) return rc;
    struct landlock_path_beneath_attr attr;
    rc = copy_operand(task, pointer, sizeof(attr), &attr);
    if (rc) return rc;
    if (!attr.allowed_access) return -ENOMSG;
    if (attr.allowed_access & ~ruleset->handled) return -EINVAL;
    struct task_file *parent = task_file_for_io(task, attr.parent_fd);
    if (!parent) return -EBADF;
    if (!parent->filp.f_path.mnt) return -EBADFD;
    return landlock_ruleset_add(ruleset, &parent->filp.f_path, attr.allowed_access);
}

/** @copydoc landlock_syscall */
int64_t landlock_syscall(struct task_struct *task, uint64_t number,
    uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3)
{
    if (!task) return -ESRCH;
    if (number == __NR_landlock_create_ruleset) return create_ruleset(task, a0, a1, (uint32_t)a2);
    if (number == __NR_landlock_add_rule) return add_rule(task, (int32_t)a0, (uint32_t)a1, a2, (uint32_t)a3);
    if (number != __NR_landlock_restrict_self) return -ENOSYS;
    if ((uint32_t)a1) return -EINVAL;
    if (!task->no_new_privs && !task_ns_capable(task, task->user_ns, CAP_SYS_ADMIN)) return -EPERM;
    struct landlock_ruleset *ruleset = NULL;
    int rc = ruleset_from_fd(task, (int32_t)a0, &ruleset);
    return rc ? rc : landlock_restrict(task, ruleset);
}
