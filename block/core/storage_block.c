/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/export.h>
#include <reliefnt/storage_cache.h>
#include <reliefnt/storage_context.h>
#include "storage_internal.h"
#include <linux/errno.h>

/* One physical logical block used only by the 512-byte filesystem adapter,
 * serialized with native I/O. Never retain this buffer across a syscall yield. */
static uint8_t logical_scratch[STORAGE_MAX_LOGICAL_BLOCK] __attribute__((aligned(4096)));

enum storage_transfer_kind { STORAGE_READ, STORAGE_RAW_WRITE, STORAGE_NATIVE_WRITE };

/* Caller owns transport exclusion and has validated the entire native extent. */
static int transfer_locked(const struct block_device_ref *ref, const struct block_device_info *info,
                           uint64_t lba, uint32_t count, void *buffer,
                           enum storage_transfer_kind kind)
{
    while (count) {
        uint32_t chunk = count < info->max_blocks ? count : info->max_blocks;
        int rc;
        if (kind == STORAGE_READ) rc = block_device_read(ref, lba, chunk, buffer);
        else if (kind == STORAGE_NATIVE_WRITE) rc = block_device_write_native(ref, lba, chunk, buffer);
        else rc = block_device_write(ref, lba, chunk, buffer);
        if (rc) return rc;
        count -= chunk;
        lba += chunk;
        buffer = (uint8_t *)buffer + (size_t)chunk * info->block_size;
    }
    return 0;
}

/* Single-command reads may unwind for replay; larger reads cannot retain a
 * completed prefix. Keep each mutation or multi-command read synchronous. */
static int storage_transfer_blocks(const struct block_device_ref *ref, const struct block_device_info *info,
                                   uint64_t lba, uint32_t count, void *buffer,
                                   enum storage_transfer_kind kind)
{
    if (!buffer || !count || lba >= info->blocks || count > info->blocks - lba) return -EINVAL;
    bool synchronous = kind != STORAGE_READ || count > info->max_blocks;
    struct storage_io_context saved;
    if (synchronous) storage_kernel_context_enter(&saved);
    kernel_spin_lock(&storage_transport_lock);
    int rc = transfer_locked(ref, info, lba, count, buffer, kind);
    kernel_spin_unlock(&storage_transport_lock);
    if (synchronous) storage_kernel_context_leave(&saved);
    return rc;
}

/* Map filesystem sectors to native transport blocks without advertising an
 * emulated disk geometry. Edge writes preserve adjacent sectors, and the
 * transport lock spans the whole read-modify-write, including cache eviction. */
static int storage_transfer_sectors(const struct block_device_ref *ref, uint64_t lba,
                                    uint32_t count, void *buffer, enum storage_transfer_kind kind)
{
    struct block_device_info info;
    int rc = block_device_info(ref, &info);
    if (rc) return rc;
    if (info.block_size < SECTOR_SIZE || info.block_size > STORAGE_MAX_LOGICAL_BLOCK)
        return -EOPNOTSUPP;
    uint32_t factor = info.block_size / SECTOR_SIZE;
    if (info.blocks > UINT64_MAX / factor) return -EOVERFLOW;
    uint64_t total = info.blocks * factor;
    if (lba >= total || count > total - lba) return -EINVAL;
    if (kind != STORAGE_READ && (info.flags & BLOCK_DEVICE_READ_ONLY)) return -EROFS;
    if (!(lba % factor) && !(count % factor))
        return storage_transfer_blocks(ref, &info, lba / factor, count / factor, buffer, kind);

    struct storage_io_context saved;
    storage_kernel_context_enter(&saved);
    kernel_spin_lock(&storage_transport_lock);
    uint8_t *data = buffer;
    while (count) {
        uint32_t offset = lba % factor;
        uint32_t sectors;
        if (!offset && count >= factor) {
            uint32_t blocks = count / factor;
            rc = transfer_locked(ref, &info, lba / factor, blocks, data, kind);
            sectors = blocks * factor;
        } else {
            sectors = count < factor - offset ? count : factor - offset;
            rc = block_device_read(ref, lba / factor, 1, logical_scratch);
            if (rc) break;
            uint8_t *edge = logical_scratch + offset * SECTOR_SIZE;
            if (kind != STORAGE_READ) {
                __builtin_memcpy(edge, data, sectors * SECTOR_SIZE);
                rc = transfer_locked(ref, &info, lba / factor, 1, logical_scratch, kind);
            } else __builtin_memcpy(data, edge, sectors * SECTOR_SIZE);
        }
        if (rc) break;
        lba += sectors;
        count -= sectors;
        data += (size_t)sectors * SECTOR_SIZE;
    }
    kernel_spin_unlock(&storage_transport_lock);
    storage_kernel_context_leave(&saved);
    return rc;
}

