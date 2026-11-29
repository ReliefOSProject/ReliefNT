#include <reliefnt/console.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <reliefnt/permissions.h>
#include "../../kernel/syscall/legacy.h"
#include "../../kernel/syscall/process/process.c"

static struct task caller, target;
static uint64_t readonly;
static unsigned namespace_allocations;
static bool fail_namespace_allocation;
static uint32_t counted_uid;
static uint64_t counted_tasks;

void *kernel_malloc(size_t size)
{
    if (fail_namespace_allocation) return NULL;
    void *memory = malloc(size);
    if (memory) ++namespace_allocations;
    return memory;
}

void kernel_free(void *memory)
{
    if (memory) --namespace_allocations;
    free(memory);
}
struct task *sched_current_task(void) { return &caller; }
struct task *sched_find(uint32_t pid) { return pid == 17 ? &target : NULL; }
uint64_t sched_user_task_count(uint32_t uid) { counted_uid = uid; return counted_tasks; }
bool user_range_ok(uint64_t p, uint64_t n) { return p >= 4096 && n <= UINT64_MAX - p; }
bool user_range_writable(uint64_t p, uint64_t n) { return p != readonly && user_range_ok(p, n); }
/* Standard ID syscalls must not consult a userspace service or mutate peers. */
void sched_set_task_identity(uint32_t p, const struct reliefos_user_info *u, uint32_t s)
{ (void)p; (void)u; (void)s; assert(0); }
void sched_set_session_identity(uint32_t p, const struct reliefos_user_info *u, uint32_t s)
{ (void)p; (void)u; (void)s; assert(0); }
uint32_t sched_next_session_id(void) { assert(0); return 0; }
void mm_free_pages(uint64_t p, uint32_t n) { (void)p; (void)n; assert(0); }
void power_reboot(void) { assert(0); __builtin_unreachable(); }
void power_shutdown(void) { assert(0); __builtin_unreachable(); }
void console_printf(const char *format, ...) { (void)format; }

void console_log(enum console_log_level level, const char *format, ...)
{
    (void)level; (void)format;
}

/** @brief Exercise real namespace ancestry, ownership and reference retirement. */
static void test_namespace_authority(void)
{
    struct task creator = {.euid = 1000};
    struct user_namespace *child, *sibling, *grandchild;
    assert(!user_namespace_create(&creator, &child));
    assert(!user_namespace_create(&creator, &sibling));
    assert(!task_ns_capable(&creator, NULL, CAP_SYS_ADMIN));
    assert(task_ns_capable(&creator, child, CAP_SYS_ADMIN));
    struct task member = {.euid = 2000, .user_ns = child,
        .cap_effective = UINT64_C(1) << CAP_KILL};
    assert(!user_namespace_create(&member, &grandchild));
    assert(task_ns_capable(&creator, grandchild, CAP_SYS_ADMIN));
    for (unsigned cap = 0; cap <= CAP_LAST_CAP; ++cap) {
        assert(task_ns_capable(&member, child, cap) == (cap == CAP_KILL));
        assert(task_ns_capable(&member, grandchild, cap));
        assert(!task_ns_capable(&member, NULL, cap));
        assert(!task_ns_capable(&member, sibling, cap));
    }
    member.euid = 3000;
    assert(!task_ns_capable(&member, grandchild, CAP_SYS_ADMIN));
    assert(task_ns_capable(&member, grandchild, CAP_KILL));
    assert(!task_initial_capabilities(&member));
    creator.euid = 3000;
    assert(!task_ns_capable(&creator, child, CAP_SYS_ADMIN));
    creator.cap_effective = UINT64_C(1) << CAP_SYS_ADMIN;
    assert(task_ns_capable(&creator, grandchild, CAP_SYS_ADMIN));
    assert(task_initial_capabilities(&creator) == (UINT64_C(1) << CAP_SYS_ADMIN));
    assert(!task_ns_capable(NULL, child, CAP_KILL));
    assert(!task_ns_capable(&member, child, CAP_LAST_CAP + 1));
    assert(!task_initial_capabilities(NULL));

    struct user_namespace *output = child;
    fail_namespace_allocation = true;
    assert(user_namespace_create(&member, &output) == -LINUX_ENOMEM && !output);
    fail_namespace_allocation = false;
    assert(child->references == 2);
    assert(user_namespace_create(NULL, &output) == -LINUX_EINVAL && !output);
    assert(user_namespace_create(&creator, NULL) == -LINUX_EINVAL);
    user_namespace_put(child);
    assert(task_ns_capable(&creator, grandchild, CAP_SYS_ADMIN));
    user_namespace_put(grandchild);
    user_namespace_put(sibling);
    assert(!namespace_allocations);

    creator.user_ns = NULL;
    for (unsigned i = 1; i <= 32; ++i) {
        assert(!user_namespace_create(&creator, &output));
        user_namespace_put(creator.user_ns);
        creator.user_ns = output;
        assert(output->level == i);
    }
    assert(user_namespace_create(&creator, &output) == -LINUX_ENOSPC && !output);
    user_namespace_put(creator.user_ns);
    assert(!namespace_allocations);
    assert(!user_namespace_get(NULL));
    user_namespace_put(NULL);
    puts("PASS user namespace capability ancestry, ownership, lifetime, OOM and depth");
}

