/* SPDX-License-Identifier: Apache-2.0 */
#define main proc_directory_fixture_main
#include "procfs_directories_test.c"
#undef main
#include "../../kernel/syscall/internal.h"
#include <reliefnt/pid_namespace.h>

static char output[32768], sliced[32768];

static void initial_pid_namespace_inode(void)
{
    const uint64_t initial_inode = UINT64_C(0xeffffffc);
    const char *const aliases[] = {"self/ns/pid", "self/ns/pid_for_children"};
    struct vfs_mount *mount = NULL;
    struct vfs_namespace ns = {0};
    struct vfs_path root = {0}, path = {0};
    struct linux_stat_abi st;
    char label[64];
    const char initial_label[] = "pid:[4026531836]";
    unsigned before = proc_allocations;

    assert(!proc_create_vfs_mount(&mount));
    assert(!vfs_namespace_init(&ns, mount));
    vfs_mount_put(mount);
    assert(!vfs_namespace_root(&ns, &root));
    for (size_t i = 0; i < sizeof(aliases) / sizeof(aliases[0]); ++i) {
        assert(!vfs_path_lookup(&ns, &root, &root, aliases[i], 0, &path));
        size_t length;
        assert(!vfs_path_readlink(&path, label, sizeof(label), &length));
        assert(length == sizeof(initial_label) - 1 && !memcmp(label, initial_label, length));
        vfs_path_put(&path);
        assert(!vfs_path_lookup(&ns, &root, &root, aliases[i], VFS_LOOKUP_FOLLOW, &path));
        assert(!vfs_path_stat(&path, &st) && st.st_ino == initial_inode);
        vfs_path_put(&path);
    }
    vfs_path_put(&root);
    assert(!vfs_namespace_destroy(&ns));
    sched_task_identity_detach(&current);
    assert(proc_allocations == before);
}

static void mounted_pid_namespace(void)
{
    struct pid_namespace *pid_ns = NULL;
    assert(!pid_namespace_create(NULL, NULL, &pid_ns));
    current.pid_ns = pid_ns;
    current.pid_ns_for_children = pid_ns;
    current.pid_map_count = 1;
    current.pid_numbers[0] = (struct task_pid_number){
        .namespace = pid_ns, .tid = 1, .tgid = 1};
    extra_tasks[0] = (struct task){.pid = 100, .tgid = 100, .name = "nested",
        .pid_map_count = 1,
        .pid_numbers = {{.namespace = pid_ns, .tid = 2, .tgid = 2}}};
    visible_tasks = 2;

    struct vfs_mount *mount = NULL;
    struct vfs_namespace ns = {0};
    struct vfs_path root = {0}, path = {0};
    struct vfs_open_file *file = NULL;
    assert(!proc_create_vfs_mount(&mount));
    assert(!vfs_namespace_init(&ns, mount));
    vfs_mount_put(mount);
    current.pid_ns = NULL;
    assert(!vfs_namespace_root(&ns, &root));
    assert(!vfs_path_lookup(&ns, &root, &root, "1/ns/pid_for_children", VFS_LOOKUP_FOLLOW, &path));
    struct linux_stat_abi st;
    assert(!vfs_path_stat(&path, &st) && st.st_ino != UINT64_C(0xeffffffc));
    vfs_path_put(&path);
    assert(!vfs_path_lookup(&ns, &root, &root, "2/status", 0, &path));
    assert(!vfs_file_open(&path, 0, &file));
    uint32_t bytes = 0;
    assert(!vfs_file_read(file, 0, output, sizeof(output) - 1, &bytes));
    output[bytes] = 0;
    assert(strstr(output, "Pid:\t2\n") && strstr(output, "NSpid:\t2\n"));
    vfs_file_close(file);
    vfs_path_put(&path);
    assert(vfs_path_lookup(&ns, &root, &root, "100/status", 0, &path) == -ENOENT);
    vfs_path_put(&root);
    assert(!vfs_namespace_destroy(&ns));

    current.pid_ns = NULL;
    current.pid_ns_for_children = NULL;
    current.pid_map_count = 0;
    current.pid_numbers[0] = (struct task_pid_number){0};
    sched_task_identity_detach(&extra_tasks[0]);
    extra_tasks[0] = (struct task){0};
    visible_tasks = 1;
    assert(pid_ns->references == 1);
    pid_namespace_put(pid_ns);
}