/** @brief Read 512-byte physical sectors from an owned disk or reserved RAM image.
 * @param volume Stable volume retaining device ownership, required.
 * @param lba First sector. @param sector_count Nonzero complete sectors.
 * @param buffer Current writable kernel extent sector_count*512 bytes.
 * @return Zero or negative bounds/transport errno. -EAGAIN is preserved for
 * a single native request; larger extents complete in scoped synchronous context.
 * Execution ownership required; DMA always belongs to the native provider.
 */
int storage_read_device(const struct storage_volume *volume,uint64_t lba,uint32_t sector_count,void *buffer)
{
    if(!volume || !buffer || !sector_count)return -EINVAL;
    int rc = storage_transfer_sectors(&volume->device_ref, lba, sector_count, buffer, STORAGE_READ);
    if(rc<0 && rc!=-RELIEFOS_EAGAIN)
        console_error("[storage] device read failed volume=%u kind=%u transport=%u lba=%llu sectors=%u ret=%d\n",
            volume->volume_id,volume->kind,volume->transport,(unsigned long long)lba,sector_count,rc);
    return rc;
}

/** @brief Invalidate aliases before writing physical sectors through owned transport.
 * @param volume Stable volume retaining device ownership, required.
 * @param lba First sector. @param sector_count Nonzero complete sectors.
 * @param buffer Current readable kernel extent sector_count*512 bytes.
 * @return Zero or negative bounds/RO/transport errno; partial hardware failure is
 * never advertised as complete. Execution ownership; mutations are synchronous
 * under the existing syscall replay policy, no registry lock spans hardware.
 */
int storage_write_device(const struct storage_volume *volume,uint64_t lba,uint32_t sector_count,const void *buffer)
{
    if(!volume || !buffer || !sector_count)return -EINVAL;
    storage_filesystem_cache_event(volume,lba,sector_count);
    enum storage_transfer_kind kind = storage_filesystem_is_ext(volume) &&
        volume->volume_id < STORAGE_MAX_VOLUMES &&
        &g_volumes[volume->volume_id] == volume ? STORAGE_NATIVE_WRITE : STORAGE_RAW_WRITE;
    return storage_transfer_sectors(&volume->device_ref, lba, sector_count, (void *)buffer, kind);
}

/* Partition tables and raw byte access use native LBAs, unlike filesystems. */
static int transfer_install_disk(const struct install_disk_state *disk, uint64_t lba,
                                 uint32_t count, void *buffer, bool write)
{
    if (!disk || !disk->present) return -EINVAL;
    struct block_device_ref ref = {0};
    struct block_device_info info;
    int rc = block_device_get(disk->device, &ref);
    if (!rc) rc = block_device_info(&ref, &info);
    if (!rc) rc = storage_transfer_blocks(&ref, &info, lba, count, buffer,
                                           write ? STORAGE_RAW_WRITE : STORAGE_READ);
    block_device_put(&ref);
    return rc;
}

int storage_read_install_disk(const struct install_disk_state *disk, uint64_t lba,
                              uint32_t blocks, void *buffer)
{
    return transfer_install_disk(disk, lba, blocks, buffer, false);
}

int storage_write_install_disk(const struct install_disk_state *disk, uint64_t lba,
                               uint32_t blocks, const void *buffer)
{
    return transfer_install_disk(disk, lba, blocks, (void *)buffer, true);
}

/**
 * @brief Read physical sectors through the currently selected volume token.
 * @param lba First physical 512-byte sector.
 * @param sector_count Nonzero complete sector count.
 * @param buffer Writable kernel extent of sector_count times 512 bytes, stable throughout I/O.
 * @return Zero or negative bounds/transport errno. Single-native-request reads
 * preserve resumable -EAGAIN; larger extents use scoped synchronous context.
 * @par Context
 * Caller holds storage execution ownership; shared volume/cache state must remain selected and live throughout the call. Uses the registered device and transport exclusion; no raw RAM backing or ownership transfer.
 */