/** @brief Publish real maps through the same controls used by procfs. */
static struct user_namespace *mapped_namespace(bool deny_groups)
{
    struct task root = {.cap_effective = (UINT64_C(1) << (CAP_LAST_CAP + 1)) - 1};
    struct user_namespace *ns = NULL;
    struct user_namespace_file file;
    uint32_t written;
    assert(!user_namespace_create(&root, &ns));
    if (deny_groups) {
        assert(!user_namespace_file_open(ns, &root, USER_NAMESPACE_SETGROUPS, true, &file));
        assert(!user_namespace_file_write(&file, &root, 0, "deny", 4, &written));
        user_namespace_file_close(&file);
    }
    const char uid_map[] = "0 1000 8\n20 2000 3\n";
    const char gid_map[] = "0 3000 8\n20 2500 3\n";
    assert(!user_namespace_file_open(ns, &root, USER_NAMESPACE_UID_MAP, true, &file));
    assert(!user_namespace_file_write(&file, &root, 0, uid_map, sizeof(uid_map) - 1, &written));
    user_namespace_file_close(&file);
    assert(!user_namespace_file_open(ns, &root, USER_NAMESPACE_GID_MAP, true, &file));
    assert(!user_namespace_file_write(&file, &root, 0, gid_map, sizeof(gid_map) - 1, &written));
    user_namespace_file_close(&file);
    return ns;
}

