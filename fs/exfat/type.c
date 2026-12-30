/* SPDX-License-Identifier: Apache-2.0 */
#include "../../block/core/storage_internal.h"
#include "internal.h"
#include <reliefnt/module.h>
#include "../operations.h"

static struct block_filesystem exfat_filesystem = {
    .type = {
        .name = "exfat", .owner = THIS_MODULE,
        .fs_flags = FS_REQUIRES_DEV | FS_ALLOW_IDMAP,
        .init_fs_context = storage_init_fs_context,
    },
    .storage = &storage_exfat_ops,
};
/** @brief Register this native family in the early filesystem phase or module init.
 * @return Zero or registration errno. Init context; failed registration rolls
 * back earlier names, while the module ledger owns final automatic removal.
 */
static int exfat_register_filesystem(void)
{
    return register_filesystem(&exfat_filesystem.type);
}
fs_initcall(exfat_register_filesystem);
/** @brief Close family name admission after all instance users have retired.
 * @return None. Unload task context; automatic resources are idempotent and
 * reclaim core registrations after callback drain without an external self-pin.
 */
static void exfat_unregister_filesystem(void)
{
    (void)unregister_filesystem(&exfat_filesystem.type);
}
module_exit(exfat_unregister_filesystem);
MODULE_LICENSE("Apache-2.0");