/** @brief A rewound CPU statistics descriptor refreshes while fragments stay stable. */
static void refresh_statistics(void)
{
    void *view = NULL;
    uint32_t got = 0, tail = 0;
    assert(!proc_file_open("/proc/stat", 0, &view) && view);
    assert(!proc_file_read(view, 0, output, 5, &got) && got == 5);
    fixture_cpu_user = 75;
    assert(!proc_file_read(view, got, output + got, sizeof(output) - got - 1, &tail));
    output[got + tail] = 0;
    assert(strstr(output, "cpu 10 0 0 20 "));
    assert(!proc_file_read(view, 0, NULL, 0, &got) && !got);
    assert(!proc_file_read(view, 0, output, sizeof(output) - 1, &got));
    output[got] = 0;
    assert(strstr(output, "cpu 75 0 0 20 "));
    fixture_cpu_user = 90;
    proc_allocation_budget = 0;
    assert(proc_file_read(view, 0, output, sizeof(output) - 1, &got) == -ENOMEM && !got);
    proc_allocation_budget = -1;
    assert(!proc_file_read(view, 1, output, sizeof(output) - 1, &got));
    output[got] = 0;
    assert(strstr(output, "pu 75 0 0 20 "));
    assert(!proc_file_read(view, 0, output, sizeof(output) - 1, &got));
    output[got] = 0;
    assert(strstr(output, "cpu 90 0 0 20 "));
    proc_file_close(view);
    fixture_cpu_user = 10;
}

/** @brief Refresh network counters within the descriptor's retained namespace. */
static void refresh_network_statistics(void)
{
    unsigned before = proc_allocations;
    struct net_namespace *scope = NULL;
    assert(!current.net_ns && !net_namespace_create(NULL, &scope));
    current.net_ns = scope;
    void *view = NULL;
    uint32_t got = 0;
    assert(!proc_file_open("/proc/net/dev", 0, &view) && view);
    assert(scope->references == 2);
    current.net_ns = NULL;
    net_namespace_put(scope);
    char expected[128];
    snprintf(expected, sizeof(expected), "fixture network snapshot %llu 0\n",
             (unsigned long long)scope->nsfs_inode);
    assert(!proc_file_read(view, 0, output, sizeof(output) - 1, &got));
    output[got] = 0;
    assert(!strcmp(output, expected));
    fixture_net_generation = 42;
    snprintf(expected, sizeof(expected), "fixture network snapshot %llu 42\n",
             (unsigned long long)scope->nsfs_inode);
    assert(!proc_file_read(view, 0, output, sizeof(output) - 1, &got));
    output[got] = 0;
    assert(!strcmp(output, expected));
    proc_file_close(view);
    fixture_net_generation = 0;
    assert(proc_allocations == before);
}

static size_t read_all(const char *path)
{
    uint32_t n = 0;
    assert(!proc_read(path, 0, output, sizeof(output) - 1, &n));
    output[n] = 0;
    return n;
}

