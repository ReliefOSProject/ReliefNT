/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <reliefnt/heap.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/stat.h>

#define LANDLOCK_MAX_LAYERS 16u

/** @brief Release all references in an exclusively owned policy value.
 * @param policy Mutable or retiring snapshot under execution ownership. */
static void policy_clear(struct landlock_ruleset *policy)
{
    for (size_t i = 0; i < policy->count; ++i) vfs_path_put(&policy->rules[i].object);
    kernel_free(policy->rules);
    *policy = (struct landlock_ruleset){0};
}

/** @copydoc landlock_ruleset_new */
struct landlock_ruleset *landlock_ruleset_new(uint64_t handled)
{
    struct landlock_ruleset *ruleset = kernel_malloc(sizeof(*ruleset));
    if (ruleset) *ruleset = (struct landlock_ruleset){.handled = handled};
    return ruleset;
}

/** @copydoc landlock_ruleset_free */
void landlock_ruleset_free(struct landlock_ruleset *ruleset)
{
    if (!ruleset) return;
    policy_clear(ruleset);
    kernel_free(ruleset);
}

/** @copydoc landlock_ruleset_add */
int landlock_ruleset_add(struct landlock_ruleset *ruleset, const struct vfs_path *path, uint64_t access)
{
    const struct storage_node *node = vfs_path_node(path);
    if (!node || !access || (access & ~ruleset->handled)) return -EINVAL;
    if (node->type != RELIEFOS_FS_TYPE_DIR && (access & ~LANDLOCK_FS_FILE)) return -EINVAL;
    for (size_t i = 0; i < ruleset->count; ++i) {
        if (vfs_path_same_inode(&ruleset->rules[i].object, path)) {
            ruleset->rules[i].access |= access;
            return 0;
        }
    }
    if (ruleset->count == ruleset->capacity) {
        size_t capacity = ruleset->capacity ? ruleset->capacity * 2 : 8;
        if (capacity < ruleset->capacity || capacity > SIZE_MAX / sizeof(*ruleset->rules)) return -ENOMEM;
        struct landlock_rule *rules = kernel_malloc(capacity * sizeof(*rules));
        if (!rules) return -ENOMEM;
        if (ruleset->count) __builtin_memcpy(rules, ruleset->rules, ruleset->count * sizeof(*rules));
        kernel_free(ruleset->rules);
        ruleset->rules = rules;
        ruleset->capacity = capacity;
    }
    struct landlock_rule *rule = &ruleset->rules[ruleset->count++];
    *rule = (struct landlock_rule){.access = access};
    vfs_path_get(path, &rule->object);
    return 0;
}

/** @brief Release a domain's exclusive prefix iteratively with bounded stack.
 * @param domain Owned domain reference, nullable. Serialized path finalizers. */
static void domain_put(struct landlock_domain *domain)
{
    while (domain && __atomic_sub_fetch(&domain->references, 1, __ATOMIC_ACQ_REL) == 0) {
        struct landlock_domain *parent = domain->parent;
        policy_clear(&domain->policy);
        kernel_free(domain);
        domain = parent;
    }
}

/** @copydoc landlock_inherit */
void landlock_inherit(struct task *child, const struct task *parent)
{
    child->landlock_domain = parent->landlock_domain;
    if (child->landlock_domain)
        __atomic_add_fetch(&child->landlock_domain->references, 1, __ATOMIC_RELAXED);
}

/** @copydoc landlock_release */
void landlock_release(struct task *task)
{
    struct landlock_domain *domain = task->landlock_domain;
    task->landlock_domain = NULL;
    domain_put(domain);
}

/** @copydoc landlock_restrict */
int landlock_restrict(struct task *task, const struct landlock_ruleset *ruleset)
{
    if (task->landlock_domain && task->landlock_domain->depth >= LANDLOCK_MAX_LAYERS) return -E2BIG;
    struct landlock_domain *domain = kernel_malloc(sizeof(*domain));
    if (!domain) return -ENOMEM;
    *domain = (struct landlock_domain){.parent = task->landlock_domain, .references = 1,
        .depth = task->landlock_domain ? task->landlock_domain->depth + 1 : 1,
        .policy = {.handled = ruleset->handled}};
    if (ruleset->count) {
        domain->policy.rules = kernel_malloc(ruleset->count * sizeof(*ruleset->rules));
        if (!domain->policy.rules) { kernel_free(domain); return -ENOMEM; }
        domain->policy.count = domain->policy.capacity = ruleset->count;
        for (size_t i = 0; i < ruleset->count; ++i) {
            domain->policy.rules[i] = (struct landlock_rule){.access = ruleset->rules[i].access};
            vfs_path_get(&ruleset->rules[i].object, &domain->policy.rules[i].object);
        }
    }
    /* The task's old reference becomes the new node's parent reference. */
    task->landlock_domain = domain;
    return 0;
}

