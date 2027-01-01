/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/lock.h>
#include "core/storage_internal.h"
#include <linux/blkdev.h>
#include <linux/export.h>
#include <reliefnt/storage_context.h>

/** @brief Flush the original disk using the caller's outer execution gate if held.
 * @param bdev Held block device or partition.
 * @return Zero after the flush completes, or a negative transport errno.
 */
int blkdev_issue_flush(struct block_device *bdev)
{
    struct block_device_ref ref = { .device = bdev_whole(bdev) };
    uint64_t flags;
    /* The syscall dispatcher can already own the execution gate. Keep its
     * outermost depth so a sleepable transport can suspend it while waiting. */
    bool acquire = !kernel_execution_is_outermost();
    if (acquire)
        kernel_execution_lock_irqsave(&flags);
    int ret = storage_acquire_task_io();
    if (!ret) {
        struct storage_io_context saved;
        storage_kernel_context_enter(&saved);
        mutex_lock(&storage_transport_lock);
        ret = block_device_flush(&ref);
        mutex_unlock(&storage_transport_lock);
        storage_kernel_context_leave(&saved);
    }
    if (acquire)
        kernel_execution_unlock_irqrestore(flags);
    return ret;
}
EXPORT_SYMBOL(blkdev_issue_flush);

int sync_blockdev(struct block_device *bdev)
{
    return bdev ? blkdev_issue_flush(bdev) : 0;
}
EXPORT_SYMBOL(sync_blockdev);

void invalidate_bdev(struct block_device *bdev)
{
    if (bdev)
        storage_cache_invalidate();
}
EXPORT_SYMBOL(invalidate_bdev);
