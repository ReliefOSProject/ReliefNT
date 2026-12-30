/* SPDX-License-Identifier: Apache-2.0 */
#include "base.h"
#include <linux/blkdev.h>
#include <linux/errno.h>
#include <linux/string.h>
#include <linux/sprintf.h>
#include <reliefnt/devfs.h>

/* Device addition, removal and namespace snapshots share the device model's
 * execution context. Files retain a dev_t, never a pointer into this list. */
struct devtmpfs_entry {
    struct devtmpfs_entry *next, *parent;
    struct device *dev;
    unsigned int children;
    u32 id;
    umode_t mode;
    char name[];
};
static struct devtmpfs_entry *entries;
static u32 next_id;

static struct devtmpfs_entry *find_entry(struct devtmpfs_entry *parent, const char *name, size_t len)
{
    for (struct devtmpfs_entry *p = entries; p; p = p->next)
        if (p->parent == parent && !strncmp(p->name, name, len) && !p->name[len]) return p;
    return NULL;
}

static void prune(struct devtmpfs_entry *p)
{
    while (p && !p->children) {
        struct devtmpfs_entry **at = &entries;
        while (*at != p) at = &(*at)->next;
        *at = p->next;
        struct devtmpfs_entry *parent = p->parent;
        kfree(p);
        p = parent;
        if (p) --p->children;
    }
}

static int insert_path(struct device *dev, const char *name, umode_t mode)
{
    struct devtmpfs_entry *parent = NULL;
    int ret = -EINVAL;
    if (!name || strlen(name) + sizeof("/dev/") > RELIEFOS_FS_PATH_LEN) return -ENAMETOOLONG;
    for (;;) {
        const char *slash = strchrnul(name, '/');
        size_t len = slash - name;
        if (!len || (len == 1 && *name == '.') || (len == 2 && !strncmp(name, "..", 2))) break;
        if (len >= sizeof(((struct reliefos_dir_entry *)0)->name)) { ret = -ENAMETOOLONG; break; }
        struct devtmpfs_entry *entry = find_entry(parent, name, len);
        if (entry && (entry->dev || !*slash)) { ret = -EEXIST; break; }
        if (!entry) {
            entry = kzalloc(sizeof(*entry) + len + 1, GFP_KERNEL);
            if (!entry) { ret = -ENOMEM; break; }
            entry->id = ++next_id;
            entry->parent = parent;
            if (parent) ++parent->children;
            memcpy(entry->name, name, len);
            struct devtmpfs_entry **at = &entries;
            while (*at) at = &(*at)->next;
            *at = entry;
        }
        if (!*slash) {
            entry->dev = dev;
            entry->mode = mode ? mode & 0777 : 0600;
            return 0;
        }
        parent = entry;
        name = slash + 1;
    }
    prune(parent);
    return ret;
}

/** @brief Share the exact Linux device path between devtmpfs and uevents. */
const char *device_get_devnode(const struct device *dev, umode_t *mode,
                               kuid_t *uid, kgid_t *gid, const char **tmp)
{
    char *path = NULL;
    if (dev->type && dev->type->devnode) path = dev->type->devnode(dev, mode, uid, gid);
    if (!path && dev->class && dev->class->devnode) path = dev->class->devnode(dev, mode);
    if (!path && strchr(dev_name(dev), '!')) {
        path = kasprintf(GFP_KERNEL, "%s", dev_name(dev));
        if (!path) return NULL;
        for (char *p = path; *p; ++p) if (*p == '!') *p = '/';
    }
    *tmp = path;
    return path ? path : dev_name(dev);
}

int devtmpfs_create_node(struct device *dev)
{
    umode_t mode = 0;
    kuid_t uid = GLOBAL_ROOT_UID;
    kgid_t gid = GLOBAL_ROOT_GID;
    const char *tmp = NULL;
    const char *path = device_get_devnode(dev, &mode, &uid, &gid, &tmp);
    if (!path) return -ENOMEM;
    int ret = insert_path(dev, path, mode);
    kfree(tmp);
    if (!ret) devtmpfs_notify();
    return ret;
}

int devtmpfs_delete_node(struct device *dev)
{
    for (struct devtmpfs_entry *p = entries; p; p = p->next) {
        if (p->dev != dev) continue;
        prune(p);
        devtmpfs_notify();
        return 0;
    }
    return -ENOENT;
}

static int describe_entry(const struct devtmpfs_entry *p, struct storage_node *out)
{
    if (!out) return 0;
    if (p->dev && p->dev->class == &block_class) {
        int ret = storage_bdev_node(dev_to_bdev(p->dev), out);
        if (!ret)
            out->entry_id = p->id;
        return ret;
    }
    *out = (struct storage_node) {
        .type = p->dev ? RELIEFOS_FS_TYPE_DEVICE : RELIEFOS_FS_TYPE_DIR,
        .flags = p->dev ? STORAGE_NODE_FLAG_DEV_NODE : STORAGE_NODE_FLAG_DEV_DIR,
        .first_cluster = p->dev ? STORAGE_DEV_KIND_CHARDEV : STORAGE_DEV_KIND_CLASS_DIR,
        .volume_id = p->dev ? new_encode_dev(p->dev->devt) : p->id,
        .entry_id = p->id,
    };
    return 0;
}

int devtmpfs_lookup_node(const char *path, struct storage_node *out)
{
    struct devtmpfs_entry *parent = NULL;
    while (*path) {
        const char *slash = strchrnul(path, '/');
        parent = find_entry(parent, path, slash - path);
        if (!parent) return -ENOENT;
        if (!*slash) return describe_entry(parent, out);
        if (parent->dev) return -ENOTDIR;
        path = slash + 1;
    }
    return -ENOENT;
}

int devtmpfs_lookup_devt(uint32_t type, uint64_t rdev, struct storage_node *out)
{
    for (struct devtmpfs_entry *p = entries; p; p = p->next) {
        if (p->dev && (p->dev->class == &block_class) == (type == S_IFBLK) &&
            new_encode_dev(p->dev->devt) == rdev)
            return describe_entry(p, out);
    }
    return -ENOENT;
}

uint32_t devtmpfs_node_mode(const struct storage_node *node)
{
    for (struct devtmpfs_entry *p = entries; p; p = p->next)
        if (p->id == node->entry_id) return p->mode;
    return 0600;
}

int devtmpfs_readdir_node(uint32_t parent, uint64_t *cursor, struct reliefos_dir_entry *entry)
{
    uint64_t index = *cursor;
    for (struct devtmpfs_entry *p = entries; p; p = p->next) {
        if ((p->parent ? p->parent->id : 0) != parent) continue;
        if (index--) continue;
        entry->type = p->dev ? RELIEFOS_FS_TYPE_DEVICE : RELIEFOS_FS_TYPE_DIR;
        strscpy(entry->name, p->name, sizeof(entry->name));
        ++*cursor;
        return 1;
    }
    return 0;
}