/** @brief Union inode grants at exactly one point in a layer's ancestry.
 * @param policy Borrowed immutable policy. @param path Borrowed actual path.
 * @param requested Rights still needed by the ancestry query.
 * @return Requested grants, without allocations, names or provider I/O. */
static uint64_t object_access(const struct landlock_ruleset *policy,
    const struct vfs_path *path, uint64_t requested)
{
    for (size_t i = 0; i < policy->count; ++i)
        if ((policy->rules[i].access & requested) &&
            vfs_path_same_inode(&policy->rules[i].object, path))
            return policy->rules[i].access & requested;
    return 0;
}

/** @brief Union matching object and directory-ancestor grants in one layer.
 * @param policy Borrowed immutable policy. @param path Borrowed retained path.
 * @param requested Rights whose grants must be found, possibly zero.
 * @return Requested allowed mask. Traversal follows the actual attachment and
 * stops once all requested rights have been granted. */
static uint64_t layer_access(const struct landlock_ruleset *policy,
    const struct vfs_path *path, uint64_t requested)
{
    if (!requested) return 0;
    uint64_t access = 0;
    struct vfs_path cursor = *path, parent;
    do {
        access |= object_access(policy, &cursor, requested & ~access);
        if (access == requested) break;
        if (!vfs_path_next_ancestor(&cursor, &parent)) break;
        cursor = parent;
    } while (true);
    return access;
}

/** @copydoc landlock_denied_access */
uint64_t landlock_denied_access(const struct task *task, const struct vfs_path *path, uint64_t access)
{
    uint64_t denied = 0;
    for (const struct landlock_domain *domain = task ? task->landlock_domain : NULL;
         domain; domain = domain->parent) {
        uint64_t requested = (domain->policy.handled | LANDLOCK_ACCESS_FS_REFER) & access & ~denied;
        uint64_t allowed = path && path->mount ? layer_access(&domain->policy, path, requested) : 0;
        denied |= requested & ~allowed;
    }
    return denied;
}

/** @copydoc landlock_check_access */
int landlock_check_access(const struct task *task, const struct vfs_path *path, uint64_t access)
{
    if (!task || !task->landlock_domain || !access) return 0;
    return landlock_denied_access(task, path, access) ? -EACCES : 0;
}

/** @copydoc landlock_make_access */
uint64_t landlock_make_access(uint32_t mode)
{
    switch (mode & LINUX_S_IFMT) {
    case LINUX_S_IFREG: return LANDLOCK_ACCESS_FS_MAKE_REG;
    case LINUX_S_IFDIR: return LANDLOCK_ACCESS_FS_MAKE_DIR;
    case LINUX_S_IFLNK: return LANDLOCK_ACCESS_FS_MAKE_SYM;
    case LINUX_S_IFCHR: return LANDLOCK_ACCESS_FS_MAKE_CHAR;
    case LINUX_S_IFBLK: return LANDLOCK_ACCESS_FS_MAKE_BLOCK;
    case LINUX_S_IFIFO: return LANDLOCK_ACCESS_FS_MAKE_FIFO;
    case LINUX_S_IFSOCK: return LANDLOCK_ACCESS_FS_MAKE_SOCK;
    default: return 0;
    }
}

/** @brief Map resolved VFS inode types to content-creation rights.
 * @param path Borrowed source/replacement inode, required.
 * @param access Receives the directory-content MAKE permission.
 * @return Zero or provider errno. Device metadata distinguishes block devices
 * and whiteouts. The caller retains the path across provider I/O. */