/** @brief Check userspace IDs while all stored credentials remain global. */
static void test_namespace_ids(void)
{
    const uint64_t caps = (UINT64_C(1) << (CAP_LAST_CAP + 1)) - 1;
    struct user_namespace *ns = mapped_namespace(false);
    caller = (struct task){.user_ns = ns, .uid = 1001, .euid = 1002, .suid = 1003,
        .fsuid = 1004, .gid = 3001, .egid = 3002, .sgid = 3003, .fsgid = 3004,
        .cap_effective = caps, .cap_permitted = caps};
    assert(syscall_process_control(LINUX_SYS_GETUID, 0, 0, 0, 0) == 1);
    assert(syscall_process_control(LINUX_SYS_GETEUID, 0, 0, 0, 0) == 2);
    assert(syscall_process_control(LINUX_SYS_GETGID, 0, 0, 0, 0) == 1);
    assert(syscall_process_control(LINUX_SYS_GETEGID, 0, 0, 0, 0) == 2);
    _Alignas(4) unsigned char output[13] = {0};
    uint32_t values[3];
    assert(!syscall_process_control(LINUX_SYS_GETRESUID, (uintptr_t)(output + 1),
        (uintptr_t)(output + 5), (uintptr_t)(output + 9), 0));
    __builtin_memcpy(values, output + 1, sizeof(values));
    assert(values[0] == 1 && values[1] == 2 && values[2] == 3);
    assert(!syscall_process_control(LINUX_SYS_GETRESGID, (uintptr_t)(output + 1),
        (uintptr_t)(output + 5), (uintptr_t)(output + 9), 0));
    __builtin_memcpy(values, output + 1, sizeof(values));
    assert(values[0] == 1 && values[1] == 2 && values[2] == 3);
    readonly = (uintptr_t)(output + 5);
    assert(syscall_process_control(LINUX_SYS_GETRESUID, (uintptr_t)(output + 1),
        readonly, (uintptr_t)(output + 9), 0) == -LINUX_EFAULT);
    readonly = 0;

    assert(syscall_process_control(LINUX_SYS_SETUID, 2000, 0, 0, 0) == -LINUX_EINVAL);
    assert(syscall_process_control(LINUX_SYS_SETGID, 3000, 0, 0, 0) == -LINUX_EINVAL);
    assert(caller.uid == 1001 && caller.gid == 3001);
    assert(!syscall_process_control(LINUX_SYS_SETUID, 1, 0, 0, 0));
    assert(caller.uid == 1001 && caller.euid == 1001 && caller.suid == 1001 && caller.fsuid == 1001);
    assert(!syscall_process_control(LINUX_SYS_SETGID, 2, 0, 0, 0));
    assert(caller.gid == 3002 && caller.egid == 3002 && caller.sgid == 3002 && caller.fsgid == 3002);
    assert(!syscall_process_control(LINUX_SYS_SETREUID, 20, 21, 0, 0));
    assert(caller.uid == 2000 && caller.euid == 2001 && caller.suid == 2001 && caller.fsuid == 2001);
    assert(!syscall_process_control(LINUX_SYS_SETREGID, 21, 20, 0, 0));
    assert(caller.gid == 2501 && caller.egid == 2500 && caller.sgid == 2500 && caller.fsgid == 2500);
    assert(syscall_process_control(LINUX_SYS_SETREUID, 0, 8, 0, 0) == -LINUX_EINVAL);
    assert(syscall_process_control(LINUX_SYS_SETREGID, 8, 0, 0, 0) == -LINUX_EINVAL);
    assert(caller.uid == 2000 && caller.gid == 2501);
    assert(!syscall_process_control(LINUX_SYS_SETRESUID, 0, UINT32_MAX, 2, 0));
    assert(caller.uid == 1000 && caller.euid == 2001 && caller.suid == 1002);
    assert(!syscall_process_control(LINUX_SYS_SETRESGID, 0, UINT32_MAX, 2, 0));
    assert(caller.gid == 3000 && caller.egid == 2500 && caller.sgid == 3002);
    assert(syscall_process_control(LINUX_SYS_SETRESUID, 1, 2, 8, 0) == -LINUX_EINVAL);
    assert(syscall_process_control(LINUX_SYS_SETRESGID, 1, 8, 2, 0) == -LINUX_EINVAL);
    assert(caller.uid == 1000 && caller.euid == 2001 && caller.suid == 1002);
    assert(caller.gid == 3000 && caller.egid == 2500 && caller.sgid == 3002);
    assert(!syscall_process_control(LINUX_SYS_SETRESUID, UINT32_MAX, UINT32_MAX, UINT32_MAX, 0));
    assert(caller.uid == 1000 && caller.euid == 2001 && caller.suid == 1002);
    assert(syscall_process_control(LINUX_SYS_SETFSUID, 3, 0, 0, 0) == 21);
    assert(caller.fsuid == 1003);
    assert(syscall_process_control(LINUX_SYS_SETFSGID, 3, 0, 0, 0) == 20);
    assert(caller.fsgid == 3003);
    assert(syscall_process_control(LINUX_SYS_SETFSUID, 8, 0, 0, 0) == 3 && caller.fsuid == 1003);
    assert(syscall_process_control(LINUX_SYS_SETFSGID, UINT32_MAX, 0, 0, 0) == 3 && caller.fsgid == 3003);

    caller.uid = caller.euid = caller.suid = caller.fsuid = 9999;
    caller.gid = caller.egid = caller.sgid = caller.fsgid = 9999;
    assert(syscall_process_control(LINUX_SYS_GETUID, 0, 0, 0, 0) == 65534);
    assert(syscall_process_control(LINUX_SYS_GETEUID, 0, 0, 0, 0) == 65534);
    assert(syscall_process_control(LINUX_SYS_GETGID, 0, 0, 0, 0) == 65534);
    assert(syscall_process_control(LINUX_SYS_GETEGID, 0, 0, 0, 0) == 65534);
    assert(!syscall_process_control(LINUX_SYS_GETRESUID, (uintptr_t)&values[0],
        (uintptr_t)&values[1], (uintptr_t)&values[2], 0));
    assert(values[0] == 65534 && values[1] == 65534 && values[2] == 65534);
    assert(!syscall_process_control(LINUX_SYS_GETRESGID, (uintptr_t)&values[0],
        (uintptr_t)&values[1], (uintptr_t)&values[2], 0));
    assert(values[0] == 65534 && values[1] == 65534 && values[2] == 65534);
    assert(syscall_process_control(LINUX_SYS_SETFSUID, UINT32_MAX, 0, 0, 0) == 65534);
    assert(syscall_process_control(LINUX_SYS_SETFSGID, 8, 0, 0, 0) == 65534);
    assert(caller.fsuid == 9999 && caller.fsgid == 9999);

    caller = (struct task){.user_ns = ns, .uid = 1001, .euid = 1002, .suid = 1003,
        .fsuid = 1002, .gid = 3001, .egid = 3002, .sgid = 3003, .fsgid = 3002};
    assert(syscall_process_control(LINUX_SYS_SETUID, 0, 0, 0, 0) == -LINUX_EPERM);
    assert(!syscall_process_control(LINUX_SYS_SETUID, 3, 0, 0, 0));
    assert(caller.uid == 1001 && caller.euid == 1003 && caller.suid == 1003);
    assert(!syscall_process_control(LINUX_SYS_SETRESUID, 3, 1, 3, 0));
    assert(caller.uid == 1003 && caller.euid == 1001 && caller.suid == 1003);
    assert(!syscall_process_control(LINUX_SYS_SETGID, 3, 0, 0, 0));
    assert(caller.gid == 3001 && caller.egid == 3003 && caller.sgid == 3003);
    assert(!syscall_process_control(LINUX_SYS_SETREGID, 3, 1, 0, 0));
    assert(caller.gid == 3003 && caller.egid == 3001 && caller.sgid == 3001);
    user_namespace_put(ns);
    caller = (struct task){0};
    assert(!namespace_allocations);
    puts("PASS namespace ID syscall mapping, overflow, sentinels and atomic validation");
}

