/* SPDX-License-Identifier: Apache-2.0 */
#define kernel_malloc fixture_kernel_malloc
#include "permission_graph_fixture.h"
#undef kernel_malloc
#include "../../kernel/landlock/internal.h"

static int allocation_budget = -1;

/** @brief Inject failures into production allocations while counting all pins.
 * @param size Requested allocation size. @return Allocation or injected NULL. */
void *kernel_malloc(size_t size)
{
    if (!allocation_budget) return NULL;
    if (allocation_budget > 0) --allocation_budget;
    return fixture_kernel_malloc(size);
}

/** @brief Provide the fixture's canonical descriptor slots to the real syscall.
 * @param task Fixture owner. @param fd Raw native fd. @return Borrowed slot. */
struct task_file *task_file_for_io(struct task *task, int fd)
{
    return fd >= 0 && fd < (int)SCHED_TASK_FILE_MAX && task->files[fd].used ?
        task_file_description(&task->files[fd]) : NULL;
}

/** @brief Allocate an anonymous fixture OFD for the real ruleset constructor.
 * @param task Fixture owner. @param minimum First candidate.
 * @param slot Required output. @return Descriptor or EMFILE. */
int task_allocate_fd(struct task *task, int minimum, struct task_file **slot)
{
    for (int fd = minimum; fd < (int)SCHED_TASK_FILE_MAX; ++fd) {
        if (task->files[fd].used) continue;
        *slot = &task->files[fd];
        **slot = (struct task_file){.used = 1};
        return fd;
    }
    return -EMFILE;
}

/** @brief Borrow a validated host operand for production syscall validation.
 * @param task Unused fixture caller. @param pointer Host address.
 * @param length Required bytes. @param out Borrowed snapshot output.
 * @return Zero or EFAULT for the deliberately invalid test addresses. */
int task_lookup_user_bytes(struct task *task, uint64_t pointer, uint32_t length, struct task_user_text *out)
{
    (void)task; (void)length;
    *out = (struct task_user_text){0};
    if (pointer < 4096) return -EFAULT;
    out->text = (const char *)(uintptr_t)pointer;
    return 0;
}

/** @brief Resolve a fixture pathname through the production VFS walker.
 * @param name Fixture path. @return Owned resolved path. */
static struct vfs_path path(const char *name)
{
    struct vfs_path result = {0};
    assert(!vfs_path_lookup(&fixture_ns, &fixture_root, &fixture_root, name, VFS_LOOKUP_FOLLOW, &result));
    return result;
}

