#include <reliefnt/export.h>
#include "../core/storage_internal.h"

uint32_t storage_crc32(const void *data, uint32_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0xffffffffu;
    for (uint32_t i = 0; i < len; ++i) {
        crc ^= p[i];
        for (uint32_t bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
        }
    }
    return ~crc;
}

/**
 * @brief Write a raw installer extent in bounded native transport batches.
 * @param disk Required present inventory record, stable for the complete transaction.
 * @param lba First native logical block.
 * @param sector_count Complete sector count; zero performs no device write.
 * @param buffer Required readable kernel extent of sector_count native blocks.
 * @return Zero after every batch succeeds, otherwise the first validation or transport errno; earlier batches may already be written.
 * @par Context
 * Caller holds storage execution ownership; shared volume/cache state must remain selected and live throughout the call. Invalidates shared caches and latches mutation before I/O. The provider token is held for each batch; caller owns outer disk/format exclusion.
 */
int install_write_sectors(struct install_disk_state *disk, uint64_t lba,
                                 uint32_t sector_count, const void *buffer)
{
    const uint8_t *src = (const uint8_t *)buffer;
    if (!disk || !disk->present || !buffer) {
        return -22;
    }
    /* Installer formatting is also a filesystem mutation: do not make its
     * multi-sector GPT/FAT update replayable after an async yield. */
    storage_begin_mutation();
    storage_cache_invalidate();
    while (sector_count) {
        uint32_t chunk = min_u32(sector_count, STORAGE_WRITE_MAX_SECTORS);
        int ret = storage_write_install_disk(disk, lba, chunk, src);
        if (ret < 0) {
            return ret;
        }
        lba += chunk;
        sector_count -= chunk;
        src += (size_t)chunk * disk_logical_block_size(disk);
    }
    return 0;
}

/**
 * @brief Reads sectors directly from a managed block disk.
 * @param disk Managed AHCI, IDE/PATA, or NVMe disk state.
 * @param lba First sector to read.
 * @param sector_count Number of sectors to read.
 * @param buffer Destination buffer.
 * @return Zero on success or a negative storage error.
 */
int install_read_sectors(struct install_disk_state *disk, uint64_t lba,
                                uint32_t sector_count, void *buffer)
{
    if (!disk || !disk->present || !buffer) return -22;
    return sector_count ? storage_read_install_disk(disk, lba, sector_count, buffer) : 0;
}

/**
 * @brief Zero a raw installer extent through the common write path.
 * @param disk Borrowed present disk inventory record, stable for the transaction.
 * @param lba First native logical block.
 * @param sector_count Number of sectors; zero is a no-op.
 * @return Zero after all batches are cleared or the first write errno; partial completion is possible.
 * @par Context
 * Caller holds storage execution ownership; shared volume/cache state must remain selected and live throughout the call. Uses the shared scratch buffer, advances mutation state and invalidates caches before native writes.
 */
int install_clear_sectors(struct install_disk_state *disk, uint64_t lba,
                                 uint64_t sector_count)
{
    if (!disk || disk_logical_block_size(disk) > sizeof(storage_scratch)) return -22;
    size_t stage = sizeof(storage_scratch) / disk_logical_block_size(disk);
    storage_memzero(storage_scratch, sizeof(storage_scratch));
    while (sector_count) {
        uint32_t chunk = (uint32_t)min_u64(sector_count, stage);
        int ret = install_write_sectors(disk, lba, chunk, storage_scratch);
        if (ret < 0) {
            return ret;
        }
        lba += chunk;
        sector_count -= chunk;
    }
    return 0;
}

EXPORT_SYMBOL(install_clear_sectors);
EXPORT_SYMBOL(install_write_sectors);
