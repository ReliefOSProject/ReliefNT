/* SPDX-License-Identifier: Apache-2.0 */
#include "../../block/core/storage_internal.h"
#include <reliefnt/module.h>
#include <reliefnt/fs_type.h>
#include <reliefnt/storage_context.h>

#define ISO9660_READAHEAD_BLOCKS 32u

/* File reads often arrive a page at a time. Keep one optical transfer's
 * worth of data under the same execution ownership as the native read. */
static struct {
    uint64_t device;
    uint64_t generation;
    uint64_t first_block;
    uint32_t blocks;
    uint8_t data[ISO9660_READAHEAD_BLOCKS * ISO9660_BLOCK_SIZE];
} iso_readahead;

/** @brief Read aligned file blocks, reusing a bounded optical read-ahead window.
 * @param volume Selected and pinned ISO volume.
 * @param block First requested optical block.
 * @param count Number of requested blocks.
 * @param end Exclusive last block of the file, limited to the mounted media.
 * @param buffer Writable destination for count blocks.
 * @return Zero or the native read error for the requested blocks. The caller
 * keeps execution ownership and uses synchronous I/O for multi-block requests.
 */
static int iso_read_file_blocks(struct storage_volume *volume, uint64_t block,
                                uint32_t count, uint64_t end, void *buffer)
{
    if (count <= 1 || count >= ISO9660_READAHEAD_BLOCKS || block >= end || count > end - block)
        return storage_read_iso_blocks(block, count, buffer);

    uint64_t device = block_device_sequence(&volume->device_ref);
    uint64_t generation = block_device_lookup_generation(&volume->device_ref);
    if (generation && device == iso_readahead.device && generation == iso_readahead.generation &&
        block >= iso_readahead.first_block && count <= iso_readahead.blocks &&
        block - iso_readahead.first_block <= iso_readahead.blocks - count) {
        size_t offset = (size_t)(block - iso_readahead.first_block) * ISO9660_BLOCK_SIZE;
        storage_memcpy(buffer, iso_readahead.data + offset, count * ISO9660_BLOCK_SIZE);
        return 0;
    }

    uint32_t ahead = (uint32_t)min_u64(end - block, ISO9660_READAHEAD_BLOCKS);
    if (generation && ahead > count) {
        iso_readahead.blocks = 0;
        if (!storage_read_iso_blocks(block, ahead, iso_readahead.data)) {
            iso_readahead.device = device;
            iso_readahead.generation = generation;
            iso_readahead.first_block = block;
            iso_readahead.blocks = ahead;
            storage_memcpy(buffer, iso_readahead.data, count * ISO9660_BLOCK_SIZE);
            return 0;
        }
        /* A bad sector beyond the requested slice cannot fail this read. */
    }
    return storage_read_iso_blocks(block, count, buffer);
}

/** @brief Describe the validated immutable ISO root without reading an inode.
 * @param volume Borrowed parsed instance. @param out Required metadata output.
 * @return Zero. Execution ownership and provider pin required; no I/O or path.
 */
static int iso_native_root(struct storage_volume *volume,struct storage_node *out)
{
    *out=(struct storage_node){.type=RELIEFOS_FS_TYPE_DIR,.flags=STORAGE_NODE_FLAG_ROOT,
        .volume_id=volume->volume_id,.first_cluster=volume->iso_root_extent,
        .size=volume->iso_root_size};return 0;
}
/** @brief Decode one literal ISO child in an already selected directory extent.
 * @param volume Borrowed selected/pinned instance. @param parent Actual directory.
 * @param name Literal component. @param out Required metadata output.
 * @return Zero or native errno. Execution ownership required across optical I/O.
 */
static int iso_native_lookup(struct storage_volume *volume,const struct storage_node *parent,
                               const char *name,struct storage_node *out)
{ (void)volume;return iso9660_find_in_dir(parent->first_cluster,(uint32_t)parent->size,name,out); }
/** @brief Parse one exclusive selected iso9660 instance under its constructor pin.
 * @param volume Borrowed unpublished instance with transport geometry.
 * @return Zero or native parser errno. Execution ownership required across I/O;
 * no registry/module lock, no publication or independent ownership transfer.
 */
