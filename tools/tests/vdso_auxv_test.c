/* Check the initial ELF stack and the native/private entry register contracts. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <reliefnt/user_namespace.h>
#include "../../fs/fs_internal.h"
#include "../../kernel/exec/userland.c"

static unsigned char stack[16 * 4096] __attribute__((aligned(4096)));
static const uint64_t top = 0x2ffff000;
static struct reliefos_permissions image_permissions;
static uint64_t image_mount_flags;
static bool shared_fs;
static int metadata_error;
static unsigned allocations;

void *kernel_malloc(size_t size)
{
    void *memory = malloc(size);
    if (memory) ++allocations;
    return memory;
}

void kernel_free(void *memory)
{
    if (memory) { assert(allocations); --allocations; }
    free(memory);
}

/* Supply retained-inode metadata and external CLONE_FS ownership at the
 * credential preparer's boundary. The real namespace and exec logic run. */
int vfs_path_permissions(const struct vfs_path *path, struct reliefos_permissions *value, bool write)
{
    (void)path;
    (void)write;
    if (metadata_error) return metadata_error;
    *value = image_permissions;
    return 0;
}

uint64_t vfs_path_mount_flags(const struct vfs_path *path)
{
    (void)path;
    return image_mount_flags;
}

bool sched_task_fs_shared_outside_group(const struct task *task)
{
    (void)task;
    return shared_fs;
}

/** @brief Publish a real local root and eight UIDs/GIDs through proc controls.
 * @return Owned namespace mapping UIDs 0..7 to 1000..1007 and GIDs to 3000..3007.
 */
static struct user_namespace *mapped_namespace(void)
{
    struct task root = {.cap_effective = (UINT64_C(1) << (CAP_LAST_CAP + 1)) - 1};
    struct user_namespace *ns = NULL;
    struct user_namespace_file control;
    uint32_t written;
    assert(!user_namespace_create(&root, &ns));
    const char uid_map[] = "0 1000 8\n";
    const char gid_map[] = "0 3000 8\n";
    assert(!user_namespace_file_open(ns, &root, USER_NAMESPACE_UID_MAP, true, &control));
    assert(!user_namespace_file_write(&control, &root, 0, uid_map, sizeof(uid_map) - 1, &written));
    user_namespace_file_close(&control);
    assert(!user_namespace_file_open(ns, &root, USER_NAMESPACE_GID_MAP, true, &control));
    assert(!user_namespace_file_write(&control, &root, 0, gid_map, sizeof(gid_map) - 1, &written));
    user_namespace_file_close(&control);
    return ns;
}

/** @brief Check actual stack and saved auxv IDs against independently chosen IDs.
 * @param task Prepared image and arguments. @param ids Expected UID/EUID/GID/EGID.
 * @param secure Expected AT_SECURE independent of overflow output identities.
 */
static void expect_auxv_ids(struct task *task, const uint32_t ids[4], bool secure)
{
    assert(!prepare_user_exec_stack(task, task->path, 0x28000000));
    uint64_t *words = (void *)(stack + task->frame.rsp - (top - sizeof(stack)));
    const uint64_t *aux = words + 4;
    const struct task_address_space_state *mm = sched_task_mm(task);
    assert(mm->saved_auxv_bytes == 34 * sizeof(uint64_t));
    assert(!memcmp(aux, mm->saved_auxv, mm->saved_auxv_bytes));
    unsigned seen = 0;
    for (; aux[0]; aux += 2) {
        if (aux[0] >= 11 && aux[0] <= 14) {
            assert(aux[1] == ids[aux[0] - 11]);
            ++seen;
        }
        if (aux[0] == 23) assert(aux[1] == secure);
    }
    assert(seen == 4);
}

/** @brief Detect global-root assumptions and unmapped set-ID file ownership.
 * @param ns Borrowed real namespace with nonidentity maps.
 */
