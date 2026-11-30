/* SPDX-License-Identifier: Apache-2.0 */
#define main proc_directory_fixture_main
#include "procfs_directories_test.c"
#undef main
#include <reliefnt/net_ipv6.h>

struct network_fixture {
    struct net_namespace *ns;
    char name[NET_IF_NAME_LEN];
    bool present;
    int controls[4][NET_IPV6_CONTROL_COUNT];
};
static struct network_fixture networks[2] = {
    {.name = "eth0", .present = true}, {.name = "eth0", .present = true}
};

/** @brief Select one typed network substitute by its retained identity. */
static struct network_fixture *network_for(struct net_namespace *ns)
{
    for (unsigned i = 0; i < 2; ++i)
        if (networks[i].ns == ns) return &networks[i];
    abort();
}

uint32_t net_interface_next(struct net_namespace *ns, uint32_t after)
{
    if (!after) return 1;
    return after < 2 && network_for(ns)->present ? 2 : 0;
}

bool net_interface_name(struct net_namespace *ns, uint32_t index, char out[NET_IF_NAME_LEN])
{
    if (index == 1) strcpy(out, "lo");
    else if (index == 2 && network_for(ns)->present) strcpy(out, network_for(ns)->name);
    else return false;
    return true;
}

uint32_t net_interface_index(struct net_namespace *ns, const char *name)
{
    if (!strcmp(name, "lo")) return 1;
    struct network_fixture *network = network_for(ns);
    return network->present && !strcmp(name, network->name) ? 2 : 0;
}

/** @brief Model protocol controls while testing the real proc/VFS ownership. */
int net_ipv6_control_get(struct net_namespace *ns, uint32_t index,
                         enum net_ipv6_control control, int *value)
{
    struct network_fixture *network = network_for(ns);
    if (index == 2 && !network->present) return -ENODEV;
    unsigned slot = index == NET_IPV6_CONF_DEFAULT ? 3 : index;
    assert(slot < 4 && control < NET_IPV6_CONTROL_COUNT);
    *value = network->controls[slot][control];
    return 0;
}

int net_ipv6_control_set(struct net_namespace *ns, uint32_t index,
                         enum net_ipv6_control control, int value)
{
    int old;
    int rc = net_ipv6_control_get(ns, index, control, &old);
    if (rc) return rc;
    if (value == INT32_MAX) return -EOPNOTSUPP;
    unsigned slot = index == NET_IPV6_CONF_DEFAULT ? 3 : index;
    network_for(ns)->controls[slot][control] = value;
    return 0;
}