/** @brief Check status IDs against the viewer namespace and captured open bytes. */
static void namespace_status(void)
{
    unsigned before = proc_allocations;
    struct task creator = {.cap_effective = UINT64_MAX};
    struct user_namespace *user_ns;
    struct user_namespace_file map;
    uint32_t written;
    const char uid_map[] = "0 1000 8\n", gid_map[] = "40 100 8\n";
    assert(!current.user_ns);
    assert(!user_namespace_create(&creator, &user_ns));
    assert(!user_namespace_file_open(user_ns, &creator, USER_NAMESPACE_UID_MAP, true, &map));
    assert(!user_namespace_file_write(&map, &creator, 0, uid_map, sizeof(uid_map) - 1, &written));
    user_namespace_file_close(&map);
    assert(!user_namespace_file_open(user_ns, &creator, USER_NAMESPACE_GID_MAP, true, &map));
    assert(!user_namespace_file_write(&map, &creator, 0, gid_map, sizeof(gid_map) - 1, &written));
    user_namespace_file_close(&map);

    struct task *target = &extra_tasks[0];
    *target = (struct task){.pid = 100, .name = "namespace-status",
        .uid = 1000, .euid = 1001, .suid = 1002, .fsuid = 9000,
        .gid = 100, .egid = 101, .sgid = 102, .fsgid = 900};
    const uint32_t groups[] = {100, 103, 900};
    assert(!task_groups_set(target, groups, 3));
    visible_tasks = 2;
    current.user_ns = user_ns;
    read_all("/proc/100/status");
    assert(strstr(output, "Uid:\t0\t1\t2\t65534\n"));
    assert(strstr(output, "Gid:\t40\t41\t42\t65534\n"));
    assert(strstr(output, "Groups:\t40 43 65534 \n"));
    assert(!strstr(output, "\nReliefOSRole:"));
    assert(!strstr(output, "\nReliefOSFlags:"));
    read_all("/proc/100/task/100/status");
    assert(strstr(output, "Uid:\t0\t1\t2\t65534\n"));

    struct vfs_mount *mount = NULL;
    struct vfs_namespace ns = {0};
    struct vfs_path root = {0}, path = {0};
    struct vfs_open_file *file = NULL;
    assert(!proc_create_vfs_mount(&mount));
    assert(!vfs_namespace_init(&ns, mount));
    vfs_mount_put(mount);
    assert(!vfs_namespace_root(&ns, &root));
    assert(!vfs_path_lookup(&ns, &root, &root, "100/status", 0, &path));
    assert(!vfs_file_open(&path, 0, &file));
    current.user_ns = NULL;
    user_namespace_put(user_ns);
    uint32_t got;
    assert(!vfs_file_read(file, 0, sliced, sizeof(sliced) - 1, &got));
    sliced[got] = 0;
    assert(strstr(sliced, "Uid:\t0\t1\t2\t65534\n"));
    assert(strstr(sliced, "Gid:\t40\t41\t42\t65534\n"));
    assert(strstr(sliced, "Groups:\t40 43 65534 \n"));
    read_all("/proc/100/status");
    assert(strstr(output, "Uid:\t1000\t1001\t1002\t9000\n"));
    assert(strstr(output, "Gid:\t100\t101\t102\t900\n"));
    assert(strstr(output, "Groups:\t100 103 900 \n"));
    assert(target->uid == 1000 && target->fsuid == 9000);
    assert(target->gid == 100 && target->fsgid == 900 && target->groups->ids[0] == 100);
    vfs_file_close(file);
    vfs_path_put(&path);
    vfs_path_put(&root);
    assert(!vfs_namespace_destroy(&ns));
    sched_task_identity_detach(target);
    task_groups_release(target);
    visible_tasks = 1;
    assert(proc_allocations == before);
}

