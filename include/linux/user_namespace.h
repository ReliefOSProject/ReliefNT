/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_USER_NAMESPACE_H
#define _LINUX_USER_NAMESPACE_H

#include <linux/ns_common.h>
#include <reliefnt/task/types.h>
#include <linux/capability.h>

#include <linux/uidgid.h>
#define UID_GID_MAP_MAX_BASE_EXTENTS 5
#define UID_GID_MAP_MAX_EXTENTS 340

struct uid_gid_extent {
    u32 first, lower_first, count;
};

/** @brief A published map is immutable. Small maps are kept in the first cache line. */
struct uid_gid_map {
    union {
        struct {
            struct uid_gid_extent extent[UID_GID_MAP_MAX_BASE_EXTENTS];
            u32 nr_extents;
        };
        struct {
            struct uid_gid_extent *forward, *reverse;
        };
    };
};
_Static_assert(sizeof(struct uid_gid_map) == 64, "unexpected uid_gid_map layout");

/** @brief Reference-counted credential scope with immutable parent and owner.
 * NULL represents the initial namespace. IDs in task credentials remain global
 * kernel IDs. Each child retains its parent until its own final release.
 */
extern struct user_namespace init_user_ns;
struct user_namespace {
    struct ns_common ns;
    struct user_namespace *parent;
    kuid_t owner;
    kgid_t group;
    int level;
    struct uid_gid_map uid_map, gid_map, projid_map;
    bool setgroups_denied;
    bool parent_could_setfcap;
};

enum user_namespace_file_kind {
    USER_NAMESPACE_UID_MAP,
    USER_NAMESPACE_GID_MAP,
    USER_NAMESPACE_SETGROUPS,
};

/** @brief Owned proc control capture with immutable opener authority.
 * Both namespace pointers hold references, including when they are equal.
 * IDs use kernel-global values. No task or supplementary group pointer escapes.
 */
struct user_namespace_file {
    struct user_namespace *target;
    struct user_namespace *opener_ns;
    uint32_t euid;
    uint32_t egid;
    uint64_t capabilities;
    enum user_namespace_file_kind kind;
};

/** @brief Convert one namespace-local UID or GID to a global kernel ID.
 * @param ns Borrowed live namespace, NULL for the initial identity mapping.
 * @param group Select the GID mapping. @param id Local ID.
 * @return Global ID, or UINT32_MAX for an unmapped or invalid ID.
 * Allocation-free acquire of the immutable map, safe under scheduler_lock.
 */
uint32_t user_namespace_id_to_kernel(const struct user_namespace *ns, bool group, uint32_t id);

/** @brief Convert one global kernel UID or GID into a namespace-local ID.
 * @param ns Borrowed live namespace, NULL for the initial identity mapping.
 * @param group Select the GID mapping. @param id Global kernel ID.
 * @return Local ID, or UINT32_MAX for an unmapped or invalid ID.
 * Allocation-free acquire of the immutable map, safe under scheduler_lock.
 */
uint32_t user_namespace_id_from_kernel(const struct user_namespace *ns, bool group, uint32_t id);

/** @brief Convert a global UID or GID for a userspace identity result.
 * @param ns Borrowed live namespace, NULL for the initial identity mapping.
 * @param group Select the GID mapping. @param id Global kernel ID.
 * @return Local ID, or the overflow identity 65534 when no mapping exists.
 * Allocation-free acquire of the immutable map, safe under scheduler_lock.
 */
uint32_t user_namespace_id_from_kernel_munged(const struct user_namespace *ns, bool group,
                                            uint32_t id);

/** @brief Test whether setgroups can run in a live namespace.
 * @param ns Borrowed namespace, NULL for the initial namespace.
 * @return True when a GID map exists and setgroups has not been denied.
 * Allocation-free acquire loads only. The caller checks CAP_SETGID separately.
 */
bool user_namespace_may_setgroups(const struct user_namespace *ns);

