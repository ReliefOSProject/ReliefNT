/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include "../../block/core/storage_internal.h"
#include <reliefnt/text_stream.h>
#include <reliefnt/devfs.h>

struct storage_dev_entry {
    const char *name;
    uint32_t kind,type;
    uint8_t directory;
};

static const struct storage_dev_entry storage_dev_entries[] = {
    {"stdin",     0, RELIEFOS_FS_TYPE_SYMLINK, 0},
    {"stdout",    0, RELIEFOS_FS_TYPE_SYMLINK, 0},
    {"stderr",    0, RELIEFOS_FS_TYPE_SYMLINK, 0},
    {"disk",      STORAGE_DEV_KIND_DISK_DIR, RELIEFOS_FS_TYPE_DIR, 1},
    {"pts",       STORAGE_DEV_KIND_PTS_DIR,   RELIEFOS_FS_TYPE_DIR, 1},
    {"shm",       0,                          RELIEFOS_FS_TYPE_DIR, 1},
};

static const struct storage_dev_entry *storage_dev_find(const char *name,
                                                         const struct storage_dev_entry *entries,
                                                         uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i) {
        if (storage_text_eq_ci(name, entries[i].name)) {
            return &entries[i];
        }
    }
    return NULL;
}

static void storage_dev_node(const struct storage_dev_entry *entry,
                             struct storage_node *out)
{
    if (!entry || !out) {
        return;
    }
    *out = (struct storage_node){
        .type = entry->type,
        .flags = entry->type == RELIEFOS_FS_TYPE_SYMLINK ? STORAGE_NODE_FLAG_DEV_LINK :
                 entry->directory ? STORAGE_NODE_FLAG_DEV_DIR
                                  : STORAGE_NODE_FLAG_DEV_NODE,
        .first_cluster = entry->kind,
        .volume_id = STORAGE_VOLUME_ROOT,
        .size = 0,
    };
}

int storage_devfs_lookup(const char *resolved,struct storage_node *out)
{
    int ret;
    if (!__builtin_strncmp(resolved, "/dev/", 5)) {
        ret = devtmpfs_lookup_node(resolved + 5, out);
        if (ret != -ENOENT) return ret;
    }
    if (storage_text_eq_ci(resolved, "/dev")) {
        if (out) {
            *out = (struct storage_node){
                .type = RELIEFOS_FS_TYPE_DIR,
                .flags = STORAGE_NODE_FLAG_DEV_DIR,
                .first_cluster = STORAGE_DEV_KIND_DIR,
                .volume_id = STORAGE_VOLUME_ROOT,
                .size = 0,
            };
        }
        return 0;
    }
    if (storage_text_eq_ci(resolved, "/dev/pts")) {
        if (out) {
            *out = (struct storage_node){
                .type = RELIEFOS_FS_TYPE_DIR,
                .flags = STORAGE_NODE_FLAG_DEV_DIR,
                .first_cluster = STORAGE_DEV_KIND_PTS_DIR,
                .volume_id = STORAGE_VOLUME_ROOT,
                .size = 0,
            };
        }
        return 0;
    }
    if ((storage_text_eq(resolved, "/dev/disk") ||
                            storage_text_eq(resolved, "/dev/disk/by-partuuid"))) {
        if (out) *out = (struct storage_node){
            .type = RELIEFOS_FS_TYPE_DIR, .flags = STORAGE_NODE_FLAG_DEV_DIR,
            .first_cluster = storage_text_eq(resolved, "/dev/disk")
                ? STORAGE_DEV_KIND_DISK_DIR : STORAGE_DEV_KIND_PARTUUID_DIR,
        };
        return 0;
    }
    if (!__builtin_strncmp(resolved, "/dev/disk/by-partuuid/", 22)) {
        char target[48];
        ret = storage_devlink_target(resolved, target);
        if (!ret && out) *out = (struct storage_node){
            .type = RELIEFOS_FS_TYPE_SYMLINK, .flags = STORAGE_NODE_FLAG_DEV_LINK,
            .size = storage_strlen(target),
        };
        return ret;
    }
    /* The /dev/shm mount is managed by userspace. */
    if (!storage_text_eq(resolved, "/dev/shm") &&
        __builtin_strncmp(resolved, "/dev/shm/", 9) != 0 && storage_strlen(resolved) > 5u &&
        (resolved[0] == '/' && (resolved[1] == 'd' || resolved[1] == 'D') &&
         (resolved[2] == 'e' || resolved[2] == 'E') &&
         (resolved[3] == 'v' || resolved[3] == 'V') && resolved[4] == '/')) {
        const char *name = resolved + 5;
        const struct storage_dev_entry *entry = NULL;
        if (*name && !storage_text_eq_ci(name, "pts")) {
            entry = storage_dev_find(name, storage_dev_entries,
                                     (uint32_t)(sizeof(storage_dev_entries) /
                                                sizeof(storage_dev_entries[0])));
        }
        if (entry && !entry->directory) {
            storage_dev_node(entry, out);
            if (out && entry->type == RELIEFOS_FS_TYPE_SYMLINK) out->size = sizeof("/proc/self/fd/0") - 1;
            return 0;
        }
        if (entry && entry->directory) {
            return -20;
        }
        return -2;
    }

    return -2;
}

int storage_devfs_readdir_node(const struct storage_node *node,uint64_t *cursor,
                                 struct reliefos_dir_entry *entry)
{
    if(!node || !cursor || !entry)return -22;
    if(node->type!=RELIEFOS_FS_TYPE_DIR)return -20;
    if(node->first_cluster==DEVFS_SHM_DIRECTORY)return 0;
    if (node->flags & STORAGE_NODE_FLAG_DEV_DIR) {
        const struct storage_dev_entry *entries = storage_dev_entries;
        uint32_t count = (uint32_t)(sizeof(storage_dev_entries) /
                                     sizeof(storage_dev_entries[0]));
        if (node->first_cluster == STORAGE_DEV_KIND_PTS_DIR) {
            return 0;
        }
        if (node->first_cluster == STORAGE_DEV_KIND_DISK_DIR) {
            if (*cursor) return 0;
            ++*cursor;
            entry->type = RELIEFOS_FS_TYPE_DIR;
            storage_copy_text(entry->name, sizeof(entry->name), "by-partuuid");
            return 1;
        }
        if (node->first_cluster == STORAGE_DEV_KIND_PARTUUID_DIR) {
            char uuid[37], target[48];
            int step = storage_devlink_next(cursor, uuid, target);
            if (step <= 0) return step;
            entry->type = RELIEFOS_FS_TYPE_SYMLINK;
            storage_copy_text(entry->name, sizeof(entry->name), uuid);
            return 1;
        }
        if (node->first_cluster == STORAGE_DEV_KIND_CLASS_DIR)
            return devtmpfs_readdir_node(node->volume_id, cursor, entry);
        while (*cursor < count) {
            const struct storage_dev_entry *dev = &entries[*cursor];
            ++(*cursor);
            entry->type = dev->type;
            storage_copy_text(entry->name, sizeof(entry->name), dev->name);
            return 1;
        }
        if (node->first_cluster == STORAGE_DEV_KIND_DIR) {
            uint64_t dynamic = *cursor - count;
            int rc = devtmpfs_readdir_node(0, &dynamic, entry);
            if (rc > 0) ++*cursor;
            return rc;
        }
        return 0;
    }
    return -20;
}