/** @brief Verify immutable layers, inheritance, parent identity and rollback. */
static void policy_test(void)
{
    struct vfs_path root = path("/"), owner = path("/data"), child = path("/data/file");
    struct task caller = {0}, inherited = {0}, outside = {0};
    struct landlock_ruleset *ruleset = landlock_ruleset_new(LANDLOCK_FS_ALL);
    assert(ruleset);
    assert(!landlock_check_access(&caller, &child, LANDLOCK_FS_ALL));
    assert(!landlock_ruleset_add(ruleset, &owner, LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_READ_DIR));
    assert(!landlock_restrict(&caller, ruleset));
    assert(!landlock_check_access(&caller, &child, LANDLOCK_ACCESS_FS_READ_FILE));
    assert(!landlock_denied_access(&caller, &child, 0));
    assert(!landlock_denied_access(&caller, &child, LANDLOCK_ACCESS_FS_READ_FILE));
    assert(landlock_denied_access(&caller, &child,
        LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_TRUNCATE) == LANDLOCK_ACCESS_FS_TRUNCATE);
    assert(landlock_check_access(&caller, &child, LANDLOCK_ACCESS_FS_WRITE_FILE) == -EACCES);
    assert(landlock_check_access(&caller, &root, LANDLOCK_ACCESS_FS_READ_DIR) == -EACCES);
    assert(landlock_check_access(&caller, NULL, LANDLOCK_ACCESS_FS_READ_FILE) == -EACCES);
    assert(!landlock_ruleset_add(ruleset, &root, LANDLOCK_FS_ALL));
    assert(landlock_check_access(&caller, &child, LANDLOCK_ACCESS_FS_WRITE_FILE) == -EACCES);
    landlock_inherit(&inherited, &caller);
    assert(landlock_ptrace_allowed(&caller, &inherited));
    assert(!landlock_ptrace_allowed(&caller, &outside));
    assert(landlock_ptrace_allowed(&outside, &caller));
    landlock_release(&caller);
    assert(!landlock_check_access(&inherited, &child, LANDLOCK_ACCESS_FS_READ_FILE));
    landlock_ruleset_free(ruleset);
    landlock_release(&inherited);

    ruleset = landlock_ruleset_new(LANDLOCK_ACCESS_FS_READ_FILE);
    assert(ruleset);
    assert(!landlock_ruleset_add(ruleset, &root, LANDLOCK_ACCESS_FS_READ_FILE));
    allocation_budget = 0;
    assert(landlock_restrict(&caller, ruleset) == -ENOMEM);
    assert(!caller.landlock_domain);
    allocation_budget = 1;
    assert(landlock_restrict(&caller, ruleset) == -ENOMEM);
    assert(!caller.landlock_domain);
    allocation_budget = -1;
    for (unsigned i = 0; i < 16; ++i) assert(!landlock_restrict(&caller, ruleset));
    assert(landlock_restrict(&caller, ruleset) == -E2BIG);
    landlock_ruleset_free(ruleset);
    landlock_release(&caller);

    ruleset = landlock_ruleset_new(LANDLOCK_FS_ALL);
    allocation_budget = 0;
    assert(landlock_ruleset_add(ruleset, &owner, LANDLOCK_ACCESS_FS_READ_DIR) == -ENOMEM);
    assert(!ruleset->count);
    allocation_budget = -1;
    assert(landlock_ruleset_add(ruleset, &child, LANDLOCK_ACCESS_FS_READ_DIR) == -EINVAL);
    assert(!landlock_ruleset_add(ruleset, &child, LANDLOCK_ACCESS_FS_READ_FILE));
    assert(!landlock_ruleset_add(ruleset, &child, LANDLOCK_ACCESS_FS_WRITE_FILE));
    assert(ruleset->count == 1);
    assert(!landlock_restrict(&caller, ruleset));
    assert(!landlock_check_access(&caller, &child, LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_WRITE_FILE));
    assert(landlock_check_access(&caller, &owner, LANDLOCK_ACCESS_FS_READ_DIR) == -EACCES);
    landlock_ruleset_free(ruleset);
    landlock_release(&caller);
    vfs_path_put(&child); vfs_path_put(&owner); vfs_path_put(&root);
    puts("PASS immutable policies, inheritance, sixteen layers, exact files and allocation rollback");
}

/** @brief Check directory permission unions and cross-directory amplification. */
static void refer_test(void)
{
    struct vfs_path root = path("/"), owner = path("/data"), child = path("/data/file");
    struct task caller = {0};
    uint64_t mutation = LANDLOCK_ACCESS_FS_MAKE_REG | LANDLOCK_ACCESS_FS_REMOVE_FILE;
    struct landlock_ruleset *ruleset = landlock_ruleset_new(mutation);
    assert(!landlock_ruleset_add(ruleset, &root, mutation));
    assert(!landlock_restrict(&caller, ruleset));
    assert(!landlock_check_refer(&caller, &owner, &child, &owner, NULL, true, 0));
    assert(landlock_check_refer(&caller, &owner, &child, &root, NULL, true, 0) == -EXDEV);
    landlock_ruleset_free(ruleset); landlock_release(&caller);

    ruleset = landlock_ruleset_new(mutation | LANDLOCK_ACCESS_FS_REFER | LANDLOCK_ACCESS_FS_READ_FILE);
    assert(!landlock_ruleset_add(ruleset, &root, mutation | LANDLOCK_ACCESS_FS_REFER));
    assert(!landlock_ruleset_add(ruleset, &owner, LANDLOCK_ACCESS_FS_READ_FILE));
    assert(!landlock_restrict(&caller, ruleset));
    assert(!landlock_check_refer(&caller, &owner, &child, &root, NULL, true, 0));
    struct vfs_path outside = path("/dev/dri/renderD128");
    assert(landlock_check_refer(&caller, &root, &outside, &owner, NULL, false, 0) == -EXDEV);
    landlock_ruleset_free(ruleset); landlock_release(&caller);
    vfs_path_put(&outside); vfs_path_put(&child); vfs_path_put(&owner); vfs_path_put(&root);
    puts("PASS implicit REFER denial, same-directory rename and reparenting amplification checks");
}

