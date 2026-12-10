/* SPDX-License-Identifier: Apache-2.0 */
#include "../core/storage_internal.h"
#include <linux/errno.h>
#include <reliefnt/console.h>
#include <reliefnt/efi_fs.h>
#include <reliefnt/platform.h>
#include <reliefnt/power.h>
#include <reliefnt/storage_context.h>
#include <reliefnt/ventoy.h>
#include <reliefnt/workqueue.h>

#define VENTOY_MAP_MAX_BYTES (1024u * 1024u)
#define VENTOY_WAIT_TICKS (20u * RELIEFNT_TICK_HZ)
#define VENTOY_ISO_BATCH 32u
#define ISO_VD_FIRST_BLOCK 16u
#define ISO_SECTORS_PER_BLOCK (ISO9660_BLOCK_SIZE / SECTOR_SIZE)
#define EFI_VARIABLE_BOOT_AND_RUNTIME_ACCESS 6u

/* Ventoy v1.1.19: the 512-byte OS parameter block and its little-endian
 * image-location records. VTOY embeds both after the 36-byte ACPI header.
 * VentoyOsParam carries the location's physical address instead. */
struct ventoy_params {
    uint8_t guid[16], checksum, disk_guid[16];
    uint64_t disk_bytes;
    uint16_t partition_index, partition_type;
    char image_path[384];
    uint64_t image_bytes, location_address;
    uint32_t location_bytes;
    uint8_t break_level, debug_level, chain_type, iso_format, flags[28];
    uint8_t disk_signature[4], reserved[27];
} __attribute__((packed));

struct ventoy_region {
    uint32_t sectors, first;
    uint64_t disk_first;
} __attribute__((packed));

struct ventoy_location {
    uint8_t guid[16];
    uint32_t image_sector_bytes, disk_sector_bytes, region_count;
    struct ventoy_region regions[];
} __attribute__((packed));

_Static_assert(sizeof(struct ventoy_params) == 512, "Ventoy OS parameter layout");
_Static_assert(sizeof(struct ventoy_location) == 28, "Ventoy location layout");
_Static_assert(sizeof(struct ventoy_region) == 16, "Ventoy region layout");
static const uint8_t ventoy_guid[16] = "  www.ventoy.net";

/* Early firmware addresses are borrowed. Keep only the validated map in the
 * kernel image so reclaiming firmware memory cannot invalidate any extent. */
static struct ventoy_params boot_params;
static union {
    struct ventoy_location location;
    uint8_t bytes[VENTOY_MAP_MAX_BYTES];
} boot_map;
static uint64_t boot_disk_device;
static uint64_t boot_disk_sequence;
static uint32_t boot_disk_max_blocks;
static uint64_t probe_deadline;
static uint64_t optical_device;
static struct block_device_registration optical;

/** @brief Bound the OS parameter block before using any extent metadata. */
static bool valid_params(const struct ventoy_params *params)
{
    uint8_t checksum = 0;
    const uint8_t *bytes = (const void *)params;
    for (size_t i = 0; i < sizeof(*params); ++i)
        checksum += bytes[i];
    return !checksum && !__builtin_memcmp(params->guid, ventoy_guid, sizeof(ventoy_guid)) &&
           params->chain_type == 0 && params->iso_format == 0 &&
           params->image_bytes >= (ISO_VD_FIRST_BLOCK + 1u) * ISO9660_BLOCK_SIZE &&
           params->image_bytes % ISO9660_BLOCK_SIZE == 0 &&
           params->disk_bytes >= params->image_bytes && params->disk_bytes % SECTOR_SIZE == 0 &&
           params->location_bytes >= sizeof(struct ventoy_location) + sizeof(struct ventoy_region) &&
           params->location_bytes <= sizeof(boot_map.bytes);
}

/** @brief Require complete, ordered coverage of the ISO within the backing disk. */
static bool valid_location(const struct ventoy_params *params,
                           const struct ventoy_location *location)
{
    uint32_t unit = location->image_sector_bytes;
    if (__builtin_memcmp(location->guid, ventoy_guid, sizeof(ventoy_guid)) ||
        location->disk_sector_bytes != SECTOR_SIZE ||
        (unit != SECTOR_SIZE && unit != ISO9660_BLOCK_SIZE) ||
        params->location_bytes != sizeof(*location) +
                                  (uint64_t)location->region_count * sizeof(struct ventoy_region))
        return false;

    uint64_t image_sectors = params->image_bytes / unit;
    uint64_t disk_sectors = params->disk_bytes / SECTOR_SIZE;
    uint64_t expected = 0;
    for (uint32_t i = 0; i < location->region_count; ++i) {
        const struct ventoy_region *region = &location->regions[i];
        uint64_t span = (uint64_t)region->sectors * (unit / SECTOR_SIZE);
        if (region->first != expected || !span || region->sectors > image_sectors - expected ||
            !region->disk_first || region->disk_first >= disk_sectors ||
            span > disk_sectors - region->disk_first)
            return false;
        expected += region->sectors;
    }
    return expected == image_sectors;
}