static void test_exec_credentials(struct user_namespace *ns)
{
    struct task *old = calloc(1, sizeof(*old));
    struct task *next = calloc(1, sizeof(*next));
    assert(old && next);
    struct storage_inode_ref image_inode = {0};
    const uint64_t bset = (1ULL << CAP_SETUID) | (1ULL << CAP_SYS_BOOT);
    const uint64_t inheritable = 1ULL << CAP_NET_BIND_SERVICE;
    *old = (struct task){.user_ns = ns, .uid = 1000, .euid = 1000, .suid = 1000,
        .fsuid = 1000, .gid = 3001, .egid = 3001, .sgid = 3001, .fsgid = 3001,
        .cap_bset = bset, .cap_inheritable = inheritable,
        .securebits = SECBIT_KEEP_CAPS, .pdeath_signal = 15};
    sched_task_mm(old)->executable_inode = &image_inode;
    image_permissions = (struct reliefos_permissions){0755, 1001, 3001};
    *next = *old;
    assert(!userland_prepare_exec_credentials(next, old));
    assert(next->cap_permitted == (bset | inheritable));
    assert(next->cap_effective == next->cap_permitted && !next->secure_exec);
    assert(next->pdeath_signal == 15 && !(next->securebits & SECBIT_KEEP_CAPS));

    old->securebits = SECBIT_NOROOT;
    *next = *old;
    assert(!userland_prepare_exec_credentials(next, old));
    assert(!next->cap_permitted && !next->cap_effective);
    old->securebits = 0;

    old->uid = old->euid = old->suid = old->fsuid = 1001;
    image_permissions = (struct reliefos_permissions){06755, 1000, 3002};
    *next = *old;
    assert(!userland_prepare_exec_credentials(next, old));
    assert(next->uid == 1001 && next->euid == 1000 && next->suid == 1000 && next->fsuid == 1000);
    assert(next->gid == 3001 && next->egid == 3002 && next->sgid == 3002 && next->fsgid == 3002);
    assert(next->cap_permitted == (bset | inheritable) && next->cap_effective == next->cap_permitted);
    assert(next->secure_exec && !next->pdeath_signal && sched_task_mm(next)->nondumpable);

    /* Both file ownership IDs must be mapped even when just one set-ID bit is used. */
    const struct reliefos_permissions unmapped[] = {
        {04755, 1000, 9999}, {02755, 9999, 3002}, {06755, 0, 0},
    };
    for (unsigned i = 0; i < sizeof(unmapped) / sizeof(unmapped[0]); ++i) {
        image_permissions = unmapped[i];
        *next = *old;
        assert(!userland_prepare_exec_credentials(next, old));
        assert(next->euid == 1001 && next->egid == 3001);
        assert(!next->cap_permitted && !next->cap_effective && !next->secure_exec);
    }

    image_permissions = (struct reliefos_permissions){06755, 1000, 3002};
    old->no_new_privs = true;
    *next = *old;
    assert(!userland_prepare_exec_credentials(next, old));
    assert(next->euid == 1001 && next->egid == 3001 && !next->cap_permitted);
    old->no_new_privs = false;
    image_mount_flags = MS_NOSUID;
    *next = *old;
    assert(!userland_prepare_exec_credentials(next, old));
    assert(next->euid == 1001 && next->egid == 3001 && !next->cap_permitted);
    image_mount_flags = 0;
    shared_fs = true;
    *next = *old;
    assert(!userland_prepare_exec_credentials(next, old));
    assert(next->euid == 1001 && next->egid == 3001 && !next->cap_permitted);
    shared_fs = false;

    image_permissions = (struct reliefos_permissions){02644, 1000, 3002};
    old->cap_ambient = old->cap_permitted = old->cap_effective = 1ULL << CAP_KILL;
    *next = *old;
    assert(!userland_prepare_exec_credentials(next, old));
    assert(next->egid == 3001 && next->cap_ambient == (1ULL << CAP_KILL));
    assert(next->cap_permitted == next->cap_ambient && next->cap_effective == next->cap_ambient);
    assert(!next->secure_exec);

    old->uid = old->euid = old->suid = old->fsuid = 0;
    old->cap_ambient = 0;
    image_permissions.mode = 0755;
    *next = *old;
    assert(!userland_prepare_exec_credentials(next, old));
    assert(!next->cap_permitted && !next->cap_effective && !next->secure_exec);

    /* The initial namespace keeps its ordinary UID-zero behavior. */
    old->user_ns = NULL;
    *next = *old;
    assert(!userland_prepare_exec_credentials(next, old));
    assert(next->cap_permitted == (bset | inheritable) && next->cap_effective == next->cap_permitted);
    metadata_error = -LINUX_EIO;
    *next = *old;
    assert(userland_prepare_exec_credentials(next, old) == -LINUX_EIO);
    assert(next->euid == old->euid && next->cap_permitted == old->cap_permitted);
    metadata_error = 0;
    free(next);
    free(old);
    puts("PASS namespace exec credentials: local root, set-ID mapping, restrictions and ambient capabilities");
}
uint64_t address_space_user_page_phys(const struct address_space *as, uint64_t address)
{
    (void)as;
    if (address < top - sizeof(stack) || address >= top) return 0;
    return (uint64_t)(uintptr_t)(stack + ((address - (top - sizeof(stack))) & ~4095ULL));
}
void *mm_phys_to_virt(uint64_t physical) { return (void *)(uintptr_t)physical; }