static int path_make_access(const struct vfs_path *path, uint64_t *access)
{
    const struct storage_node *node = vfs_path_node(path);
    uint32_t mode = LINUX_S_IFREG;
    if (node->type == RELIEFOS_FS_TYPE_DIR) mode = LINUX_S_IFDIR;
    else if (node->type == RELIEFOS_FS_TYPE_SYMLINK) mode = LINUX_S_IFLNK;
    else if (node->type == RELIEFOS_FS_TYPE_FIFO) mode = LINUX_S_IFIFO;
    else if (node->type == RELIEFOS_FS_TYPE_SOCKET) mode = LINUX_S_IFSOCK;
    else if (node->type == RELIEFOS_FS_TYPE_DEVICE) {
        struct linux_stat_abi status;
        int rc = vfs_path_stat(path, &status);
        if (rc) return rc;
        mode = status.st_mode & LINUX_S_IFMT;
        if (mode == LINUX_S_IFCHR && !status.st_rdev)
            mode = LINUX_S_IFREG;
    }
    *access = landlock_make_access(mode);
    return 0;
}

/** @brief Check whether reparenting adds any handled inherited permission.
 * @param policy Borrowed immutable policy. @param source Actual moved inode.
 * @param parent Destination directory whose inherited rights would apply.
 * @return True if every resulting handled grant was already available. */
static bool reparent_allowed(const struct landlock_ruleset *policy,
    const struct vfs_path *source, const struct vfs_path *parent)
{
    uint64_t relevant = policy->handled | LANDLOCK_ACCESS_FS_REFER;
    if (vfs_path_node(source)->type != RELIEFOS_FS_TYPE_DIR) relevant &= LANDLOCK_FS_FILE;
    uint64_t before = layer_access(policy, source, relevant);
    uint64_t after = layer_access(policy, parent, relevant) | object_access(policy, source, relevant);
    return !(after & relevant & ~before);
}

/** @copydoc landlock_check_refer */
int landlock_check_refer(const struct task *task, const struct vfs_path *old_parent,
    const struct vfs_path *source, const struct vfs_path *new_parent,
    const struct vfs_path *target, bool rename, uint32_t flags)
{
    if (!task || !task->landlock_domain) return 0;
    bool exchange = (flags & RENAME_EXCHANGE) != 0;
    bool target_exists = target && vfs_path_node(target);
    uint64_t old_access = 0, new_access = 0;
    int rc = path_make_access(source, &new_access);
    if (rc) return rc;
    if (rename) old_access = vfs_path_node(source)->type == RELIEFOS_FS_TYPE_DIR ?
        LANDLOCK_ACCESS_FS_REMOVE_DIR : LANDLOCK_ACCESS_FS_REMOVE_FILE;
    if (rename && target_exists) new_access |= vfs_path_node(target)->type == RELIEFOS_FS_TYPE_DIR ?
        LANDLOCK_ACCESS_FS_REMOVE_DIR : LANDLOCK_ACCESS_FS_REMOVE_FILE;
    if (exchange && target_exists) {
        uint64_t target_access = 0;
        rc = path_make_access(target, &target_access);
        if (rc) return rc;
        old_access |= target_access;
    }
    if (flags & RENAME_WHITEOUT) old_access |= LANDLOCK_ACCESS_FS_MAKE_REG;
    if (landlock_check_access(task, old_parent, old_access) ||
        landlock_check_access(task, new_parent, new_access)) return -EACCES;
    if (vfs_path_same_inode(old_parent, new_parent)) return 0;
    for (const struct landlock_domain *domain = task->landlock_domain; domain; domain = domain->parent) {
        if (!(layer_access(&domain->policy, old_parent, LANDLOCK_ACCESS_FS_REFER) & LANDLOCK_ACCESS_FS_REFER) ||
            !(layer_access(&domain->policy, new_parent, LANDLOCK_ACCESS_FS_REFER) & LANDLOCK_ACCESS_FS_REFER) ||
            !reparent_allowed(&domain->policy, source, new_parent) ||
            (exchange && target_exists && !reparent_allowed(&domain->policy, target, old_parent)))
            return -EXDEV;
    }
    return 0;
}

/** @copydoc landlock_ptrace_allowed */
bool landlock_ptrace_allowed(const struct task *caller, const struct task *target)
{
    if (!caller || !caller->landlock_domain) return true;
    for (const struct landlock_domain *domain = target ? target->landlock_domain : NULL;
         domain; domain = domain->parent)
        if (domain == caller->landlock_domain) return true;
    return false;
}