/** @brief Retain the verified mapping for normal task-context storage access. */
static void capture_map(const struct ventoy_params *params,
                        const struct ventoy_location *location, const char *source)
{
    if (!location || !valid_location(params, location)) {
        console_warn("[ventoy] invalid %s image location\n", source);
        return;
    }
    __builtin_memcpy(boot_map.bytes, location, params->location_bytes);
    boot_params = *params;
    console_info("[ventoy] using %s handoff: image_bytes=%llu regions=%u\n", source,
                 (unsigned long long)params->image_bytes, location->region_count);
}

/** @brief Snapshot the transient Ventoy variable and its descriptor-proven map. */
void ventoy_boot_media_capture_efi(const struct boot_info *boot)
{
    static const uint16_t name[] = u"VentoyOsParam";
    struct ventoy_params params;
    uint64_t size = sizeof(params);
    uint32_t attributes = 0;
    int rc = efi_boot_get_variable(boot->efi_system_table, name, ventoy_guid, &params,
                                   &size, &attributes);
    if (rc) return;
    if (size != sizeof(params) || attributes != EFI_VARIABLE_BOOT_AND_RUNTIME_ACCESS ||
        !valid_params(&params) ||
        !params.location_address || params.location_address % 4096u) {
        console_warn("[ventoy] invalid EFI OS parameter block\n");
        return;
    }
    const void *location = platform_efi_runtime_data(boot, params.location_address,
                                                     params.location_bytes);
    capture_map(&params, location, "EFI");
}

/** @brief Read the verified VTOY table from the boot loader's ACPI root. */
void ventoy_boot_media_capture_acpi(void)
{
    if (boot_params.image_bytes) return;
    const uint8_t *table = power_acpi_find_table("VTOY");
    if (!table) return;
    const uint32_t header_bytes = 36;
    uint32_t bytes;
    __builtin_memcpy(&bytes, table + 4, sizeof(bytes));
    const struct ventoy_params *params = (const void *)(table + header_bytes);
    if (bytes < header_bytes + sizeof(*params) || !valid_params(params) ||
        params->location_address ||
        params->location_bytes != bytes - header_bytes - sizeof(*params)) {
        console_warn("[ventoy] invalid ACPI OS parameter block\n");
        return;
    }
    capture_map(params, (const void *)(params + 1), "ACPI");
}

/** @brief Read across a verified extent map with the transport lock already held. */
static int read_image(const struct block_device_ref *source, uint32_t max_blocks,
                      uint64_t first, uint32_t count, void *buffer)
{
    const struct ventoy_location *location = &boot_map.location;
    uint64_t ratio = location->image_sector_bytes / SECTOR_SIZE;
    uint64_t sector = first * ISO_SECTORS_PER_BLOCK;
    uint64_t remaining = (uint64_t)count * ISO_SECTORS_PER_BLOCK;
    uint8_t *out = buffer;
    uint32_t lower = 0, upper = location->region_count;
    while (upper - lower > 1) {
        uint32_t middle = lower + (upper - lower) / 2;
        if ((uint64_t)location->regions[middle].first * ratio <= sector)
            lower = middle;
        else
            upper = middle;
    }
    while (remaining) {
        const struct ventoy_region *region = &location->regions[lower];
        uint64_t offset = sector - (uint64_t)region->first * ratio;
        uint64_t available = (uint64_t)region->sectors * ratio - offset;
        uint32_t batch = min_u64(min_u64(remaining, available), max_blocks);
        int rc = block_device_read(source, region->disk_first + offset, batch, out);
        if (rc) return rc;
        sector += batch;
        remaining -= batch;
        out += (size_t)batch * SECTOR_SIZE;
        if (batch == available) ++lower;
    }
    return 0;
}

/** @brief Serve a complete extent from the original disk, pinning it for this read. */
static int optical_read(void *context, uint64_t first, uint32_t count, void *buffer)
{
    (void)context;
    struct block_device_ref source = {0};
    int rc = block_device_get(boot_disk_device, &source);
    if (rc) return rc;
    if (block_device_sequence(&source) == boot_disk_sequence) {
        struct storage_io_context saved;
        storage_kernel_context_enter(&saved);
        rc = read_image(&source, boot_disk_max_blocks, first, count, buffer);
        storage_kernel_context_leave(&saved);
    } else {
        rc = -ENODEV;
    }
    block_device_put(&source);
    return rc;
}

/** @brief Locate the ReliefOS primary volume descriptor after any boot record. */
static int probe_iso(const struct block_device_ref *source, uint32_t max_blocks,
                     uint8_t buffer[ISO9660_BLOCK_SIZE])
{
    static const char iso_label[] = "RELIEFOSINST                    ";
    uint64_t end = min_u64(ISO_VD_FIRST_BLOCK + 32u,
                           boot_params.image_bytes / ISO9660_BLOCK_SIZE);
    for (uint64_t block = ISO_VD_FIRST_BLOCK; block < end; ++block) {
        int rc = read_image(source, max_blocks, block, 1, buffer);
        if (rc) return rc;
        if (__builtin_memcmp(buffer + 1, "CD001\1", 6) || buffer[0] == 255) break;
        if (buffer[0] == 1)
            return __builtin_memcmp(buffer + 40, iso_label, sizeof(iso_label) - 1) ?
                -EINVAL : 0;
    }
    return -EINVAL;
}