/** @brief Check namespace capture, current authority, parsing and release via VFS. */
int main(void)
{
    unsigned before = proc_allocations;
    struct storage_node node;
    assert(!proc_lookup("/proc/sys/net/ipv6/conf/eth0/hop_limit", &node));
    assert(node.type == RELIEFOS_FS_TYPE_FILE);
    assert(proc_lookup("/proc/sys/net/ipv6/conf/missing/hop_limit", &node) == -ENOENT);
    assert(proc_lookup("/proc/sys/net/ipv6/conf/eth0/unknown", &node) == -ENOENT);
    uint64_t offset = 0;
    struct reliefos_dir_entry entry;
    bool found = false;
    while (proc_readdir("/proc/sys", &offset, &entry) == 1)
        if (!strcmp(entry.name, "net")) found = entry.type == RELIEFOS_FS_TYPE_DIR;
    assert(found);
    offset = 0;
    const char *names[] = {"all", "default", "lo", "eth0"};
    for (unsigned i = 0; i < 4; ++i) {
        assert(proc_readdir("/proc/sys/net/ipv6/conf", &offset, &entry) == 1);
        assert(!strcmp(entry.name, names[i]) && entry.type == RELIEFOS_FS_TYPE_DIR);
    }
    assert(!proc_readdir("/proc/sys/net/ipv6/conf", &offset, &entry));

    struct vfs_mount *mount = NULL;
    struct vfs_namespace ns = {0};
    struct vfs_path root = {0}, path = {0};
    struct vfs_open_file *file = NULL;
    assert(!proc_create_vfs_mount(&mount));
    assert(!vfs_namespace_init(&ns, mount));
    vfs_mount_put(mount);
    assert(!vfs_namespace_root(&ns, &root));
    assert(!vfs_path_lookup(&ns, &root, &root, "sys/net/ipv6/conf/eth0/hop_limit", 0, &path));
    struct reliefos_permissions permissions;
    assert(!vfs_path_permissions(&path, &permissions, false) && permissions.mode == 0644);
    assert(!fs_permissions_check_path(&current, &path, FS_ACCESS_WRITE, false));
    for (int budget = 0; budget < 4; ++budget) {
        unsigned baseline = proc_allocations;
        proc_allocation_budget = budget;
        int rc = vfs_file_open(&path, LINUX_O_RDWR, &file);
        proc_allocation_budget = -1;
        assert(!rc || rc == -ENOMEM);
        vfs_file_close(file);
        file = NULL;
        assert(proc_allocations == baseline);
    }
    assert(!vfs_file_open(&path, LINUX_O_RDWR, &file) && file);
    uint32_t written, got;
    char output[32];
    const char number[] = " \t+0x2a\n";
    assert(!vfs_file_write(file, 0, number, sizeof(number) - 1, &written));
    assert(written == sizeof(number) - 1 && networks[0].controls[2][NET_IPV6_HOP_LIMIT] == 42);
    assert(!vfs_file_read(file, 0, output, sizeof(output), &got));
    assert(got == 3 && !memcmp(output, "42\n", 3));
    assert(!vfs_file_read(file, 1, output, 1, &got) && got == 1 && *output == '2');
    assert(!vfs_file_write(file, 3, "bad", 3, &written) && written == 3);
    const char *invalid[] = {"", " ", "0x", "08", "1x", "1 2", "2147483648", "-2147483649"};
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i) {
        uint32_t length = strlen(invalid[i]);
        int rc = vfs_file_write(file, 0, invalid[i], length, &written);
        assert(length ? rc == -EINVAL && !written : !rc && !written);
        assert(networks[0].controls[2][NET_IPV6_HOP_LIMIT] == 42);
    }
    assert(!vfs_path_bind_remount(&root, MS_RDONLY));
    assert(vfs_file_write(file, 0, "41", 2, &written) == -EROFS && !written);
    assert(!vfs_path_bind_remount(&root, 0));
    current.euid = current.fsuid = 1000;
    assert(fs_permissions_check_path(&current, &path, FS_ACCESS_WRITE, false) == -EACCES);
    assert(vfs_file_write(file, 0, "41", 2, &written) == -EACCES && !written);
    assert(!vfs_file_read(file, 0, output, sizeof(output), &got) && got == 3);

    struct task creator = {.euid = 1000, .cap_effective = UINT64_MAX};
    struct user_namespace *owner = NULL;
    assert(!user_namespace_create(&creator, &owner));
    struct net_namespace *child = NULL;
    assert(!net_namespace_create(owner, &child));
    networks[1].ns = child;
    current.net_ns = child;
    current.user_ns = owner;
    current.cap_effective = UINT64_C(1) << CAP_NET_ADMIN;
    assert(vfs_file_write(file, 0, "41", 2, &written) == -EACCES);
    current.euid = current.fsuid = 0;
    assert(!vfs_file_write(file, 0, "41", 2, &written));
    assert(networks[0].controls[2][NET_IPV6_HOP_LIMIT] == 41);
    assert(!networks[1].controls[2][NET_IPV6_HOP_LIMIT]);
    current.euid = current.fsuid = 1000;
    struct vfs_open_file *child_file = NULL;
    assert(!fs_permissions_check_path(&current, &path, FS_ACCESS_WRITE, false));
    assert(!vfs_file_open(&path, LINUX_O_RDWR, &child_file) && child_file);
    assert(child->references == 2);
    current.net_ns = NULL;
    net_namespace_put(child);
    assert(!vfs_file_write(child_file, 0, "-2147483648", 11, &written));
    assert(networks[1].controls[2][NET_IPV6_HOP_LIMIT] == INT32_MIN);
    current.cap_effective = 0;
    assert(vfs_file_write(child_file, 0, "1", 1, &written) == -EACCES && !written);
    current.user_ns = NULL;
    user_namespace_put(owner);
    current.euid = current.fsuid = 0;
    vfs_file_close(child_file);
    networks[1].ns = NULL;

    strcpy(networks[0].name, "ens0");
    assert(vfs_file_write(file, 0, "2147483647", 10, &written) == -EOPNOTSUPP && !written);
    assert(!vfs_file_read(file, 0, output, sizeof(output), &got) && got == 3);
    assert(!vfs_file_write(file, 0, "44", 2, &written));
    assert(networks[0].controls[2][NET_IPV6_HOP_LIMIT] == 44);
    assert(proc_lookup("/proc/sys/net/ipv6/conf/eth0/hop_limit", &node) == -ENOENT);
    networks[0].present = false;
    assert(vfs_file_read(file, 0, output, sizeof(output), &got) == -ENODEV && !got);
    assert(vfs_file_write(file, 0, "45", 2, &written) == -ENODEV && !written);
    vfs_file_close(file);
    vfs_path_put(&path);
    vfs_path_put(&root);
    assert(!vfs_namespace_destroy(&ns));
    assert(proc_allocations == before);
    puts("PASS proc network controls: captures, authority, parsing, readonly, rename, removal and OOM");
    return 0;
}
