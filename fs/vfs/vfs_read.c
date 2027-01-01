/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/lock.h>
#include "internal.h"
#include <reliefnt/page_cache.h>
#include <reliefnt/storage_context.h>

/** @brief Read a synchronous ext page and cache missing neighbors on success.
 * @param ops Selected native provider. @param node Refreshed file identity.
 * @param offset Demanded file page. @param destination Required page output.
 * @param mount_flags Policy of the requesting mount.
 * @return True after copying exactly one page. A short or failed speculative
 * transfer leaves the destination untouched for the ordinary demand read.
 * Storage execution ownership serializes this scratch buffer. No async
 * submission or caller cursor is involved in the speculative transfer.
 */
static bool ext_read_around(const struct storage_filesystem_ops *ops,
                            const struct storage_node *node, uint64_t offset,
                            void *destination, uint64_t mount_flags)
{
    static uint8_t window[PAGE_CACHE_READ_WINDOW] __attribute__((aligned(4096)));
    if (!ops || !ops->read || (offset & 4095) || storage_async_can_yield() ||
        storage_inode_swap_busy(node)) return false;
    uint64_t first;
    uint32_t length = page_cache_read_window(node, offset, &first);
    if (!length) return false;
    /* Supply a local hint so the provider avoids a second copy of bulk data
     * in its block cache. Keep publication of the requested page with its loader. */
    struct storage_read_cursor local = {0};
    uint32_t actual = 0;
    if (ops->read(&g_storage, node, first, window, length, &actual, &local, mount_flags) ||
        actual != length) return false;
    storage_memcpy(destination, window + (offset - first), 4096);
    page_cache_store_neighbors(node, first, window, length, offset);
    return true;
}

/** @brief Validate/bound one inode read before entering its selected provider.
 * @param node Borrowed retained native inode. @param offset Byte offset.
 * @param buf Required validated destination. @param len Available bytes.
 * @param out_read Optional actual-count output, zeroed on entry.
 * @param cursor Optional caller hint. @param policy Optional access-local flags;
 * NULL retains the instance's defaults for internal direct-node consumers.
 * @return Zero or negative validation/provider errno. Execution ownership
 * required, native selection always restored, no provider lock across I/O.
 */
static int storage_read_node_cursor_unlocked(const struct storage_node *node,uint64_t offset,
                                               void *buf,uint32_t len,uint32_t *out_read,
                                               struct storage_read_cursor *cursor,const uint64_t *policy)
{
    if(cursor && (!cursor->valid || cursor->offset!=offset || cursor->cluster<2))cursor->valid=0;
    if(out_read)*out_read=0;
    if(!node || !buf)return -EINVAL;
    struct storage_node refreshed=*node;
    if(node->flags&(STORAGE_NODE_FLAG_EXT2|STORAGE_NODE_FLAG_TMPFS|STORAGE_NODE_FLAG_FAT32|STORAGE_NODE_FLAG_EXFAT)) {
        int rc=storage_inode_refresh(&refreshed);if(rc)return rc;node=&refreshed;
    }
    if(node->type!=RELIEFOS_FS_TYPE_FILE)return -EISDIR;
    if(offset>=node->size || !len){if(cursor)cursor->valid=0;return 0;}
    struct storage_volume *previous=NULL;
    int rc=storage_select_node_volume(node,&previous);if(rc)return rc;
    if(len>node->size-offset)len=(uint32_t)(node->size-offset);
    const struct storage_filesystem_ops *ops = g_storage.fs_ops;
    uint64_t mount_flags = policy ? *policy : g_storage.mount_flags;
    /* Ordinary buffered I/O supplies an OFD cursor. Fault loaders already
     * own their cache publication and use the native path without a cursor. */
    bool ext = node->flags == STORAGE_NODE_FLAG_EXT_FAMILY && storage_filesystem_is_ext(&g_storage);
    bool buffered = cursor && ext && !storage_inode_swap_busy(node);
    struct storage_read_cursor *provider_cursor = ext && !buffered ? NULL : cursor;
    uint32_t done = 0;
    while (done < len) {
        uint32_t request = len - done;
        uint64_t position = offset + done;
        uint8_t *destination = (uint8_t *)buf + done;
        if (buffered) {
            uint32_t cached = page_cache_read_prefix(node, position, destination, request, &request);
            cursor->valid = 0;
            if (cached) {
                done += cached;
                continue;
            }
        }
        /* Cache coverage can change before a retry. Only defer a native
         * request when the cache has neither supplied nor clipped bytes. */
        bool mixed = done != 0 || request < len - done;
        struct storage_io_context saved;
        if (mixed) storage_kernel_context_enter(&saved);
        uint32_t read = 0;
        if (ext && !cursor && request == 4096 &&
            ext_read_around(ops, node, position, destination, mount_flags)) {
            read = request;
        } else {
            rc = ops && ops->read ? ops->read(&g_storage, node, position, destination,
                                            request, &read, provider_cursor, mount_flags) : -EOPNOTSUPP;
        }
        if (mixed) storage_kernel_context_leave(&saved);
        if (read > request) {
            rc = -EIO;
            break;
        }
        page_cache_read_overlay(node, position, destination, read);
        if (buffered) page_cache_store_read(node, position, destination, read);
        done += read;
        if (!buffered || rc || read < request) break;
    }
    if (out_read) *out_read = done;
    storage_restore_volume(previous);return rc;
}

