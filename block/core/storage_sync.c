#include <reliefnt/lock.h>
#include <reliefnt/export.h>
#include <reliefnt/console.h>
#include <reliefnt/storage_context.h>
#include <reliefnt/page_cache.h>
#include <reliefnt/syscall.h>
#include <linux/errno.h>
#include "storage_internal.h"
/** @brief Flush a held block identity after native writeback, retaining errors.
 * @param volume Stable instance retaining its device reference, required.
 * @return Zero for tmpfs without backing, or the registered transport's flush result.
 * Execution/storage exclusion supplied by caller; no optional driver imports
 * and no registry lock spans volatile-cache completion.
 */
static int storage_flush_volume_device(const struct storage_volume *volume)
{
    if(!volume)return -19;
    return volume->tmpfs && !volume->device_ref.device ? 0 : block_device_flush(&volume->device_ref);
}

/** @brief Flush a ready native instance through its owned transport.
 * @param volume Borrowed ready instance under storage execution exclusion.
 * @return Zero or ENODEV/transport errno; memory devices follow their registered
 * write-through/flush contract, while tmpfs has no block provider to flush.
 */
int storage_flush_volume(const struct storage_volume *volume)
{
    if (!volume || !volume->ready) return -19;
    return storage_flush_volume_device(volume);
}

/** @brief Flush the ext-family transport during recovery or normal writeback.
 * @param volume Borrowed instance with a live device token; ready may be false.
 * @return Zero or transport errno. Takes only the transport lock; no filesystem
 * registry lock spans the callback, and memory devices use the same interface.
 */
int storage_ext4_device_flush(const struct storage_volume *volume)
{
    /* Mount-time recovery runs before volume->ready is published. */
    mutex_lock(&storage_transport_lock);
    int ret = storage_flush_volume_device(volume);
    mutex_unlock(&storage_transport_lock);
    return ret;
}

/** @brief Persist an already authorized cache page within the live inode size. */
static int write_cached_page(const struct storage_node *node, uint64_t offset,
                             const void *bytes, uint32_t length)
{
    struct storage_volume *previous = NULL;
    struct storage_node inode = *node;
    int rc = storage_select_node_volume(&inode, &previous);
    if (!rc) rc = storage_inode_refresh(&inode);
    if (!rc && offset < inode.size) {
        if (length > inode.size - offset) length = inode.size - offset;
        const struct storage_filesystem_ops *ops = g_storage.fs_ops;
        uint32_t written = 0;
        storage_begin_mutation();
        rc = ops && ops->write ? ops->write(&g_storage, &inode, offset, bytes, length, &written) :
            -EOPNOTSUPP;
        if (!rc && written != length) rc = -EIO;
    }
    storage_restore_volume(previous);
    return rc;
}

/** @brief Wait for native journal and, for write-capable filesystems, device caches.
 * @param context Borrowed mounted volume protected by storage execution ownership.
 * @return Zero or the first filesystem or transport synchronization error.
 * Inherently read-only filesystems introduce no data to the device cache. They
 * can finish teardown after the backing device is removed without a transport
 * flush. A read-only attachment of a write-capable filesystem still flushes.
 */
static int sync_native_volume(void *context)
{
    struct storage_volume *volume = context;
    /* Native writeback precedes the transport lock and physical cache flush. */
    const struct storage_filesystem_ops *ops=volume->fs_ops;
    int ret=ops && ops->sync ? ops->sync(volume) : 0;
    if (ops && (ops->flags & STORAGE_FS_READONLY)) return ret;
    int transport_ret;
    if (volume->tmpfs && !volume->device_ref.device) transport_ret = storage_flush_volume(volume);
    else {
        mutex_lock(&storage_transport_lock);
        transport_ret = storage_flush_volume(volume);
        mutex_unlock(&storage_transport_lock);
    }
    if (ret == 0) ret = transport_ret;
    return ret;
}

static const struct page_cache_writeback_ops cache_writeback_ops = {
    .protect = syscall_mm_writeprotect_file,
    .write = write_cached_page,
    .sync = sync_native_volume,
};

/** @brief Synchronize a selected range while preserving caller I/O admission. */
static int sync_range(uint32_t volume_id, const struct storage_node *node,
                      uint64_t start, uint64_t end)
{
    uint64_t flags;
    bool acquire = !kernel_execution_is_outermost();
    if (acquire)
        kernel_execution_lock_irqsave(&flags);
    struct storage_volume *volume = storage_mounted_volume(volume_id);
    int rc = !volume ? -ENODEV : volume->tmpfs && !volume->device_ref.device ?
        0 : storage_acquire_task_io();
    if (!rc) {
        struct storage_io_context saved;
        storage_kernel_context_enter(&saved);
        if (!volume->tmpfs)
            rc = page_cache_writeback(volume_id, node, start, end, UINT32_MAX,
                                      &cache_writeback_ops, volume);
        if (!rc) rc = sync_native_volume(volume);
        else if (rc > 0) rc = 0;
        storage_kernel_context_leave(&saved);
    }
    if (acquire)
        kernel_execution_unlock_irqrestore(flags);
    return rc;
}

/** @copydoc storage_sync_volume */
int storage_sync_volume(uint32_t volume_id)
{ return sync_range(volume_id, NULL, 0, UINT64_MAX); }

/** @copydoc storage_sync_file */
int storage_sync_file(const struct storage_node *node, uint64_t start, uint64_t end)
{
    if (node->flags & STORAGE_NODE_FLAG_TMPFS) return 0;
    return sync_range(node->volume_id, node, start, end);
}

/** @copydoc storage_sync_all */
int storage_sync_all(void)
{
    int result = 0;
    uint64_t flags;
    bool acquire = !kernel_execution_is_outermost();
    if (acquire)
        kernel_execution_lock_irqsave(&flags);
    for (uint32_t i = 0; i < STORAGE_MAX_VOLUMES; ++i) {
        if (!g_volumes[i].ready) continue;
        int ret = storage_sync_volume(i);
        if (ret < 0 && !result) result = ret;
    }
    if (acquire)
        kernel_execution_unlock_irqrestore(flags);
    return result;
}

/** @copydoc storage_writeback_expired */
bool storage_writeback_expired(uint64_t now)
{
    if (storage_task_io_owner) return false;
    struct storage_io_context saved;
    storage_kernel_context_enter(&saved);
    bool wrote = false;
    if (!storage_acquire_task_io()) for (uint32_t i=0;i<STORAGE_MAX_VOLUMES;i++) {
        struct storage_volume *volume=storage_mounted_volume(i);
        if (!volume || !volume->fs_ops || volume->tmpfs) continue;
        int rc = page_cache_writeback(i, NULL, 0, UINT64_MAX, 16,
                                      &cache_writeback_ops, volume);
        if (rc > 0) wrote = true;
        if (!rc && volume->fs_ops->writeback) rc=volume->fs_ops->writeback(volume,now);
        if (rc<0) console_error("[storage] background writeback volume=%u rc=%d\n",i,rc);
    }
    storage_kernel_context_leave(&saved);
    return wrote;
}

/* Native filesystem modules share this core-owned interface; CRC/release
 * checks bind it to the exact kernel, without a stable cross-release API. */
EXPORT_SYMBOL(storage_ext4_device_flush);
