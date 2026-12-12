#include "internal.h"

/**
 * @brief Validates all populated GPT entries and rejects overlapping ranges.
 * @param table Loaded GPT table metadata.
 * @return Zero on success or a negative errno-style storage error.
 */
int disk_gpt_entries_valid(const struct disk_gpt_table *table)
{
    const struct gpt_entry *entries = (const struct gpt_entry *)(const void *)storage_cluster_buf;
    if (!table || !entries) {
        return -22;
    }
    for (uint32_t i = 0; i < table->primary.partition_entry_count; ++i) {
        const struct gpt_entry *entry = &entries[i];
        if (!disk_gpt_entry_used(entry)) {
            continue;
        }
        if (entry->first_lba < table->primary.first_usable_lba ||
            disk_gpt_guid_empty(entry->unique_guid) ||
            entry->last_lba < entry->first_lba ||
            entry->last_lba > table->primary.last_usable_lba) {
            return -22;
        }
        for (uint32_t j = 0; j < i; ++j) {
            const struct gpt_entry *other = &entries[j];
            if (disk_gpt_entry_used(other) &&
                !(entry->last_lba < other->first_lba || entry->first_lba > other->last_lba)) {
                return -22;
            }
        }
    }
    return 0;
}

/**
 * @brief Detects the filesystem superblock at a GPT partition start.
 * @param disk Prepared block-disk state.
 * @param entry Validated GPT partition entry.
 * @param out_filesystem Receives a RELIEFOS_DISK_FILESYSTEM value.
 * @return Zero when probing completed, including an unknown filesystem; a
 *         negative storage error when the partition could not be read.
 */
int disk_partition_filesystem(struct install_disk_state *disk,
                                     const struct gpt_entry *entry,
                                     uint32_t *out_filesystem)
{
    uint64_t sectors;
    int ret;
    if (!disk || !entry || !out_filesystem || entry->last_lba < entry->first_lba) {
        return -22;
    }
    *out_filesystem = RELIEFOS_DISK_FILESYSTEM_UNKNOWN;
    sectors = entry->last_lba - entry->first_lba + 1u;
    ret = disk_read_partition_blocks(disk, entry->first_lba, 1u, storage_scratch);
    if (ret < 0) {
        return ret;
    }
    if (storage_scratch[510] == 0x55 && storage_scratch[511] == 0xaa &&
        storage_memcmp(storage_scratch + 82u, "FAT32   ", 8u) == 0) {
        *out_filesystem = RELIEFOS_DISK_FILESYSTEM_FAT32;
        return 0;
    }
    if (storage_scratch[510] == 0x55 && storage_scratch[511] == 0xaa &&
        storage_memcmp(storage_scratch + 3u, "EXFAT   ", 8u) == 0 &&
        storage_scratch[108u] == 9u && storage_scratch[110u] == 1u) {
        *out_filesystem = RELIEFOS_DISK_FILESYSTEM_EXFAT;
        return 0;
    }
    if (storage_memcmp(storage_scratch,"hsqs",4)==0) {
        *out_filesystem=RELIEFOS_DISK_FILESYSTEM_SQUASHFS;
        return 0;
    }
    uint32_t logical = disk_logical_block_size(disk);
    uint32_t block = 1024u / logical, offset = 1024u % logical;
    if (sectors > block) {
        if (block) {
            ret = disk_read_partition_blocks(disk, entry->first_lba + block, 1u, storage_scratch);
            if (ret < 0) return ret;
        }
        const struct ext2_superblock *super =
            (const struct ext2_superblock *)(const void *)(storage_scratch + offset);
        if (super->magic == EXT2_SUPER_MAGIC) {
            enum storage_ext_format format = storage_ext_detect_format(super->feature_compat,
                super->feature_incompat, super->feature_ro_compat);
            *out_filesystem = format == STORAGE_EXT_FORMAT_EXT4 ? RELIEFOS_DISK_FILESYSTEM_EXT4 :
                format == STORAGE_EXT_FORMAT_EXT3 ? RELIEFOS_DISK_FILESYSTEM_EXT3 : RELIEFOS_DISK_FILESYSTEM_EXT2;
        }
    }
    return 0;
}
