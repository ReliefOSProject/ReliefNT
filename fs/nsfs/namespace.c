/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/nsfs.h>
#include <reliefnt/text_stream.h>
#include <linux/stat.h>
#include <linux/statfs.h>
#include "../vfs/mount_internal.h"

#define NSFS_DEVICE 204u
#define NSFS_MAGIC 0x6e736673
#define NSFS_LABEL_BYTES (sizeof("mnt:[]") + 20u)

static const struct vfs_backend_ops nsfs_ops;

/** @brief Test immutable namespace inode metadata in its own backend. */
static bool nsfs_inode(const struct vfs_namespace *ns, const struct storage_node *node)
{
    return node->type == RELIEFOS_FS_TYPE_FILE && node->entry_id == ns->root->id;
}

/** @copydoc nsfs_readlink */
int nsfs_readlink(const struct vfs_namespace *ns, char *buffer, size_t capacity)
{
    if (!ns || !ns->root) return -ENOENT;
    struct text_stream text = {.buffer = buffer,
        .capacity = capacity > NSFS_LABEL_BYTES ? NSFS_LABEL_BYTES : (uint32_t)capacity};
    text_string(&text, "mnt:[");
    text_unsigned(&text, ns->root->id);
    text_string(&text, "]");
    return (int)text.written;
}

/** @brief A detached namespace backend has no named children. */
static int nsfs_lookup(void *context, const struct storage_node *parent,
                       const char *name, struct storage_node *out)
{
    (void)context; (void)parent; (void)name; (void)out;
    return -ENOENT;
}

/** @brief Mark a handle inode while its mount keeps the graph alive. */
static int nsfs_retain(void *context, const struct storage_node *node, void **pin)
{
    *pin = NULL;
    if (node->type == RELIEFOS_FS_TYPE_DIR && !node->entry_id) return 0;
    if (!nsfs_inode(context, node)) return -ENOENT;
    *pin = context;
    return 0;
}

/** @brief No per-dentry graph reference is needed while the backend is live. */
static void nsfs_release(void *context, const struct storage_node *node, void *pin)
{
    (void)context; (void)node; (void)pin;
}

/** @brief Compare inode identities in the same retained graph. */
static bool nsfs_same(void *context, const struct storage_node *a, const struct storage_node *b)
{
    (void)context;
    return a->type == b->type && a->entry_id == b->entry_id;
}

/** @brief Final backend release drops its graph pin, never under a spinlock. */
static void nsfs_destroy(void *context)
{
    vfs_namespace_put(context);
}

/** @brief Namespace handles have metadata and ioctls, not a byte stream. */
static int nsfs_read(void *context, const struct storage_node *node, uint64_t offset,
                     void *buffer, uint32_t capacity, uint32_t *read, uint64_t flags)
{
    (void)context; (void)node; (void)offset; (void)buffer; (void)capacity; (void)flags;
    *read = 0;
    return -EINVAL;
}

/** @brief Report immutable root-owned permissions on the synthetic inode. */
static int nsfs_permissions(void *context, const struct vfs_path *path,
                            struct reliefos_permissions *value, bool write)
{
    (void)context;
    if (write) return -EPERM;
    *value = (struct reliefos_permissions){vfs_path_node(path)->type == RELIEFOS_FS_TYPE_DIR ? 0555 : 0444, 0, 0};
    return 0;
}

/** @brief Use the permanent anchor ID as the exported namespace inode number. */
static int nsfs_getattr(void *context, const struct vfs_path *path, struct linux_stat_abi *out)
{
    (void)context;
    int rc = vfs_stat_basic(vfs_path_node(path), out);
    if (rc) return rc;
    struct reliefos_permissions mode;
    nsfs_permissions(context, path, &mode, false);
    out->st_mode |= mode.mode;
    out->st_dev = NSFS_DEVICE;
    return 0;
}

/** @brief Report the nsfs filesystem type without exposing a backing device. */
static int nsfs_statfs(void *context, const struct storage_node *node, struct linux_statfs_abi *out)
{
    (void)context; (void)node;
    *out = (struct linux_statfs_abi){.f_type = NSFS_MAGIC, .f_bsize = 4096,
        .f_frsize = 4096, .f_namelen = VFS_NAME_MAX, .f_fsid = {NSFS_DEVICE, 0}};
    return 0;
}

/** @brief Format a retained namespace inode for /proc/<pid>/fd diagnostics. */
static int nsfs_display(void *context, const struct storage_node *node, char *buffer, size_t capacity)
{
    if (!nsfs_inode(context, node)) return -ENOENT;
    char label[NSFS_LABEL_BYTES];
    int length = nsfs_readlink(context, label, sizeof(label));
    if (length < 0) return length;
    if ((size_t)length >= capacity) return -ENAMETOOLONG;
    __builtin_memcpy(buffer, label, (size_t)length);
    buffer[length] = 0;
    return 0;
}

static const struct vfs_backend_ops nsfs_ops = {
    .lookup = nsfs_lookup, .retain = nsfs_retain, .release = nsfs_release,
    .same_node = nsfs_same, .destroy = nsfs_destroy, .read = nsfs_read,
    .permissions = nsfs_permissions, .getattr = nsfs_getattr, .statfs = nsfs_statfs,
    .display_name = nsfs_display,
};

/** @copydoc nsfs_create_path */
int nsfs_create_path(struct vfs_namespace *ns, struct vfs_path *out)
{
    if (!out) return -EINVAL;
    *out = (struct vfs_path){0};
    if (!ns || !ns->root) return -ENOENT;
    struct storage_node root = {.type = RELIEFOS_FS_TYPE_DIR};
    struct storage_node node = {.type = RELIEFOS_FS_TYPE_FILE,
        .flags = STORAGE_NODE_FLAG_NSFS, .entry_id = ns->root->id};
    struct vfs_mount *mount;
    int rc = vfs_mount_new(&nsfs_ops, vfs_namespace_get(ns), NULL, &root, &mount);
    if (rc) { vfs_namespace_put(ns); return rc; }
    rc = vfs_path_anonymous(mount, &node, out);
    vfs_mount_put(mount);
    return rc;
}

/** @copydoc nsfs_path_namespace */
struct vfs_namespace *nsfs_path_namespace(const struct vfs_path *path)
{
    if (!vfs_path_valid(path) || path->mount->ops != &nsfs_ops) return NULL;
    struct vfs_namespace *ns = path->mount->context;
    return path->dentry->backend_pin == ns && nsfs_inode(ns, &path->dentry->node) ? ns : NULL;
}