static int iso_native_mount(struct storage_volume *volume)
{ (void)volume;return iso9660_mount(); }
/** @brief Read the selected provider's actual retained file extent/stream.
 * @param volume Borrowed selected/pinned instance. @param node Retained file.
 * @param offset Byte position. @param bytes Validated writable destination.
 * @param capacity Available bytes, bounded by refreshed inode size.
 * @param length Optional actual-count output, initially zero.
 * @param cursor Optional caller-owned hint. @param mount_flags Access-local flags.
 * @return Zero or negative provider errno. Multi-block reads batch aligned
 * blocks and finish in a scoped synchronous context so their prefix cannot
 * be discarded by syscall replay. Execution ownership is required across I/O.
 */
static int iso_native_read(struct storage_volume *volume,const struct storage_node *node,uint64_t offset,
                                  void *bytes,uint32_t capacity,uint32_t *length,
                                  struct storage_read_cursor *cursor,uint64_t mount_flags)
{
    (void)mount_flags;
    if (cursor) cursor->valid = 0;
    uint8_t *destination = bytes;
    uint64_t block = node->first_cluster + offset / ISO9660_BLOCK_SIZE;
    uint32_t block_offset = (uint32_t)(offset % ISO9660_BLOCK_SIZE);
    uint64_t end = min_u64(node->first_cluster + node->size / ISO9660_BLOCK_SIZE +
                          (node->size % ISO9660_BLOCK_SIZE != 0), volume->iso_sector_count);
    bool multiple = capacity > ISO9660_BLOCK_SIZE - block_offset;
    struct storage_io_context saved;
    if (multiple) storage_kernel_context_enter(&saved);

    uint32_t done = 0;
    int result = 0;
    while (done < capacity) {
        uint32_t remaining = capacity - done;
        uint32_t blocks = block_offset ? 0 : remaining / ISO9660_BLOCK_SIZE;
        if (blocks) {
            result = iso_read_file_blocks(volume, block, blocks, end, destination + done);
            if (result) break;
            block += blocks;
            done += blocks * ISO9660_BLOCK_SIZE;
        } else {
            result = storage_read_iso_blocks(block, 1, storage_scratch);
            if (result) break;
            uint32_t take = min_u32(ISO9660_BLOCK_SIZE - block_offset, remaining);
            storage_memcpy(destination + done, storage_scratch + block_offset, take);
            block_offset = 0;
            ++block;
            done += take;
        }
    }
    if (multiple) storage_kernel_context_leave(&saved);
    if (result) return storage_read_failure(result);
    if (length) *length = done;
    return 0;
}
/** @brief Enumerate the selected provider's actual retained directory.
 * @param volume Borrowed selected/pinned instance. @param node Actual directory.
 * @param cursor Required opaque position. @param entry Required metadata output.
 * @param mount_flags Current attachment/shared flags for this access only.
 * @return One entry, zero EOF or negative native errno. Execution ownership
 * required; no graph/module lock spans native I/O, no retained output pointer.
 */
static int iso_native_readdir(struct storage_volume *volume,const struct storage_node *node,uint64_t *cursor,
                                     struct reliefos_dir_entry *entry,uint64_t mount_flags)
{
    (void)volume;(void)mount_flags;
    int rc=iso9660_iter_dir_entry(node->first_cluster,(uint32_t)node->size,*cursor,entry);
    if(!rc){++*cursor;return 1;}return rc==-ENOENT ? 0 : rc;
}
/** @brief Report capacity/identity from the selected native filesystem.
 * @param volume Borrowed selected/pinned instance. @param value Required output
 * initialized with generic flags/name limit/device identity by the caller.
 * @return Zero or native metadata/I/O errno. Execution ownership required;
 * no graph/module lock spans bitmap/group reads, output unspecified on error.
 */
static int iso_native_statfs(struct storage_volume *volume,struct linux_statfs_abi *value)
{
    value->f_type = 0x9660;
    value->f_bsize = volume->iso_block_size;
    value->f_blocks = volume->iso_sector_count;
    value->f_flags |= LINUX_ST_RDONLY;
    return 0;
}
const struct storage_filesystem_ops storage_iso_ops={
    .flags=STORAGE_FS_READONLY|STORAGE_FS_LOOKUP_EPOCH,
    .statfs=iso_native_statfs,
    .name="iso9660",
    .owner=THIS_MODULE,
    .mount=iso_native_mount,
    .read=iso_native_read,
    .readdir=iso_native_readdir,
    .root=iso_native_root,
    .lookup=iso_native_lookup
};
