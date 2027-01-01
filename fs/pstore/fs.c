/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <reliefnt/mount.h>
#include <reliefnt/permissions.h>
#include <linux/errno.h>
#include <linux/stat.h>

#define PSTORE_MAGIC 0x6165676cu
#define PSTORE_DEVICE 204u
#define PSTORE_ROOT_INODE 1u

/** @brief Format the Linux pstore name for one indexed dmesg zone. */
static void record_name(uint32_t slot, char *name)
{
    static const char prefix[] = "dmesg-ramoops-";
    __builtin_memcpy(name, prefix, sizeof(prefix) - 1u);
    name += sizeof(prefix) - 1u;
    if (slot >= 10) *name++ = '0' + slot / 10u;
    *name++ = '0' + slot % 10u;
    if (ramoops_records[slot].compressed) __builtin_memcpy(name, ".enc.z", 7);
    else *name = 0;
}

/** @brief Check whether an entry is still linked in the boot-wide filesystem. */
static bool record_present(uint32_t slot)
{
    return __atomic_load_n(&ramoops_records[slot].state, __ATOMIC_ACQUIRE) == RAMOOPS_PRESENT;
}

/** @brief Resolve a name only under the actual pstore root. */
static int pstore_lookup(void *context, const struct storage_node *parent,
                          const char *name, struct storage_node *out)
{
    (void)context;
    if (parent->entry_id != PSTORE_ROOT_INODE) return -ENOTDIR;
    for (uint32_t i = 0; i < ramoops_count; ++i) {
        if (!record_present(i)) continue;
        char candidate[sizeof("dmesg-ramoops-15.enc.z")];
        record_name(i, candidate);
        if (__builtin_strcmp(name, candidate)) continue;
        *out = (struct storage_node){.type = RELIEFOS_FS_TYPE_FILE,
            .entry_id = i + PSTORE_ROOT_INODE + 1u, .size = ramoops_records[i].length};
        return 0;
    }
    return -ENOENT;
}

/** @brief Retain an immutable inode whose backing RAM survives this entire boot. */
static int pstore_retain(void *context, const struct storage_node *node, void **pin)
{
    (void)context;
    (void)node;
    *pin = NULL;
    return 0;
}

/** @brief Release a static inode; no storage is transferred or reclaimed. */
static void pstore_release(void *context, const struct storage_node *node, void *pin)
{
    (void)context;
    (void)node;
    (void)pin;
}

/** @brief Compare inode numbers in the global pstore filesystem. */
static bool pstore_same_node(void *context, const struct storage_node *left,
                             const struct storage_node *right)
{
    (void)context;
    return left->entry_id == right->entry_id;
}

/** @brief Read a bounded slice, keeping open files readable across unlink. */
static int pstore_read(void *context, const struct storage_node *node, uint64_t offset,
                       void *buffer, uint32_t capacity, uint32_t *read, uint64_t mount_flags)
{
    (void)context;
    (void)mount_flags;
    *read = 0;
    if (node->entry_id == PSTORE_ROOT_INODE) return -EISDIR;
    if (offset >= node->size || !capacity) return 0;
    uint32_t remaining = (uint32_t)(node->size - offset);
    *read = remaining < capacity ? remaining : capacity;
    ramoops_read((uint32_t)(node->entry_id - PSTORE_ROOT_INODE - 1), (uint32_t)offset, buffer, *read);
    return 0;
}

/** @brief Advance over current record names using stable slot-based cookies. */
static int pstore_readdir(void *context, const struct storage_node *node, uint64_t *cursor,
                          struct reliefos_dir_entry *entry, uint64_t mount_flags)
{
    (void)context;
    (void)mount_flags;
    if (node->entry_id != PSTORE_ROOT_INODE) return -ENOTDIR;
    while (*cursor < ramoops_count) {
        uint32_t i = (uint32_t)(*cursor)++;
        if (!record_present(i)) continue;
        *entry = (struct reliefos_dir_entry){.type = RELIEFOS_FS_TYPE_FILE};
        record_name(i, entry->name);
        return 1;
    }
    return 0;
}