/** @brief Capture references and credentials for a proc namespace control.
 * @param target Borrowed namespace to retain, NULL for the initial namespace.
 * @param opener Borrowed execution-owned task, required.
 * @param kind Control selector. @param write Whether opened with write access.
 * @param out Required empty capture, cleared on failure.
 * @return Zero, -EINVAL, or -EACCES when setgroups lacks target CAP_SYS_ADMIN.
 * Execution ownership required. No task pointer or user memory is retained.
 */
int user_namespace_file_open(struct user_namespace *target, const struct task_struct *opener,
                            enum user_namespace_file_kind kind, bool write,
                            struct user_namespace_file *out);

/** @brief Render a live control through its retained namespace and viewer.
 * @param file Borrowed successful capture. @param offset Byte position.
 * @param buffer Writable kernel buffer, nullable at zero capacity.
 * @param capacity Maximum bytes. @param read Required actual count output.
 * @return Zero or -EINVAL. Execution ownership serializes control publication.
 * Reads survive target exit and never resolve a PID or transfer ownership.
 */
int user_namespace_file_read(const struct user_namespace_file *file, uint64_t offset,
                            void *buffer, uint32_t capacity, uint32_t *read);

/** @brief Commit a one-shot UID/GID map or irreversible setgroups policy.
 * @param file Borrowed successful writable control capture.
 * @param writer Borrowed current execution-owned task, required.
 * @param offset Required zero position. @param buffer Validated input bytes.
 * @param length Input size, below one page for maps and eight for setgroups.
 * @param written Required actual count output, zero on failure.
 * @return Zero or negative errno. Parent authority requires both current and
 * opener credentials, with the Linux single-ID owner exception. Invalid, denied
 * and OOM writes leave all maps and policy unchanged. The sole execution writer
 * serializes commits without holding scheduler_lock or a provider spinlock.
 */
int user_namespace_file_write(const struct user_namespace_file *file, const struct task_struct *writer,
                             uint64_t offset, const void *buffer, uint32_t length,
                             uint32_t *written);

/** @brief Release both namespace references held by an initialized capture.
 * @param file Owned capture, nullable. Clears it after release.
 * Execution-owned final close, with no user access, I/O or scheduler lock.
 */
void user_namespace_file_close(struct user_namespace_file *file);

/** @brief Allocate a child credential scope without changing its creator.
 * @param creator Execution-owned source credentials, required.
 * @param out Empty output receiving one owned reference, NULL on failure.
 * @return Zero, -EINVAL, -ENOSPC at 32 levels, or -ENOMEM. No user access or
 * publication occurs. Caller holds execution ownership outside scheduler_lock.
 */
int user_namespace_create(const struct task_struct *creator, struct user_namespace **out);

/** @brief Prepare a syscall-created scope after mapping and chroot admission.
 * @param task Execution-owned creator with retained filesystem paths, required.
 * @param out Required empty output receiving one owned namespace reference.
 * @return Zero, -EPERM for unmapped effective IDs or a restricted root, or a
 * namespace/path allocation error. No task state is changed. May call VFS,
 * so the caller must not hold scheduler_lock.
 */
int sched_task_user_namespace_create(const struct task_struct *task, struct user_namespace **out);

/** @brief Consume a validated scope and reset namespace-local authority.
 * @param task Execution-owned caller or unpublished child, required.
 * @param ns Owned target reference, NULL for the initial namespace.
 * Resets securebits, inheritable and ambient capabilities, and grants all
 * supported permitted/effective/bounding capabilities in the target scope.
 * Stored IDs, groups and no_new_privs survive. Scope-aware capability gains
 * reset dumpability and the parent-death signal before publication. No
 * allocation or user access. Releases the task's former namespace reference.
 */
void sched_task_user_namespace_install(struct task_struct *task, struct user_namespace *ns);