static void thread_paths(void)
{
    extra_tasks[0] = (struct task){.pid = 100, .tgid = 42, .name = "worker", .cpu_ticks = 77};
    extra_tasks[1] = (struct task){.pid = 200, .name = "outsider"};
    visible_tasks = 3;
    struct storage_node node;
    assert(!proc_lookup("/proc/42/task/100/status", &node));
    assert(!proc_lookup("/proc/100/status", &node));
    assert(proc_lookup("/proc/42/task/200/status", &node) == -ENOENT);
    assert(proc_lookup("/proc/42/task/100/task", &node) == -ENOENT);
    assert(proc_lookup("/proc/42/task/100/task/100/status", &node) == -ENOENT);
    assert(proc_lookup("/proc/100/task", &node) == -ENOENT);
    assert(proc_lookup("/proc/thread-self/task", &node) == -ENOENT);
    assert(proc_lookup("/proc/42/task/0100/status", &node) == -ENOENT);
    assert(proc_lookup("/proc/42/task/4294967296/status", &node) == -ENOENT);
    uint64_t offset = 0;
    struct reliefos_dir_entry entry;
    assert(proc_readdir("/proc/42/task", &offset, &entry) == 1 && !strcmp(entry.name, "42"));
    assert(proc_readdir("/proc/42/task", &offset, &entry) == 1 && !strcmp(entry.name, "100"));
    assert(proc_readdir("/proc/42/task", &offset, &entry) == 0);
    read_all("/proc/42/task/100/stat");
    assert(strstr(output, "100 (worker) R "));
    char target[64] = {0};
    assert(proc_readlink("/proc/thread-self", target, sizeof(target)) == 10);
    assert(!memcmp(target, "42/task/42", 10));
    visible_tasks = 1;
}

static void thread_directory_links(void)
{
    struct vfs_mount *mount = NULL;
    struct vfs_namespace ns = {0};
    struct vfs_path root = {0}, task_dir = {0};
    struct linux_stat_abi st;
    assert(!proc_create_vfs_mount(&mount));
    assert(!vfs_namespace_init(&ns, mount));
    vfs_mount_put(mount);
    assert(!vfs_namespace_root(&ns, &root));
    assert(!vfs_path_lookup(&ns, &root, &root, "self/task", 0, &task_dir));
    assert(!vfs_path_stat(&task_dir, &st) && st.st_nlink == 3);
    extra_tasks[0] = (struct task){.pid = 100, .tgid = 42};
    extra_tasks[1] = (struct task){.pid = 200};
    visible_tasks = 3;
    assert(!vfs_path_stat(&task_dir, &st) && st.st_nlink == 4);
    visible_tasks = 1;
    assert(!vfs_path_stat(&task_dir, &st) && st.st_nlink == 3);
    vfs_path_put(&task_dir);
    vfs_path_put(&root);
    vfs_namespace_destroy(&ns);
}

static void io_views(void)
{
    current.proc_read_chars = 10;
    current.proc_read_calls = 2;
    extra_tasks[0] =
        (struct task){.pid = 100, .tgid = 42, .proc_read_chars = 7, .proc_read_calls = 1};
    extra_tasks[1] = (struct task){.pid = 200, .proc_read_chars = 999};
    visible_tasks = 3;
    read_all("/proc/self/io");
    assert(strstr(output, "rchar: 17\n") && strstr(output, "syscr: 3\n"));
    read_all("/proc/42/task/42/io");
    assert(strstr(output, "rchar: 10\n"));
    read_all("/proc/thread-self/io");
    assert(strstr(output, "rchar: 10\n"));
    read_all("/proc/100/io");
    assert(strstr(output, "rchar: 7\n") && strstr(output, "syscr: 1\n"));
    visible_tasks = 1;
    current.proc_read_chars = current.proc_read_calls = 0;
}