/** @brief Root capability transitions use the UID zero of the current scope. */
static void test_namespace_root_fixup(void)
{
    const uint64_t caps = (1ULL << CAP_SETUID) | (1ULL << CAP_DAC_OVERRIDE) |
        (1ULL << CAP_KILL) | (1ULL << CAP_SYS_BOOT);
    struct user_namespace *ns = mapped_namespace(false);
    caller = (struct task){.user_ns = ns, .uid = 1000, .euid = 1000, .suid = 1000,
        .fsuid = 1000, .cap_permitted = caps, .cap_effective = caps, .cap_ambient = 1ULL << CAP_KILL};
    assert(!syscall_process_control(LINUX_SYS_SETUID, 1, 0, 0, 0));
    assert(!caller.cap_permitted && !caller.cap_effective && !caller.cap_ambient);
    caller = (struct task){.user_ns = ns, .uid = 1000, .euid = 1001, .suid = 1001,
        .fsuid = 1001, .cap_permitted = caps};
    assert(!syscall_process_control(LINUX_SYS_SETRESUID, UINT32_MAX, 0, UINT32_MAX, 0));
    assert(caller.cap_effective == caps && caller.euid == 1000);
    assert(!syscall_process_control(LINUX_SYS_SETRESUID, UINT32_MAX, 1, UINT32_MAX, 0));
    assert(!caller.cap_effective && caller.cap_permitted == caps);
    caller = (struct task){.user_ns = ns, .uid = 1000, .euid = 1000, .suid = 1000,
        .fsuid = 1000, .cap_permitted = caps, .cap_effective = caps};
    assert(syscall_process_control(LINUX_SYS_SETFSUID, 1, 0, 0, 0) == 0);
    assert(caller.cap_effective == (caps & ~(1ULL << CAP_DAC_OVERRIDE)));
    assert(syscall_process_control(LINUX_SYS_SETFSUID, 0, 0, 0, 0) == 1);
    assert(caller.cap_effective == caps);
    caller.securebits = SECBIT_KEEP_CAPS;
    caller.cap_ambient = 1ULL << CAP_KILL;
    assert(!syscall_process_control(LINUX_SYS_SETUID, 2, 0, 0, 0));
    assert(caller.cap_permitted == caps && !caller.cap_effective && !caller.cap_ambient);
    caller = (struct task){.user_ns = ns, .uid = 1000, .euid = 1000, .suid = 1000,
        .fsuid = 1000, .cap_permitted = caps, .cap_effective = caps,
        .securebits = SECBIT_NO_SETUID_FIXUP, .cap_ambient = 1ULL << CAP_KILL};
    counted_tasks = 2;
    sched_task_limits(&caller)->nproc.rlim_cur = 1;
    assert(!syscall_process_control(LINUX_SYS_SETUID, 2, 0, 0, 0));
    assert(caller.cap_permitted == caps && caller.cap_effective == caps && caller.cap_ambient);
    assert(caller.nproc_exceeded && counted_uid == 1002);
    assert(!syscall_process_control(LINUX_SYS_SETUID, 0, 0, 0, 0));
    assert(caller.nproc_exceeded && counted_uid == 1000);
    counted_tasks = 0;
    assert(syscall_process_control(LINUX_SYS_REBOOT, 0, 0, 0, 0) == -LINUX_EPERM);
    user_namespace_put(ns);
    caller = (struct task){0};
    assert(!namespace_allocations);
    puts("PASS namespace root set-ID fixups, securebits and global process counts");
}