/** @brief Check real syscall structures, errors, capabilities and FD ownership. */
static void syscall_test(void)
{
    struct task caller = {0};
    struct landlock_ruleset_attr attr = {.handled_access_fs = LANDLOCK_ACCESS_FS_READ_FILE};
    uint64_t ptr = (uint64_t)(uintptr_t)&attr;
    assert(landlock_syscall(&caller, __NR_landlock_create_ruleset, 0, 0, 1, 0) == 3);
    assert(landlock_syscall(&caller, __NR_landlock_create_ruleset, ptr, 8, 1, 0) == -EINVAL);
    assert(landlock_syscall(&caller, __NR_landlock_create_ruleset, 0, 8, 0, 0) == -EFAULT);
    assert(landlock_syscall(&caller, __NR_landlock_create_ruleset, ptr, 7, 0, 0) == -EINVAL);
    assert(landlock_syscall(&caller, __NR_landlock_create_ruleset, ptr, 4097, 0, 0) == -E2BIG);
    attr.handled_access_fs = 0;
    assert(landlock_syscall(&caller, __NR_landlock_create_ruleset, ptr, 8, 0, 0) == -ENOMSG);
    attr.handled_access_fs = 1ULL << 63;
    assert(landlock_syscall(&caller, __NR_landlock_create_ruleset, ptr, 8, 0, 0) == -EINVAL);
    attr.handled_access_fs = LANDLOCK_ACCESS_FS_READ_FILE;
    int fd = (int)landlock_syscall(&caller, __NR_landlock_create_ruleset, ptr, 8, 0, 0);
    assert(fd >= 0 && caller.files[fd].fd_flags == RELIEFOS_FD_CLOEXEC);
    assert(landlock_syscall(&caller, __NR_landlock_restrict_self, fd, 0, 0, 0) == -EPERM);
    caller.no_new_privs = true;
    assert(landlock_syscall(&caller, __NR_landlock_restrict_self, fd, 1, 0, 0) == -EINVAL);
    assert(landlock_syscall(&caller, __NR_landlock_restrict_self, -1, 0, 0, 0) == -EBADF);
    struct task_file *file = NULL;
    int parent = task_allocate_fd(&caller, 0, &file);
    file->path_ref = path("/data");
    assert(landlock_syscall(&caller, __NR_landlock_restrict_self, parent, 0, 0, 0) == -EBADFD);
    struct landlock_path_beneath_attr rule = {.allowed_access = LANDLOCK_ACCESS_FS_READ_FILE, .parent_fd = parent};
    assert(!landlock_syscall(&caller, __NR_landlock_add_rule, fd, 1, (uintptr_t)&rule, 0));
    rule.allowed_access = 0;
    assert(landlock_syscall(&caller, __NR_landlock_add_rule, fd, 1, (uintptr_t)&rule, 0) == -ENOMSG);
    rule.allowed_access = LANDLOCK_ACCESS_FS_WRITE_FILE;
    assert(landlock_syscall(&caller, __NR_landlock_add_rule, fd, 1, (uintptr_t)&rule, 0) == -EINVAL);
    assert(!landlock_syscall(&caller, __NR_landlock_restrict_self, fd, 0, 0, 0));
    landlock_ruleset_free((struct landlock_ruleset *)(uintptr_t)caller.files[fd].aux);
    vfs_path_put(&file->path_ref);
    landlock_release(&caller);
    puts("PASS Landlock syscall layout, version, errno ordering, no_new_privs and ruleset fds");
}

/** @brief Run production security code under sanitizers and check all pins.
 * @return Zero when every policy, syscall and lifecycle assertion passes. */
int main(void)
{
    fixture_start();
    policy_test(); refer_test(); syscall_test();
    fixture_finish();
    return 0;
}