/** @brief Apply root ownership and protect crash diagnostics from ordinary users. */
static int pstore_permissions(void *context, const struct vfs_path *path,
                               struct reliefos_permissions *out, bool write)
{
    (void)context;
    if (write) return -EPERM;
    bool root = vfs_path_node(path)->entry_id == PSTORE_ROOT_INODE;
    *out = (struct reliefos_permissions){.mode = root ? 0750u : 0444u};
    return 0;
}

/** @brief Report inode identity, link count, byte count and recovered crash time. */
static int pstore_stat(void *context, const struct vfs_path *path, struct linux_stat_abi *out)
{
    const struct storage_node *node = vfs_path_node(path);
    bool root = node->entry_id == PSTORE_ROOT_INODE;
    struct reliefos_permissions mode;
    pstore_permissions(context, path, &mode, false);
    *out = (struct linux_stat_abi){.st_dev = PSTORE_DEVICE, .st_ino = node->entry_id,
        .st_nlink = 2, .st_mode = (root ? LINUX_S_IFDIR : LINUX_S_IFREG) | mode.mode,
        .st_size = (int64_t)node->size, .st_blksize = 4096,
        .st_blocks = (int64_t)((node->size + 511u) / 512u)};
    if (!root) {
        uint32_t slot = (uint32_t)(node->entry_id - PSTORE_ROOT_INODE - 1);
        const struct ramoops_record *record = &ramoops_records[slot];
        out->st_nlink = record_present(slot) ? 1 : 0;
        out->atime_sec = out->mtime_sec = out->ctime_sec = (int64_t)record->seconds;
        out->atime_nsec = out->mtime_nsec = out->ctime_nsec = record->microseconds * 1000u;
    }
    return 0;
}

/** @brief Identify the filesystem with the Linux pstore statfs magic. */
static int pstore_statfs(void *context, const struct storage_node *node,
                         struct linux_statfs_abi *out)
{
    (void)context;
    (void)node;
    *out = (struct linux_statfs_abi){.f_type = PSTORE_MAGIC, .f_bsize = 4096,
        .f_frsize = 4096, .f_namelen = VFS_NAME_MAX, .f_fsid = {PSTORE_DEVICE, 0}};
    return 0;
}

/** @brief Erase the exact retained record after the VFS authorizes unlink. */
static int pstore_remove(void *context, const struct vfs_path *path, bool directory)
{
    (void)context;
    if (directory) return -EPERM;
    return ramoops_erase((uint32_t)(vfs_path_node(path)->entry_id - PSTORE_ROOT_INODE - 1));
}

/** @brief Accept read-only policy transitions with no backend-specific mount options. */
static int pstore_remount(void *context, uint64_t flags, const char *options)
{
    (void)context;
    if ((flags & ~MS_RDONLY) || (options && *options)) return -EINVAL;
    return 0;
}

static const struct vfs_backend_ops pstore_ops = {
    .lookup = pstore_lookup, .retain = pstore_retain, .release = pstore_release,
    .same_node = pstore_same_node, .read = pstore_read, .readdir = pstore_readdir,
    .permissions = pstore_permissions, .getattr = pstore_stat, .statfs = pstore_statfs,
    .remove_node = pstore_remove, .remount_options = pstore_remount,
};

/** @copydoc pstore_create_mount */
int pstore_create_mount(const char *source, uint64_t flags, const char *options,
                        struct vfs_mount **out)
{
    *out = NULL;
    int rc = pstore_remount(NULL, flags & VFS_SUPER_POLICY_MASK, options);
    if (rc) return rc;
    const struct storage_node root = {.type = RELIEFOS_FS_TYPE_DIR, .entry_id = PSTORE_ROOT_INODE};
    rc = vfs_mount_new(&pstore_ops, NULL, NULL, &root, out);
    if (!rc) rc = vfs_mount_set_flags(*out, flags);
    if (!rc) rc = vfs_mount_describe(*out, source && *source ? source : "pstore",
                                     "pstore", PSTORE_DEVICE);
    if (rc) { vfs_mount_put(*out); *out = NULL; }
    return rc;
}
