/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include "../operations.h"
#include <reliefnt/module.h>

static struct block_filesystem squashfs_type = {
    .type = {
        .name = "squashfs", .owner = NULL,
        .fs_flags = FS_REQUIRES_DEV | FS_ALLOW_IDMAP,
        .init_fs_context = storage_init_fs_context,
    },
    .storage = &storage_squashfs_ops,
};

static int squashfs_init(void)
{
    return register_filesystem(&squashfs_type.type);
}
fs_initcall(squashfs_init);