/** @brief Atomically prepare and install user, UTS, network and filesystem scopes.
 * @param task Current execution-owned task, required.
 * @param flags Validated CLONE_NEWUSER, CLONE_NEWNS, CLONE_NEWUTS, CLONE_NEWNET and CLONE_FS flags.
 * @return Zero, -EINVAL for a live thread group, or a preparation error.
 * Preparation runs outside scheduler_lock. Failures preserve credentials,
 * root/cwd/umask sharing, namespace references and publication state. UTS-only
 * and network-only requests preserve CLONE_FS sharing. New mount, UTS and network scopes require current
 * CAP_SYS_ADMIN or use authority from the user scope created in this operation.
 */
int sched_task_namespaces_unshare(struct task_struct *task, uint64_t flags);

/** @brief Join an authorized user scope through an authenticated held handle.
 * @param task Current execution-owned task, required.
 * @param ns Borrowed target held by the caller, NULL for the initial scope.
 * @return Zero, -EINVAL for the same scope, a live thread group or shared FS,
 * or -EPERM without target CAP_SYS_ADMIN. All rejection paths preserve state.
 * Retains the target on success and applies namespace-local credential reset.
 * Allocation-free and called outside scheduler_lock.
 */
int sched_task_user_namespace_join(struct task_struct *task, struct user_namespace *ns);

/** @brief Retain an existing namespace or the permanent initial scope.
 * @param ns Borrowed live namespace, nullable for the initial namespace.
 * @return The same pointer with one additional owned reference when non-NULL.
 * Atomic and allocation-free, including under scheduler_lock.
 */
struct user_namespace *get_user_ns(struct user_namespace *ns);

/** @brief Release a namespace reference and any unreferenced ancestors.
 * @param ns Owned reference, nullable for the initial namespace.
 * Atomic reference retirement may free heap objects, with no provider I/O,
 * user access or scheduler lock acquisition.
 */
void put_user_ns(struct user_namespace *ns);

/** @brief Read effective authority over initial-namespace resources.
 * @param task Borrowed stable credentials, NULL has no user capability.
 * @return Effective capabilities for the initial namespace, otherwise zero.
 * Local capabilities never grant authority over an ancestor. No references,
 * locks, allocation or user access. Trusted kernel callers handle NULL at
 * their own authorization boundary.
 */
static inline uint64_t task_initial_capabilities(const struct task_struct *task)
{
    return task && !task->user_ns ? task->cap_effective : 0;
}

/** @brief Authorize a capability in the exact owning user namespace.
 * @param caller_ns Retained caller scope, NULL for the initial namespace.
 * @param euid Global effective UID of the stable caller credentials.
 * @param capabilities Effective capability mask from those credentials.
 * @param ns Borrowed target scope, NULL selects the initial namespace.
 * @param capability Linux capability index.
 * @return True for a scoped effective capability or ownership of a child
 * scope. Effective capabilities extend to descendants. Neither descendants
 * nor siblings gain authority over an ancestor or each other. The caller
 * stabilizes both ancestry and credentials. No locks or references are taken.
 */
static inline bool user_namespace_capable(const struct user_namespace *caller_ns,
                                          uint32_t euid, uint64_t capabilities,
                                          const struct user_namespace *ns,
                                          unsigned capability)
{
    if (capability > CAP_LAST_CAP) return false;
    for (;;) {
        if (caller_ns == ns)
            return (capabilities & (UINT64_C(1) << capability)) != 0;
        if (!ns) return false;
        if (ns->parent == caller_ns && __kuid_val(ns->owner) == euid) return true;
        ns = ns->parent;
    }
}

/** @brief Check live task authority through the same scoped credential rule.
 * @param task Borrowed execution-owned credentials, nullable.
 * @param ns Borrowed target scope, NULL for the initial namespace.
 * @param capability Linux capability index.
 * @return Scoped authorization, false for NULL credentials. No side effects.
 */
static inline bool task_ns_capable(const struct task_struct *task,
                                  const struct user_namespace *ns,
                                  unsigned capability)
{
    return task && user_namespace_capable(task->user_ns, task->euid,
                                          task->cap_effective, ns, capability);
}

#endif