/** @brief Report the MM-owned stack alongside explicit VMAs and count its PTEs. */
static void memory_views(void)
{
    struct task_address_space_state *mm = sched_task_mm(&current);
    mm->as.user_page_count = 3;
    mm->initial_stack_low = current.stack_low = 0x409000;
    mm->initial_stack_top = current.stack_top = 0x40a000;
    mm->initial_stack_pointer = 0x409fb0;
    mm->vmas[1] = (struct task_vma){.used = 1,
                                    .start = 0x400000,
                                    .end = 0x402000,
                                    .prot = 5,
                                    .flags = TASK_VMA_FLAG_FILE | TASK_VMA_FLAG_PRIVATE};
    mm->vmas[2] = (struct task_vma){.used = 1,
                                    .start = 0x402000,
                                    .end = 0x404000,
                                    .prot = 3,
                                    .flags = TASK_VMA_FLAG_ANON | TASK_VMA_FLAG_PRIVATE};
    mm->vmas[1].file_offset = 0x123456789ULL;
    extra_tasks[0] = (struct task){.pid = 100, .tgid = 42, .name = "same-mm", .shared_mm = mm,
                                   .stack_low = 0x402000, .stack_top = 0x404000};
    extra_tasks[1] = (struct task){.pid = 200, .name = "fork"};
    sched_task_as(&extra_tasks[1])->user_page_count = 1;
    visible_tasks = 3;
    fixture_ptes[0] = (struct fixture_pte){&mm->as, 0x400000, 0x1000, 0x20};
    fixture_ptes[1] = (struct fixture_pte){&mm->as, 0x402000, 0x2000, 0x60};
    fixture_ptes[2] = (struct fixture_pte){&mm->as, 0x409000, 0x3000, 0x60};
    fixture_ptes[3] = (struct fixture_pte){sched_task_as(&extra_tasks[1]), 0x402000, 0x2000, 0x60};
    fixture_pte_count = 4;
    fixture_cached_phys = 0x1000;
    read_all("/proc/self/maps");
    const char *text = strstr(output, "00400000-00402000 r-xp 123456789 00:00 0 \n");
    const char *data = strstr(output, "00402000-00404000 rw-p 00000000 00:00 0 \n");
    const char *stack = strstr(output, "00409000-0040a000 rw-p");
    assert(text && data && stack && data > text && stack > data);
    assert(strstr(stack, "[stack]\n") == stack + 73);
    strcpy(sliced, output);
    read_all("/proc/self/task/100/maps");
    assert(!strcmp(output, sliced));
    read_all("/proc/self/smaps");
    assert(strstr(output, "[stack]\nSize: 4 kB\n"));
    read_all("/proc/self/statm");
    assert(!strcmp(output, "5 3 2 2 0 3 0\n"));
    read_all("/proc/self/smaps_rollup");
    assert(strstr(output, "00400000-0040a000 ---p") == output);
    assert(strstr(output, "[rollup]\n") == output + 73);
    assert(strstr(output, "Rss: 12 kB\n") && strstr(output, "Pss: 10 kB\n"));
    assert(strstr(output, "Shared_Dirty: 4 kB\n") && strstr(output, "Private_Dirty: 4 kB\n"));
    assert(strstr(output, "Anonymous: 8 kB\n") && strstr(output, "Referenced: 12 kB\n"));
    read_all("/proc/self/status");
    assert(strstr(output, "VmData:\t8 kB\n") && strstr(output, "VmStk:\t4 kB\n"));
    assert(strstr(output, "Threads:\t2\n"));
    mm->as.user_page_count = 0;
    sched_task_as(&extra_tasks[1])->user_page_count = 0;
    fixture_pte_count = 0;
    visible_tasks = 1;
    fixture_cached_phys = 0;
    memset(mm->vmas, 0, sizeof(mm->vmas));
    mm->initial_stack_low = mm->initial_stack_top = mm->initial_stack_pointer = 0;
    current.stack_low = current.stack_top = 0;
}