int storage_read_sectors(uint64_t lba, uint32_t sector_count, void *buffer)
{
    return storage_read_device(&g_storage, lba, sector_count, buffer);
}

/** @brief Read validated optical logical blocks through an owned block provider.
 * @param lba First 2048-byte optical block. @param block_count Nonzero blocks.
 * @param buffer Current writable extent block_count*2048 bytes.
 * @return Zero or native bounds/transport errno. Single-native-request reads
 * preserve resumable -EAGAIN; larger extents use scoped synchronous context.
 * Caller owns selected volume/execution context; the held block reference
 * supports ISO modules loaded after the independent optical device was probed.
 */
int storage_read_iso_blocks(uint64_t lba,uint32_t block_count,void *buffer)
{
    if(!buffer || !block_count || g_storage.filesystem!=STORAGE_FILESYSTEM_ISO9660)return -EINVAL;
    if(g_storage.iso_sector_count && (lba>=g_storage.iso_sector_count || block_count>g_storage.iso_sector_count-lba))return -EIO;
    struct block_device_info info;int rc=block_device_info(&g_storage.device_ref,&info);
    if (rc) return rc;
    if (info.block_size > ISO9660_BLOCK_SIZE || ISO9660_BLOCK_SIZE % info.block_size)
        return -EOPNOTSUPP;
    uint32_t ratio = ISO9660_BLOCK_SIZE / info.block_size;
    if (lba > UINT64_MAX / ratio || block_count > UINT32_MAX / ratio)
        return -EOVERFLOW;
    return storage_transfer_blocks(&g_storage.device_ref, &info, lba * ratio,
                                   block_count * ratio, buffer, STORAGE_READ);
}

/** @brief Write selected-volume sectors using the registered native batch limit.
 * @param lba First physical sector. @param sector_count Complete sector extent.
 * @param buffer Current readable sector_count*512 kernel bytes.
 * @return Zero or native errno; never replays a partly accepted mutation after
 * EAGAIN. Execution ownership; cache invalidation precedes all device writes,
 * provider/code and current buffer remain pinned through each synchronous step.
 */
int storage_write_sectors(uint64_t lba, uint32_t sector_count, const void *buffer)
{
    const uint8_t *src = (const uint8_t *)buffer;
    /* From this point the caller may have changed filesystem metadata.  Do
     * not return EAGAIN and replay a partially completed mutation. */
    storage_begin_mutation();
    storage_sector_cache_invalidate();
    struct block_device_info info;int rc=block_device_info(&g_storage.device_ref,&info);
    if(rc)return rc;
    uint32_t limit = info.block_size == SECTOR_SIZE ? info.max_blocks : STORAGE_WRITE_MAX_SECTORS;
    while (sector_count) {
        uint32_t chunk = min_u32(sector_count,limit);
        int ret = storage_write_device(&g_storage, lba, chunk, src);
        if (ret < 0 && chunk > 1u && g_storage.transport != STORAGE_TRANSPORT_VIRTIO) {
            /* A few virtual AHCI implementations occasionally fail a
             * multi-sector DMA command even though the media is healthy.
             * Retry the same idempotent payload one sector at a time so a
             * filesystem transaction is not abandoned after a transient
             * controller error. */
            console_warn("[reliefnt] storage write batch fallback lba=%llu sectors=%u ret=%d\n",
                           (unsigned long long)lba, chunk, ret);
            ret = 0;
            for (uint32_t i = 0; i < chunk; ++i) {
                int one = storage_write_device(&g_storage, lba + i, 1u,
                                               src + (size_t)i * SECTOR_SIZE);
                if (one < 0) {
                    ret = one;
                    break;
                }
            }
        }
        if (ret < 0) {
            return ret;
        }
        lba += chunk;
        sector_count -= chunk;
        src += chunk * SECTOR_SIZE;
    }
    return 0;
}

/* Native filesystem modules share this core-owned interface; CRC/release
 * checks bind it to the exact kernel, without a stable cross-release API. */
EXPORT_SYMBOL(storage_read_device);
EXPORT_SYMBOL(storage_read_iso_blocks);
EXPORT_SYMBOL(storage_read_sectors);
EXPORT_SYMBOL(storage_write_device);
EXPORT_SYMBOL(storage_write_sectors);
