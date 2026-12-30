/* SPDX-License-Identifier: Apache-2.0 */
#include "../../block/core/storage_internal.h"
#include "../ext_common/internal.h"
#include <reliefnt/module.h>
#include "../operations.h"

static struct block_filesystem ext4_filesystem = {
    .type = {
        .name = "ext4", .owner = THIS_MODULE,
        .fs_flags = FS_REQUIRES_DEV | FS_ALLOW_IDMAP,
        .init_fs_context = storage_init_fs_context,
    },
    .storage = &storage_ext_ops,
};

/** @brief Register the ext4 name without creating a permanent module self-pin.
 * @return Zero or registration errno. Early builtin phase or module init; COMING
 * admission stays closed, and the module ledger owns failed-init/final rollback.
 */
static int ext4_register_filesystem(void)
{ return register_filesystem(&ext4_filesystem.type); }
fs_initcall(ext4_register_filesystem);

/** @brief Close ext4 name admission after all mounted/external users drain.
 * Automatic registration cleanup remains idempotent, no hardware or I/O callback.
 */
static void ext4_unregister_filesystem(void)
{ (void)unregister_filesystem(&ext4_filesystem.type); }
module_exit(ext4_unregister_filesystem);
MODULE_LICENSE("Apache-2.0");
MODULE_DESCRIPTION("ReliefNT ext4 filesystem frontend");
MODULE_ALIAS("fs-ext4");