/** @brief Preserve explicit slices and label only the mapped entry-SP range. */
static void split_stack_views(void)
{
    struct task_address_space_state *mm = sched_task_mm(&current);
    mm->initial_stack_low = 0x410000;
    mm->initial_stack_top = 0x414000;
    mm->initial_stack_pointer = 0x412fb0;
    mm->vmas[0] = (struct task_vma){.used = 1, .start = 0x411000, .end = 0x412000,
        .prot = TASK_VMA_PROT_READ,
        .flags = TASK_VMA_FLAG_PRIVATE | TASK_VMA_FLAG_ANON | TASK_VMA_FLAG_LOCKED};
    mm->vmas[1] = (struct task_vma){.used = 1, .start = 0x414000, .end = 0x415000,
        .prot = TASK_VMA_PROT_READ | TASK_VMA_PROT_WRITE,
        .flags = TASK_VMA_FLAG_PRIVATE | TASK_VMA_FLAG_ANON};

    read_all("/proc/self/maps");
    const char *left = strstr(output, "00410000-00411000 rw-p");
    const char *overlay = strstr(output, "00411000-00412000 r--p");
    const char *right = strstr(output, "00412000-00414000 rw-p");
    const char *after = strstr(output, "00414000-00415000 rw-p");
    assert(left == output && overlay && right && after && left < overlay &&
           overlay < right && right < after);
    const char *label = strstr(output, "[stack]\n");
    assert(label == right + 73 && !strstr(label + 1, "[stack]\n"));
    read_all("/proc/self/smaps");
    assert(strstr(output, "VmFlags: rd wr gd\n") && strstr(output, "VmFlags: rd lo\n"));
    read_all("/proc/self/status");
    assert(strstr(output, "VmSize:\t20 kB\n") && strstr(output, "VmStk:\t16 kB\n") &&
           strstr(output, "VmData:\t4 kB\n") && strstr(output, "VmLck:\t4 kB\n"));
    read_all("/proc/self/statm");
    assert(!strcmp(output, "5 3 0 0 0 5 0\n"));

    memset(mm->vmas, 0, sizeof(mm->vmas));
    mm->initial_stack_low = mm->initial_stack_top = mm->initial_stack_pointer = 0;
}

static void inconsistent_page_counts(void)
{
    /* More unique PTEs than the size metadata predicts must fail boundedly. */
    struct address_space *as = sched_task_as(&current);
    as->user_page_count = 0;
    fixture_pte_count = 17;
    for (unsigned i = 0; i < 17; ++i)
        fixture_ptes[i] = (struct fixture_pte){as, 0x400000 + i * 4096, (i + 1) * 4096, 0};
    unsigned before = proc_allocations;
    uint32_t n = 99;
    assert(proc_read("/proc/self/smaps", 0, output, sizeof(output), &n) == -ENOMEM && !n);
    assert(proc_allocations == before);
    fixture_pte_count = 0;
}

static void access_and_binary(void)
{
    const char *leaves[] = {"maps", "smaps", "smaps_rollup", "auxv", "io", "fdinfo/3"};
    expose_foreign = true;
    foreign.uid = foreign.euid = foreign.suid = 2000;
    foreign.gid = foreign.egid = foreign.sgid = 2000;
    foreign.files[0] = (struct task_file){.used = 1};
    for (unsigned i = 0; i < sizeof(leaves) / sizeof(*leaves); ++i) {
        char name[80];
        snprintf(name, sizeof(name), "/proc/43/%s", leaves[i]);
        uint32_t n = 99;
        assert(proc_read(name, 0, output, sizeof(output), &n) == -EACCES && !n);
        void *view = NULL;
        assert(proc_file_open(name, 0, &view) == -EACCES && !view);
    }
    current.cap_effective = 1ULL << CAP_SYS_PTRACE;
    assert(read_all("/proc/43/maps") == 0);
    current.cap_effective = 0;
    foreign.uid = foreign.euid = foreign.suid = current.fsuid;
    foreign.gid = foreign.egid = foreign.sgid = current.fsgid;
    sched_task_mm(&foreign)->nondumpable = true;
    uint32_t n = 99;
    assert(proc_read("/proc/43/auxv", 0, output, sizeof(output), &n) == -EACCES && !n);
    sched_task_mm(&foreign)->nondumpable = false;
    expose_foreign = false;
    struct task_address_space_state *mm = sched_task_mm(&current);
    uint64_t auxv[] = {6, 4096, 11, 1000, 0, 0};
    memcpy(mm->saved_auxv, auxv, sizeof(auxv));
    mm->saved_auxv_bytes = sizeof(auxv);
    assert(read_all("/proc/self/auxv") == sizeof(auxv) && !memcmp(output, auxv, sizeof(auxv)));
    for (unsigned i = 0; i < sizeof(auxv); ++i) {
        assert(!proc_read("/proc/self/auxv", i, sliced + i, 1, &n) && n == 1);
    }
    assert(!memcmp(auxv, sliced, sizeof(auxv)));
    assert(!proc_read("/proc/self/auxv", sizeof(auxv), sliced, 1, &n) && !n);
}