int syscall_mm_prepare_exec_stack(struct task *task, uint64_t low)
{
    return low >= task->stack_top - sizeof(stack) ? 0 : -7;
}

int main(void)
{
    struct task *task = calloc(1, sizeof(*task));
    assert(task);
    task->stack_top = top;
    task->stack_low = top - sizeof(stack);
    task->limits.stack.rlim_cur = 8u * 1024u * 1024u;
    char data[] = "probe";
    char *argv[] = {data, NULL}, *envp[] = {NULL};
    task->exec_data = data; task->exec_argv = argv; task->exec_envp = envp;
    strcpy(task->path, "/probe");
    task->exec_argc = 1;
    strcpy(task->exec_data, "probe");
    task->exec_argv[0] = task->exec_data;
    task->exec_data_len = 6;
    task->dynamic_launch.main_entry = 0x400100;
    task->dynamic_launch.main_phdr = 0x400040;
    task->exec_phnum = 3;
    for (unsigned i = 0; i < 16; ++i) task->dynamic_launch.random[i] = (unsigned char)(i + 1);
    const uint64_t vdso = 0x28000000;
    task->frame.rdx = UINT64_C(0xdeadbeef);
    assert(prepare_user_exec_stack(task, task->path, vdso) == 0);
    assert(!(task->frame.rsp & 15));
    /* glibc _start interprets %rdx as a destructor, not an environment pointer. */
    assert(task->frame.rdx == 0 && task->frame.r8 == 0);
    uint64_t *words = (void *)(stack + (task->frame.rsp - (top - sizeof(stack))));
    assert(words[0] == 1 && words[1] && words[2] == 0 && words[3] == 0);
    uint64_t *aux = words + 4;
    unsigned count = 0, seen_vdso = 0, seen_random = 0;
    for (; aux[0]; aux += 2, ++count) {
        assert(count < 17);
        if (aux[0] == 33) { assert(aux[1] == vdso); ++seen_vdso; }
        if (aux[0] == 25) {
            const unsigned char *random = stack + (aux[1] - (top - sizeof(stack)));
            for (unsigned i = 0; i < 16; ++i) assert(random[i] == i + 1);
            ++seen_random;
        }
    }
    assert(count == 16 && aux[1] == 0 && seen_vdso == 1 && seen_random == 1);

    task->dynamic_launch.abi_major = RELIEFOS_ELF_ABI_MAJOR;
    assert(prepare_user_exec_stack(task, task->path, vdso) == 0);
    assert(task->frame.rdi == 1 && task->frame.rsi == task->frame.rsp + 8);
    assert(task->frame.rdx == task->frame.rsp + 24);
    assert(task->frame.r8 > task->frame.rdx && task->frame.r8 < top);
    struct reliefos_dynamic_launch launch;
    memcpy(&launch, stack + (task->frame.r8 - (top - sizeof(stack))), sizeof(launch));
    assert(launch.abi_major == RELIEFOS_ELF_ABI_MAJOR && launch.main_entry == 0x400100);

    task->uid = 1234; task->euid = 1235; task->gid = 2345; task->egid = 2346;
    expect_auxv_ids(task, (const uint32_t[]){1234, 1235, 2345, 2346}, true);
    struct user_namespace *ns = mapped_namespace();
    task->user_ns = ns;
    task->uid = 1001; task->euid = 1002; task->gid = 3003; task->egid = 3004;
    expect_auxv_ids(task, (const uint32_t[]){1, 2, 3, 4}, true);
    task->uid = 9998; task->euid = 9999; task->gid = 9998; task->egid = 9999;
    expect_auxv_ids(task, (const uint32_t[]){65534, 65534, 65534, 65534}, true);
    task->uid = task->euid = 1000; task->gid = task->egid = 3000;
    expect_auxv_ids(task, (const uint32_t[]){0, 0, 0, 0}, false);
    task->secure_exec = true;
    expect_auxv_ids(task, (const uint32_t[]){0, 0, 0, 0}, true);
    test_exec_credentials(ns);
    user_namespace_put(ns);
    task->user_ns = NULL;
    assert(!allocations);
    free(task);
    puts("PASS ELF entry: vDSO auxv, SysV stack, null native destructor and private launch ABI");
    return 0;
}