/** @brief Supplementary groups are mapped before global sorting and publication. */
static void test_namespace_groups(void)
{
    struct user_namespace *ns = mapped_namespace(false);
    caller = (struct task){.user_ns = ns, .cap_effective = 1ULL << CAP_SETGID};
    _Alignas(4) unsigned char input[17];
    const uint32_t ids[] = {1, 20, 1, 0};
    __builtin_memcpy(input + 1, ids, sizeof(ids));
    assert(!syscall_legacy_filesystem(LINUX_SYS_SETGROUPS, 4, (uintptr_t)(input + 1), 0, 0, 0, 0));
    assert(caller.groups && caller.groups->count == 4);
    const uint32_t kernel_ids[] = {2500, 3000, 3001, 3001};
    assert(!__builtin_memcmp(caller.groups->ids, kernel_ids, sizeof(kernel_ids)));
    assert(syscall_legacy_filesystem(LINUX_SYS_GETGROUPS, 0, 0, 0, 0, 0, 0) == 4);
    assert(syscall_legacy_filesystem(LINUX_SYS_GETGROUPS, 4, (uintptr_t)(input + 1), 0, 0, 0, 0) == 4);
    uint32_t output[4];
    __builtin_memcpy(output, input + 1, sizeof(output));
    assert(output[0] == 20 && output[1] == 0 && output[2] == 1 && output[3] == 1);
    struct task_groups *previous = caller.groups;
    task_groups_retain(previous);
    const uint32_t invalid[] = {0, 8};
    assert(syscall_legacy_filesystem(LINUX_SYS_SETGROUPS, 2, (uintptr_t)invalid, 0, 0, 0, 0) == -LINUX_EINVAL);
    assert(caller.groups == previous && previous->references == 2);
    fail_namespace_allocation = true;
    assert(syscall_legacy_filesystem(LINUX_SYS_SETGROUPS, 4, (uintptr_t)ids, 0, 0, 0, 0) == -LINUX_ENOMEM);
    fail_namespace_allocation = false;
    assert(caller.groups == previous && previous->references == 2);
    readonly = (uintptr_t)output;
    assert(syscall_legacy_filesystem(LINUX_SYS_GETGROUPS, 4, readonly, 0, 0, 0, 0) == -LINUX_EFAULT);
    readonly = 0;
    assert(syscall_legacy_filesystem(LINUX_SYS_SETGROUPS, 1, 0, 0, 0, 0, 0) == -LINUX_EFAULT);
    assert(syscall_legacy_filesystem(LINUX_SYS_GETGROUPS, 3, (uintptr_t)output, 0, 0, 0, 0) == -LINUX_EINVAL);
    assert(syscall_legacy_filesystem(LINUX_SYS_SETGROUPS, UINT32_MAX, 0, 0, 0, 0, 0) == -LINUX_EINVAL);
    assert(syscall_legacy_filesystem(LINUX_SYS_SETGROUPS, 65537, 0, 0, 0, 0, 0) == -LINUX_EINVAL);
    caller.cap_effective = 0;
    assert(syscall_legacy_filesystem(LINUX_SYS_SETGROUPS, 0, 0, 0, 0, 0, 0) == -LINUX_EPERM);
    caller.cap_effective = 1ULL << CAP_SETGID;
    assert(!syscall_legacy_filesystem(LINUX_SYS_SETGROUPS, 0, 0, 0, 0, 0, 0));
    assert(!caller.groups && previous->references == 1);
    task_groups_put(previous);
    const uint32_t global_ids[] = {3000, 77};
    assert(!task_groups_set(&caller, global_ids, 2));
    assert(caller.groups->ids[0] == 77 && caller.groups->ids[1] == 3000);
    assert(syscall_legacy_filesystem(LINUX_SYS_GETGROUPS, 2, (uintptr_t)output, 0, 0, 0, 0) == 2);
    assert(output[0] == 65534 && output[1] == 0);
    task_groups_release(&caller);
    user_namespace_put(ns);

    ns = mapped_namespace(true);
    caller = (struct task){.user_ns = ns, .cap_effective = 1ULL << CAP_SETGID};
    assert(syscall_legacy_filesystem(LINUX_SYS_SETGROUPS, 0, 0, 0, 0, 0, 0) == -LINUX_EPERM);
    user_namespace_put(ns);
    struct task creator = {0};
    assert(!user_namespace_create(&creator, &ns));
    caller = (struct task){.user_ns = ns, .cap_effective = 1ULL << CAP_SETGID};
    assert(syscall_legacy_filesystem(LINUX_SYS_SETGROUPS, 0, 0, 0, 0, 0, 0) == -LINUX_EPERM);
    assert(syscall_process_control(LINUX_SYS_SETUID, 0, 0, 0, 0) == -LINUX_EINVAL);
    user_namespace_put(ns);
    caller = (struct task){.cap_effective = 1ULL << CAP_SETGID};
    assert(!syscall_legacy_filesystem(LINUX_SYS_SETGROUPS, 2, (uintptr_t)global_ids, 0, 0, 0, 0));
    assert(syscall_legacy_filesystem(LINUX_SYS_GETGROUPS, 2, (uintptr_t)output, 0, 0, 0, 0) == 2);
    assert(output[0] == 77 && output[1] == 3000);
    task_groups_release(&caller);
    assert(!namespace_allocations);
    puts("PASS mapped supplementary groups, order, duplicate IDs, denial and rollback");
}