static void fd_details(void)
{
    struct task_file *f = &current.files[0];
    *f = (struct task_file){.used = 1,
                            .flags = LINUX_O_RDWR | LINUX_O_APPEND | TASK_FILE_FLAG_EVENTFD,
                            .fd_flags = 1,
                            .offset = 123,
                            .aux = 7,
                            .aux2 = 1};
    read_all("/proc/self/fdinfo/3");
    assert(strstr(output, "pos:\t123\n") && strstr(output, "flags:\t02002002\n"));
    assert(strstr(output, "eventfd-count: 0000000000000007\n") &&
           strstr(output, "eventfd-semaphore: 1\n"));
    struct task_file *alias = &current.files[1];
    *alias = (struct task_file){.used = 1, .description = f};
    read_all("/proc/self/fdinfo/4");
    assert(strstr(output, "pos:\t123\n") && strstr(output, "flags:\t02002\n"));
    struct task_timerfd timer = {
        .clockid = 1, .deadline_clock = 1, .expiry_ns = 99900000000ULL,
        .interval_ns = 100000000, .expirations = 2};
    f->flags = TASK_FILE_FLAG_TIMERFD;
    f->aux = (uintptr_t)&timer;
    read_all("/proc/self/fdinfo/3");
    assert(strstr(output, "ticks: 3\n") && strstr(output, "it_value: (0, 0)\n"));
    assert(timer.expirations == 2 && timer.expiry_ns == 99900000000ULL);
    f->socket_ino = (1ULL << 60) | 123;
    f->flags = TASK_FILE_FLAG_SOCKET;
    f->aux = 123;
    read_all("/proc/self/fdinfo/3");
    assert(strstr(output, "ino:\t1152921504606847099\n"));
    char link[64] = {0};
    int bytes = proc_readlink("/proc/self/fd/3", link, sizeof(link));
    assert(bytes == 28 && !memcmp(link, "socket:[1152921504606847099]", 28));
    *f = (struct task_file){0};
    *alias = (struct task_file){0};
    uint64_t offset = 0;
    struct reliefos_dir_entry entry;
    assert(!proc_readdir("/proc/self/fdinfo", &offset, &entry));
}

static void long_snapshots(void)
{
    struct task_address_space_state *mm = sched_task_mm(&current);
    for (unsigned i = 0; i < 100; ++i)
        mm->vmas[i] = (struct task_vma){.used = 1,
                                        .start = 0x100000ULL + i * 8192,
                                        .end = 0x101000ULL + i * 8192,
                                        .prot = 3,
                                        .flags = TASK_VMA_FLAG_ANON};
    size_t expected = read_all("/proc/self/smaps");
    assert(expected > 4096);
    void *view = NULL;
    assert(!proc_file_open("/proc/self/smaps", 0, &view) && view);
    memset(mm->vmas, 0, sizeof(mm->vmas));
    size_t total = 0;
    uint32_t n;
    do {
        assert(!proc_file_read(view, total, sliced + total, 7, &n));
        total += n;
    } while (n);
    assert(total == expected && !memcmp(sliced, output, total));
    assert(!proc_file_read(view, 0, sliced, 31, &n) && n == 31 && !memcmp(sliced, output, n));
    assert(!proc_file_read(view, UINT64_MAX, sliced, 1, &n) && !n);
    proc_file_close(view);
    unsigned before = proc_allocations;
    for (int budget = 0; budget < 4; ++budget) {
        view = NULL;
        proc_allocation_budget = budget;
        int rc = proc_file_open("/proc/self/status", 0, &view);
        proc_allocation_budget = -1;
        if (rc)
            assert(rc == -ENOMEM && !view);
        else
            proc_file_close(view);
        assert(proc_allocations == before);
    }
    /* Exercise the real mounted provider's open callback and independent view. */
    struct vfs_mount *mount = NULL;
    assert(!proc_create_vfs_mount(&mount));
    struct vfs_namespace ns = {0};
    assert(!vfs_namespace_init(&ns, mount));
    vfs_mount_put(mount);
    struct vfs_path root = {0}, path = {0};
    assert(!vfs_namespace_root(&ns, &root));
    assert(!vfs_path_lookup(&ns, &root, &root, "42/status", 0, &path));
    struct vfs_open_file *file = NULL;
    assert(!vfs_file_open(&path, 0, &file));
    vfs_path_put(&path);
    assert(!vfs_file_read(file, 0, output, sizeof(output) - 1, &n) && n);
    output[n] = 0;
    assert(strstr(output, "Name:\ttest\n"));
    vfs_file_close(file);
    vfs_path_put(&root);
    vfs_namespace_destroy(&ns);
}

