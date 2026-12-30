/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/lock.h>
#include "core/storage_internal.h"
#include <linux/blkdev.h>
#include <linux/export.h>
#include <reliefnt/storage_context.h>

/** @brief Complete the flush on the original disk, regardless of later name reuse. */
int blkdev_issue_flush(struct block_device *bdev)
{
    struct block_device_ref ref = { .device = bdev_whole(bdev) };
    uint64_t flags;
    kernel_execution_lock_irqsave(&flags);
    mutex_lock(&storage_transport_lock);
    bool async = storage_io_async_context;
    storage_io_async_context = false;
    int ret = block_device_flush(&ref);
    storage_io_async_context = async;
    mutex_unlock(&storage_transport_lock);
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