int main(void)
{
    test_namespace_authority();
    test_namespace_ids();
    test_namespace_root_fixup();
    test_namespace_groups();
    caller = (struct task){.uid = 0, .euid = 0, .cap_effective = 0};
    assert(syscall_process_control(LINUX_SYS_REBOOT, 0, 0, 0, 0) == -LINUX_EPERM);
    caller = (struct task){.uid = 1000, .euid = 1000, .cap_effective = 1ULL << CAP_SYS_BOOT};
    assert(syscall_process_control(LINUX_SYS_REBOOT, 0, 0, 0, 0) == -LINUX_EINVAL);
    caller = (struct task){0};
    assert(syscall_process_prctl(LINUX_PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) == 0);
    assert(syscall_process_prctl(LINUX_PR_SET_NO_NEW_PRIVS, 1, 0, 0, 1) == -LINUX_EINVAL);
    assert(!caller.no_new_privs);
    assert(syscall_process_prctl(LINUX_PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0);
    assert(syscall_process_prctl(LINUX_PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) == 1);
    assert(syscall_process_prctl(LINUX_PR_SET_NO_NEW_PRIVS, 0, 0, 0, 0) == -LINUX_EINVAL);
    assert(caller.no_new_privs);
    caller.uid = 100;
    caller.euid = caller.fsuid = 101;
    caller.suid = 102;
    assert(syscall_process_control(LINUX_SYS_SETREUID, UINT32_MAX, 101, 0, 0) == 0);
    assert(caller.uid == 100 && caller.euid == 101 && caller.suid == 101);
    caller.gid = 200;
    caller.egid = caller.fsgid = 201;
    caller.sgid = 202;
    assert(syscall_process_control(LINUX_SYS_SETREGID, UINT32_MAX, 201, 0, 0) == 0);
    assert(caller.gid == 200 && caller.egid == 201 && caller.sgid == 201);
    caller.euid = 0;
    assert(syscall_process_control(LINUX_SYS_SETFSUID, UINT32_MAX, 0, 0, 0) == 101);
    assert(caller.fsuid == 101);
    assert(syscall_process_control(LINUX_SYS_SETFSGID, UINT32_MAX, 0, 0, 0) == 201);
    assert(caller.fsgid == 201);
    caller = (struct task){.uid = 100, .euid = 0, .suid = 0,
        .gid = 300, .egid = 301, .sgid = 302, .fsgid = 303,
        .cap_effective = 1u << CAP_SETUID, .cap_permitted = 1u << CAP_SETUID};
    assert(syscall_process_control(LINUX_SYS_SETUID, 400, 0, 0, 0) == 0);
    assert(caller.uid == 400 && caller.euid == 400 && caller.suid == 400 && caller.fsuid == 400);
    assert(caller.gid == 300 && caller.egid == 301 && caller.sgid == 302 && caller.fsgid == 303);
    assert(!caller.cap_effective && !caller.cap_permitted);
    assert(syscall_process_control(LINUX_SYS_SETUID, 0, 0, 0, 0) == -LINUX_EPERM);
    assert(syscall_process_control(LINUX_SYS_SETUID, UINT32_MAX, 0, 0, 0) == -LINUX_EINVAL);
    caller = (struct task){.uid = 0, .euid = 100, .suid = 200, .fsuid = 100};
    assert(syscall_process_control(LINUX_SYS_SETUID, 300, 0, 0, 0) == -LINUX_EPERM);
    assert(syscall_process_control(LINUX_SYS_SETUID, 200, 0, 0, 0) == 0);
    assert(caller.uid == 0 && caller.euid == 200 && caller.suid == 200);
    caller = (struct task){.uid = 100, .euid = 100, .suid = 100,
        .gid = 200, .egid = 201, .sgid = 202, .cap_effective = 1u << CAP_SETGID};
    assert(syscall_process_control(LINUX_SYS_SETGID, 400, 0, 0, 0) == 0);
    assert(caller.gid == 400 && caller.egid == 400 && caller.sgid == 400 && caller.fsgid == 400);
    caller.cap_effective = 0;
    caller.euid = 0;
    assert(syscall_process_control(LINUX_SYS_SETGID, 300, 0, 0, 0) == -LINUX_EPERM);
    caller = (struct task){.uid = 100, .euid = 100, .suid = 0, .fsuid = 101,
        .cap_permitted = 1u << CAP_KILL};
    assert(syscall_process_control(LINUX_SYS_SETRESUID, UINT32_MAX, UINT32_MAX, UINT32_MAX, 0) == 0);
    assert(caller.fsuid == 101);
    assert(syscall_process_control(LINUX_SYS_SETRESUID, UINT32_MAX, 0, UINT32_MAX, 0) == 0);
    assert(caller.cap_effective == (1u << CAP_KILL));
    assert(syscall_process_control(LINUX_SYS_SETRESUID, 100, 100, 100, 0) == 0);
    assert(!caller.cap_effective && !caller.cap_permitted);
    caller = (struct task){0};
    caller.pid = 13;
    caller.tgid = 12;
    struct __user_cap_header_struct header = {_LINUX_CAPABILITY_VERSION_3, 0};
    struct __user_cap_data_struct data[2] = {{0}};
    const uint32_t kill = 1u << CAP_KILL;
    caller.cap_permitted = caller.cap_effective = kill;
    assert(syscall_process_control(LINUX_SYS_CAPSET, (uintptr_t)&header,
        (uintptr_t)data, 0, 0) == 0);
    data[0].permitted = data[0].effective = kill;
    /* Root cannot restore capabilities removed from its permitted set. */
    assert(syscall_process_control(LINUX_SYS_CAPSET, (uintptr_t)&header,
        (uintptr_t)data, 0, 0) == -LINUX_EPERM);
    assert(!caller.cap_permitted && !caller.cap_effective);
    data[0].permitted = 0;
    assert(syscall_process_control(LINUX_SYS_CAPSET, (uintptr_t)&header,
        (uintptr_t)data, 0, 0) == -LINUX_EPERM);
    assert(!caller.cap_effective);
    data[0].effective = 0;
    readonly = (uintptr_t)data;
    header.pid = caller.pid;
    assert(syscall_process_control(LINUX_SYS_CAPSET, (uintptr_t)&header,
        (uintptr_t)data, 0, 0) == 0);
    readonly = 0;
    header.pid = caller.tgid;
    assert(syscall_process_control(LINUX_SYS_CAPSET, (uintptr_t)&header,
        (uintptr_t)data, 0, 0) == -LINUX_EPERM);
    header.version = 0;
    assert(syscall_process_control(LINUX_SYS_CAPGET, (uintptr_t)&header, 0, 0, 0) == 0);
    assert(header.version == _LINUX_CAPABILITY_VERSION_3);
    header.pid = 17;
    target.cap_effective = target.cap_permitted = kill;
    assert(syscall_process_control(LINUX_SYS_CAPGET, (uintptr_t)&header,
        (uintptr_t)data, 0, 0) == 0 && data[0].effective == kill);
    header.pid = -1;
    assert(syscall_process_control(LINUX_SYS_CAPGET, (uintptr_t)&header,
        (uintptr_t)data, 0, 0) == -LINUX_EINVAL);
    header.pid = 18;
    assert(syscall_process_control(LINUX_SYS_CAPGET, (uintptr_t)&header,
        (uintptr_t)data, 0, 0) == -LINUX_ESRCH);
    _Alignas(8) unsigned char unaligned_header[sizeof(header) + 1];
    _Alignas(8) unsigned char unaligned_data[sizeof(data) + 1];
    header.pid = 0;
    __builtin_memcpy(unaligned_header + 1, &header, sizeof(header));
    assert(syscall_process_control(LINUX_SYS_CAPGET, (uintptr_t)(unaligned_header + 1),
        (uintptr_t)(unaligned_data + 1), 0, 0) == 0);
    assert(syscall_process_control(LINUX_SYS_CAPSET, (uintptr_t)(unaligned_header + 1),
        (uintptr_t)(unaligned_data + 1), 0, 0) == 0);
    puts("PASS production capget/capset: root drop, subsets, read-only input, thread ID, version query, target lookup");
}