int main(void)
{
    refresh_statistics();
    refresh_network_statistics();
    initial_pid_namespace_inode();
    mounted_pid_namespace();
    namespace_status();
    thread_paths();
    thread_directory_links();
    io_views();
    memory_views();
    split_stack_views();
    inconsistent_page_counts();
    access_and_binary();
    fd_details();
    long_snapshots();
    read_all("/proc/loadavg");
    assert(!strcmp(output, "1.00 0.50 1.00 1/1 42\n"));
    read_all("/proc/meminfo");
    assert(strstr(output, "Cached: 16 kB\n") && strstr(output, "Shmem: 4 kB\n"));
    read_all("/proc/stat");
    assert(strstr(output, "cpu 10 0 0 20 ") && strstr(output, "ctxt 456\n"));
    read_all("/proc/vmstat");
    assert(strstr(output, "pgalloc_normal 10\n") && strstr(output, "pgfault 2\n"));
    read_all("/proc/swaps");
    assert(!strncmp(output, "Filename", 8));
    read_all("/proc/sys/fs/file-nr");
    assert(!strcmp(output, "2\t0\t18446744073709551615\n"));
    read_all("/proc/self/limits");
    assert(strstr(output, "Max open files"));
    assert(strstr(output, "Max cpu time") && strstr(output, "Max nice priority"));
    unsigned limit_lines = 0;
    for (const char *cursor = output; *cursor; ++cursor)
        if (*cursor == '\n') ++limit_lines;
    assert(limit_lines == LINUX_RLIM_NLIMITS + 1);
    const char *realtime = strstr(output, "Max realtime priority");
    unsigned long long realtime_soft, realtime_hard;
    assert(realtime && sscanf(realtime, "Max realtime priority %llu %llu",
                              &realtime_soft, &realtime_hard) == 2);
    assert(realtime_soft == 0 && realtime_hard == 0);
    current.limits.rtprio = (struct linux_rlimit64){23, 45};
    extra_tasks[0] = (struct task){.pid = 100, .tgid = 42, .shared_limits = &current.limits};
    visible_tasks = 2;
    read_all("/proc/42/task/100/limits");
    realtime = strstr(output, "Max realtime priority");
    assert(realtime && sscanf(realtime, "Max realtime priority %llu %llu",
                              &realtime_soft, &realtime_hard) == 2);
    assert(realtime_soft == 23 && realtime_hard == 45);
    visible_tasks = 1;
    current.proc_read_chars = 123;
    current.proc_write_calls = 3;
    current.proc_write_bytes = 4096;
    read_all("/proc/self/io");
    assert(strstr(output, "rchar: 123\n") && strstr(output, "write_bytes: 4096\n"));
    sched_task_identity_detach(&current);
    assert(!proc_allocations);
    puts("PASS extended proc: thread membership, sparse maps/PSS, FSCREDS, binary auxv, OFD "
         "details, large snapshots, seek/EOF and OOM");
}