/** @brief Read under the caller's outer execution lock or acquire it locally.
 * @param node Borrowed pinned inode. @param offset Byte position.
 * @param buf Writable destination. @param len Destination byte count.
 * @param out_read Optional actual-count output. @param cursor Optional hint.
 * @param policy Optional access-local mount flags.
 * @return Zero or negative validation or provider errno.
 */
static int storage_read_node_scoped(const struct storage_node *node, uint64_t offset,
                                    void *buf, uint32_t len, uint32_t *out_read,
                                    struct storage_read_cursor *cursor, const uint64_t *policy)
{
    uint64_t flags;
    bool acquire = !kernel_execution_is_outermost();
    if (acquire)
        kernel_execution_lock_irqsave(&flags);
    int rc = storage_read_node_cursor_unlocked(node, offset, buf, len, out_read, cursor, policy);
    if (acquire)
        kernel_execution_unlock_irqrestore(flags);
    return rc;
}

/** @brief Read a retained inode using its native instance's internal policy.
 * @param node Borrowed actual file. @param offset Byte position.
 * @param buf Required validated destination. @param len Available byte count.
 * @param out_read Optional actual-count output.
 * @return Zero or negative native/input errno. Reuses outer execution ownership;
 * provider code and inode remain pinned by caller, no path reconstruction.
 */
int storage_read_node(const struct storage_node *node,uint64_t offset,
                        void *buf,uint32_t len,uint32_t *out_read)
{ return storage_read_node_cursor(node,offset,buf,len,out_read,NULL); }

/** @brief Read an inode with a caller hint and the instance's internal policy.
 * @param node Borrowed actual file. @param offset Byte position.
 * @param buf Required destination. @param len Available bytes.
 * @param out_read Optional actual-count output. @param cursor Optional hint.
 * @return Zero or negative errno. Reuses outer execution ownership; caller pins
 * provider/inode, native selection restored and no graph/module lock spans I/O.
 */
int storage_read_node_cursor(const struct storage_node *node,uint64_t offset,
                               void *buf,uint32_t len,uint32_t *out_read,struct storage_read_cursor *cursor)
{
    return storage_read_node_scoped(node, offset, buf, len, out_read, cursor, NULL);
}

/** @brief Read a retained inode with the actual calling attachment's policy.
 * @param node Borrowed actual file. @param offset Byte position.
 * @param bytes Required destination. @param capacity Available bytes.
 * @param length Optional actual-count output. @param cursor Optional hint.
 * @param mount_flags Effective attachment/shared flags, not stored globally.
 * @return Zero or negative errno. Reuses outer execution ownership; caller pins
 * provider/inode, native selection restored and no graph/module lock spans I/O.
 */
int storage_read_node_policy(const struct storage_node *node,uint64_t offset,void *bytes,
                               uint32_t capacity,uint32_t *length,struct storage_read_cursor *cursor,
                               uint64_t mount_flags)
{
    return storage_read_node_scoped(node, offset, bytes, capacity, length, cursor, &mount_flags);
}