/** @brief Check the Ventoy disk ID and the ReliefOS ISO primary volume descriptor. */
static int probe_source(const struct block_device_ref *source,
                        const struct block_device_info *info)
{
    if (info->flags & BLOCK_DEVICE_OPTICAL || info->block_size != SECTOR_SIZE ||
        info->blocks != boot_params.disk_bytes / SECTOR_SIZE)
        return -ENODEV;
    uint8_t buffer[ISO9660_BLOCK_SIZE];
    kernel_spin_lock(&storage_transport_lock);
    int rc = block_device_read(source, 0, 1, buffer);
    if (!rc && (buffer[510] != 0x55 || buffer[511] != 0xaa ||
                __builtin_memcmp(buffer + 0x180, boot_params.disk_guid, 16) ||
                __builtin_memcmp(buffer + 0x1b8, boot_params.disk_signature, 4)))
        rc = -ENODEV;
    if (!rc) rc = probe_iso(source, info->max_blocks, buffer);
    kernel_spin_unlock(&storage_transport_lock);
    return rc;
}

/** @brief Find a unique matching source and retain its registration and driver. */
static int find_source(struct block_device_ref *match, struct block_device_info *matched_info,
                       uint64_t *generation)
{
    struct block_device_ref source = {0};
    struct block_device_info info;
    uint64_t cursor = 0;
    int result = -ENODEV, next;
    bool retry = false;
    struct storage_io_context saved;
    storage_kernel_context_enter(&saved);
    while (!(next = block_device_next(&cursor, &source))) {
        uint64_t before_probe = block_device_lookup_generation(&source);
        int rc = block_device_info(&source, &info);
        if (!rc) rc = before_probe ? probe_source(&source, &info) : -ENODEV;
        if (rc) {
            if (rc == -EAGAIN || rc == -EBUSY) retry = true;
            if (result == -ENODEV) result = rc;
            block_device_put(&source);
            continue;
        }
        if (match->device) {
            block_device_put(&source);
            result = -ENOTUNIQ;
            break;
        }
        *match = source;
        source.device = NULL;
        *matched_info = info;
        *generation = before_probe;
    }
    storage_kernel_context_leave(&saved);
    if (match->device && !retry && next == -ENOENT) return 0;
    block_device_put(match);
    if (next && next != -ENOENT) return next;
    return retry && result != -ENOTUNIQ ? -EAGAIN : result;
}

/** @brief Protect the source and publish a read-only optical block device once. */
static void publish_optical(struct kernel_work *work, void *context)
{
    (void)context;
    struct block_device_ref source = {0};
    struct block_device_info info;
    uint64_t generation;
    int rc = storage_acquire_task_io();
    if (!rc) rc = find_source(&source, &info, &generation);
    if (!rc) {
        static const struct block_device_operations operations = {.read = optical_read};
        if (!optical_device) optical_device = block_device_allocate_number(true);
        boot_disk_device = info.device;
        boot_disk_sequence = block_device_sequence(&source);
        boot_disk_max_blocks = info.max_blocks;
        optical = (struct block_device_registration){
            .info = {
                .device = optical_device,
                .blocks = boot_params.image_bytes / ISO9660_BLOCK_SIZE,
                .block_size = ISO9660_BLOCK_SIZE,
                .max_blocks = VENTOY_ISO_BATCH,
                .flags = BLOCK_DEVICE_OPTICAL | BLOCK_DEVICE_READ_ONLY | BLOCK_DEVICE_REMOVABLE,
                .model = "Ventoy ReliefOS Installer",
            },
            .operations = &operations,
        };
        rc = optical_device ? register_block_boot_media(&optical, &source, generation) : -ENOSPC;
        if (!rc) {
            console_info("[ventoy] published read-only ISO from diskseq=%llu\n",
                         (unsigned long long)boot_disk_sequence);
        }
    }
    block_device_put(&source);
    if (!rc) return;
    if ((rc == -EAGAIN || rc == -EBUSY || rc == -ENODEV) && time_ticks() < probe_deadline) {
        (void)kernel_queue_delayed_work(work, RELIEFNT_TICK_HZ / 10u);
        return;
    }
    console_warn("[ventoy] could not publish installation ISO rc=%d\n", rc);
}

/** @brief Queue discovery while the existing USB host workers enumerate disks. */
void ventoy_boot_media_start(void)
{
    if (!boot_params.image_bytes) return;
    static struct kernel_work work = KERNEL_WORK_INIT(publish_optical, NULL);
    probe_deadline = time_ticks() + VENTOY_WAIT_TICKS;
    (void)kernel_queue_work(&work);
}
