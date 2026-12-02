/* SPDX-License-Identifier: Apache-2.0 */
#include "../../block/core/storage_internal.h"
#include "internal.h"

/** @brief Find a FAT32 layout with the largest permissible clusters up to 4 KiB.
 * @param total Total sectors in the new filesystem.
 * @param reserved Sectors before the first FAT.
 * @param copies Number of mirrored FATs.
 * @param fat_size Output sectors per FAT.
 * @param clusters Output number of data clusters, including the root.
 * @return Sectors per cluster, or zero if the extent cannot be FAT32.
 */
static uint32_t install_fat32_layout(uint32_t total, uint32_t reserved, uint32_t copies,
                                    uint32_t *fat_size, uint32_t *clusters)
{
    const uint32_t entries_per_sector = SECTOR_SIZE / sizeof(uint32_t);
    if (total <= reserved) return 0;
    for (uint32_t spc = 4096 / SECTOR_SIZE; spc; spc >>= 1) {
        /* Solve floor((total-reserved-copies*fat)/spc)+2 <= entries*fat
         * directly. Iterating in both directions around a rounding boundary
         * can oscillate and leave the final data count and FAT size out of sync. */
        uint32_t divisor = copies + entries_per_sector * spc;
        uint32_t fat = ((uint64_t)(total - reserved) + spc + divisor) / divisor;
        uint32_t overhead = reserved + copies * fat;
        if (total <= overhead) continue;
        uint32_t count = (total - overhead) / spc;
        /* FAT type is determined by data cluster count, not the BPB label.
         * Cluster numbers start at 2 and must not enter the reserved range. */
        if (count < 65525u || count > 0x0fffffeeu) continue;
        *fat_size = fat;
        *clusters = count;
        return spc;
    }
    return 0;
}

/** @brief Write native FAT32 metadata into an authorized unmounted extent.
 * @param disk Borrowed managed target disk. @param start_lba First validated sector.
 * @param sector_count Validated extent length in 512-byte sectors.
 * @return Zero or layout/I/O errno. Execution ownership and admitted filesystem
 * provider pin required across all writes; no graph/module lock or queued work.
 */
int install_format_fat32(struct install_disk_state *disk, uint64_t start_lba,
                                uint64_t sector_count)
{
    const uint32_t reserved = 32;
    const uint32_t fat_count = 2;
    uint32_t total_sectors;
    uint32_t sectors_per_cluster, fat_size, data_start, clusters;
    if (!disk || sector_count > 0xffffffffULL || sector_count < 65536ULL) {
        return -28;
    }
    total_sectors = (uint32_t)sector_count;
    sectors_per_cluster = install_fat32_layout(total_sectors, reserved, fat_count,
                                               &fat_size, &clusters);
    if (!sectors_per_cluster) return -28;
    data_start = reserved + fat_count * fat_size;

    int ret = install_clear_sectors(disk, start_lba, (uint64_t)data_start + sectors_per_cluster);
    if (ret < 0) {
        return ret;
    }

    storage_memzero(storage_scratch, SECTOR_SIZE);
    struct fat32_bpb *bpb = (struct fat32_bpb *)(void *)storage_scratch;
    bpb->jump[0] = 0xeb;
    bpb->jump[1] = 0x58;
    bpb->jump[2] = 0x90;
    storage_memcpy(bpb->oem, "RELIEFOS", 8);
    bpb->bytes_per_sector = SECTOR_SIZE;
    bpb->sectors_per_cluster = (uint8_t)sectors_per_cluster;
    bpb->reserved_sector_count = reserved;
    bpb->fat_count = fat_count;
    bpb->root_entry_count = 0;
    bpb->total_sectors16 = 0;
    bpb->media = 0xf8;
    bpb->fat_size16 = 0;
    bpb->sectors_per_track = 63;
    bpb->head_count = 255;
    bpb->hidden_sectors = (uint32_t)start_lba;
    bpb->total_sectors32 = total_sectors;
    bpb->fat_size32 = fat_size;
    bpb->root_cluster = 2;
    bpb->fs_info = 1;
    bpb->backup_boot_sector = 6;
    bpb->drive_number = 0x80;
    bpb->boot_signature = 0x29;
    bpb->volume_id = 0x4c454f34u;
    storage_memcpy(bpb->volume_label, "RELIEFOS   ", 11);
    storage_memcpy(bpb->fs_type, "FAT32   ", 8);
    storage_scratch[510] = 0x55;
    storage_scratch[511] = 0xaa;
    ret = install_write_sectors(disk, start_lba, 1, storage_scratch);
    if (ret < 0) {
        return ret;
    }
    ret = install_write_sectors(disk, start_lba + 6, 1, storage_scratch);
    if (ret < 0) {
        return ret;
    }

    storage_memzero(storage_scratch, SECTOR_SIZE);
    storage_put_u32(storage_scratch + 0, 0x41615252u);
    storage_put_u32(storage_scratch + 484, 0x61417272u);
    storage_put_u32(storage_scratch + 488, clusters - 1u);
    storage_put_u32(storage_scratch + 492, 3u);
    storage_put_u32(storage_scratch + 508, 0xaa550000u);
    ret = install_write_sectors(disk, start_lba + 1, 1, storage_scratch);
    if (ret < 0) {
        return ret;
    }
    ret = install_write_sectors(disk, start_lba + 7, 1, storage_scratch);
    if (ret < 0) {
        return ret;
    }

    for (uint32_t fat = 0; fat < fat_count; ++fat) {
        uint64_t fat_lba = start_lba + reserved + (uint64_t)fat * fat_size;
        storage_memzero(storage_scratch, SECTOR_SIZE);
        storage_put_u32(storage_scratch + 0, 0x0ffffff8u);
        storage_put_u32(storage_scratch + 4, 0xffffffffu);
        storage_put_u32(storage_scratch + 8, FAT32_EOC);
        ret = install_write_sectors(disk, fat_lba, 1, storage_scratch);
        if (ret < 0) {
            return ret;
        }
    }

    /* FAT32 stores the volume label both in the BPB and as a root-directory
     * entry.  Writing both prevents standard repair tools from discarding the
     * label during their consistency pass. */
    storage_memzero(storage_scratch, SECTOR_SIZE);
    {
        struct fat32_dirent *label = (struct fat32_dirent *)(void *)storage_scratch;
        storage_memcpy(label->name, "RELIEFOS   ", sizeof(label->name));
        label->attr = FAT32_ATTR_VOLUME;
    }
    return install_write_sectors(disk, start_lba + data_start, 1u, storage_scratch);
}
