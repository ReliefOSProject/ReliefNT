#ifndef RELIEFNT_BLOCK_PARTITION_STORAGE_DISK_C_INTERNAL_H
#define RELIEFNT_BLOCK_PARTITION_STORAGE_DISK_C_INTERNAL_H

#include "../core/storage_internal.h"
struct disk_gpt_table {
    struct gpt_header primary;
    struct gpt_header backup;
    uint32_t table_bytes;
    uint32_t table_sectors;
};






struct disk_block_partition_range {
    uint64_t first_lba;
    uint64_t sector_count;
    uint8_t present;
    uint8_t unique_guid[16];
};

struct disk_block_partition_cache {
    uint64_t disk_sectors;
    struct disk_block_partition_range entries[RELIEFOS_DISK_MAX_PARTITIONS];
    int32_t status;
    uint8_t valid;
    uint8_t mbr;
};

/** @brief Resolve one GPT or DOS partition into a validated filesystem extent.
 * @param disk_id Stable inventory slot. @param disk Held native disk context.
 * @param sectors Actual512-byte sector count. @param index Zero-based Linux slot.
 * @param entry Required snapshot; MBR extents carry no fabricated unique GUID.
 * @return Zero or negative parse/lookup/I/O errno. Execution/storage ownership;
 * no graph lock spans metadata reads and no cache pointer escapes.
 */
int disk_partition_read_entry(uint32_t disk_id,struct install_disk_state *disk,
                               uint64_t sectors,uint32_t index,struct gpt_entry *entry);





/* Disk IDs are assigned during every storage probe.  Never carry partition
 * ranges (or a previous probe's error) across that reassignment. */




void disk_block_cache_invalidate(uint32_t disk_id);

void storage_disk_block_cache_reset(void);

void disk_block_cache_invalidate_disk(const struct install_disk_state *disk);

/**
 * @brief Checks whether a GPT GUID is all zeroes.
 * @param guid GPT type or unique GUID.
 * @return Nonzero when the GUID denotes an unused entry.
 */
int disk_gpt_guid_empty(const uint8_t guid[16]);

/**
 * @brief Tests whether a GPT entry is allocated.
 * @param entry GPT partition entry to inspect.
 * @return Nonzero if the entry has a type GUID.
 */
int disk_gpt_entry_used(const struct gpt_entry *entry);

/**
 * @brief Prepares a block disk for a synchronous disk-management operation.
 * @param disk_id Detected AHCI, IDE/PATA, or NVMe disk index.
 * @param out_disk Receives the selected block-disk state.
 * @param out_sector_count Receives the total disk sectors.
 * @return Zero on success or a negative errno-style storage error.
 */
int disk_manage_prepare(uint32_t disk_id, struct install_disk_state **out_disk,
                               uint64_t *out_sector_count);

/**
 * @brief Reads and validates both GPT headers and the primary partition table.
 * @param disk Prepared block-disk state.
 * @param sector_count Total number of disk sectors.
 * @param out_table Receives validated GPT header metadata.
 * @return Zero on success or a negative errno-style storage error.
 */
int disk_gpt_load(struct install_disk_state *disk, uint64_t sector_count,
                         struct disk_gpt_table *out_table);

/* Read a prepared disk's native blocks while preserving multi-header replay. */
int disk_read_partition_blocks(struct install_disk_state *disk,uint64_t lba,
                               uint32_t blocks,void *buffer);

int storage_disk_block_info(uint32_t disk_id, int32_t partition_index,
                            uint64_t *out_first_lba, uint64_t *out_sector_count);

int storage_sync_disk(uint32_t disk_id);

/** @brief Return a validated GPT partition UUID; caller holds the storage lock.
 * @param disk_id Published disk index.
 * @param partition_index Zero-based GPT slot.
 * @param uuid Output buffer of at least 37 bytes, including NUL.
 * @return Zero or negative errno; no UUID is fabricated for non-GPT disks.
 */
int storage_disk_partition_uuid(uint32_t disk_id, uint32_t partition_index, char uuid[37]);

int storage_disk_block_read(uint32_t disk_id, int32_t partition_index,
                            uint64_t offset, void *buffer, uint32_t length,
                            uint32_t *out_read);

int storage_disk_block_write(uint32_t disk_id, int32_t partition_index,
                             uint64_t offset, const void *buffer, uint32_t length,
                             uint32_t *out_written);

/**
 * @brief Validates all populated GPT entries and rejects overlapping ranges.
 * @param table Loaded GPT table metadata.
 * @return Zero on success or a negative errno-style storage error.
 */
int disk_gpt_entries_valid(const struct disk_gpt_table *table);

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
                                     uint32_t *out_filesystem);

/**
 * @brief Checks whether a runtime data mount belongs to a block disk.
 * @param disk_id Block-disk identifier to test.
 * @return Nonzero when a dynamic data mount references @p disk_id.
 */
int storage_disk_has_data_mount(uint32_t disk_id);



#endif
