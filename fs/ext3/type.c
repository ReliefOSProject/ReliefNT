/* SPDX-License-Identifier: Apache-2.0 */
#include "../../block/core/storage_internal.h"
#include "../ext_common/internal.h"
#include <reliefnt/module.h>
#include "../operations.h"

static struct block_filesystem ext3_filesystem = {
    .type = {
        .name = "ext3", .owner = THIS_MODULE,
        .fs_flags = FS_REQUIRES_DEV | FS_ALLOW_IDMAP,
        .init_fs_context = storage_init_fs_context,
    },
    .storage = &storage_ext_ops,
};

/** @brief Register ext3 while allowing the module ledger to unwind failed admission.
 * @return Zero or a negative filesystem registry errno.
 */
static int ext3_register_filesystem(void)
{
    return register_filesystem(&ext3_filesystem.type);
}
fs_initcall(ext3_register_filesystem);

/** @brief Withdraw ext3 after all mounts, callbacks and external references drain. */
static void ext3_unregister_filesystem(void)
{
    (void)unregister_filesystem(&ext3_filesystem.type);
}
module_exit(ext3_unregister_filesystem);
MODULE_LICENSE("Apache-2.0");
MODULE_DESCRIPTION("ReliefNT ext3 journaled filesystem frontend");
MODULE_ALIAS("fs-ext3");
