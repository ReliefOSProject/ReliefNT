/* SPDX-License-Identifier: Apache-2.0 */
#include "../../block/core/storage_internal.h"
#include "../ext_common/internal.h"
#include <reliefnt/module.h>
#include "../operations.h"

static struct block_filesystem ext2_filesystem = {
    .type = {
        .name = "ext2", .owner = THIS_MODULE,
        .fs_flags = FS_REQUIRES_DEV,
        .init_fs_context = storage_init_fs_context,
    },
    .storage = &storage_ext_ops,
};

/** @brief Register the ext2 name without creating a permanent module self-pin.
 * @return Zero or registration errno. Early builtin phase or module init; COMING
 * admission stays closed, and the module ledger owns failed-init/final rollback.
 */
static int ext2_register_filesystem(void)
{ return register_filesystem(&ext2_filesystem.type); }
fs_initcall(ext2_register_filesystem);

/** @brief Close ext2 name admission after all mounted/external users drain.
 * Automatic registration cleanup remains idempotent, no hardware or I/O callback.
 */
static void ext2_unregister_filesystem(void)
{ (void)unregister_filesystem(&ext2_filesystem.type); }
module_exit(ext2_unregister_filesystem);
MODULE_LICENSE("Apache-2.0");
MODULE_DESCRIPTION("ReliefNT ext2 filesystem frontend");
MODULE_ALIAS("fs-ext2");
