/* SPDX-License-Identifier: Apache-2.0 */
#include "../core/storage_internal.h"
#include <linux/errno.h>
#include <linux/bio.h>
#include <reliefnt/block_map.h>
#include <reliefnt/heap.h>
#include <reliefnt/storage_context.h>

#define MAP_BATCH_BLOCKS 32u

struct map_extent {
    uint64_t logical, physical, count;
};

struct block_map {
    struct block_device_registration registration;
    uint64_t source, sequence;
    uint32_t count, source_batch;
    struct map_extent extents[];
};

static int map_read_extents(const struct block_map *map, const struct block_device_ref *source,
                            uint64_t sector, uint32_t remaining, uint8_t *out)
{
    uint32_t lower = 0, upper = map->count;
    while (upper - lower > 1) {
        uint32_t middle = lower + (upper - lower) / 2;
        if (map->extents[middle].logical <= sector)
            lower = middle;
        else
            upper = middle;
    }
    while (remaining) {
        const struct map_extent *extent = &map->extents[lower];
        uint64_t offset = sector - extent->logical;
        uint64_t available = extent->count - offset;
        uint32_t batch = min_u64(min_u64(remaining, available), map->source_batch);
        int rc = block_device_read(source, extent->physical + offset, batch, out);
        if (rc) return rc;
        sector += batch;
        remaining -= batch;
        out += (size_t)batch * SECTOR_SIZE;
        if (batch == available) ++lower;
    }
    return 0;
}

/** @brief Read a mapped slice under the caller's transport exclusion. */
static int map_read(const struct block_map *map, uint64_t first, uint32_t count, void *out)
{
    struct block_device_ref source = {0};
    int rc = block_device_get(map->source, &source);
    if (rc) return rc;
    if (block_device_sequence(&source) == map->sequence) {
        /* The slice may span several provider requests. Never leave a partial
         * asynchronous read for the caller to replay from the first sector. */
        struct storage_io_context saved;
        storage_kernel_context_enter(&saved);
        rc = map_read_extents(map, &source, first, count, out);
        storage_kernel_context_leave(&saved);
    } else {
        rc = -ENODEV;
    }
    block_device_put(&source);
    return rc;
}

/** @brief Translate the bounded bio supplied by the block core to backing extents. */
static void map_submit_bio(struct bio *bio)
{
    const struct block_map *map = bio->bi_bdev->bd_disk->private_data;
    sector_t sector = bio->bi_iter.bi_sector;
    unsigned int count = bio_sectors(bio);
    int rc;
    switch (bio_op(bio)) {
    case REQ_OP_FLUSH:
        rc = bio->bi_iter.bi_size ? -EINVAL : 0;
        break;
    case REQ_OP_READ:
        if (!count || bio->bi_iter.bi_size % SECTOR_SIZE ||
            sector >= map->registration.info.blocks || count > map->registration.info.blocks - sector ||
            !bio_data(bio) || bio->bi_iter.bi_size >
            bio->bi_io_vec[bio->bi_iter.bi_idx].bv_len - bio->bi_iter.bi_bvec_done)
            rc = -EINVAL;
        else
            rc = map_read(map, sector, count, bio_data(bio));
        break;
    case REQ_OP_WRITE:
        rc = -EROFS;
        break;
    default:
        rc = -EOPNOTSUPP;
    }
    bio->native_errno = rc;
    bio->bi_status = errno_to_blk_status(rc);
    bio_endio(bio);
}

int block_map_create(struct block_device_ref *source,
                     const struct block_extent *extents, uint32_t count,
                     uint64_t device)
{
    if (!extents || !count || count > BLOCK_MAP_MAX_EXTENTS || !device) return -EINVAL;
    struct block_device_info info;
    int rc = block_device_info(source, &info);
    if (rc) return rc;
    if (info.flags & BLOCK_DEVICE_OPTICAL || info.block_size != SECTOR_SIZE ||
        info.transport == BLOCK_TRANSPORT_MAPPER) return -EOPNOTSUPP;
    uint64_t generation = block_device_lookup_generation(source);
    if (!generation) return -ENODEV;

    struct block_map *map = kernel_malloc(sizeof(*map) + count * sizeof(*map->extents));
    if (!map) return -ENOMEM;
    uint64_t sectors = 0;
    for (uint32_t i = 0; i < count; ++i) {
        struct block_extent extent;
        __builtin_memcpy(&extent, &extents[i], sizeof(extent));
        if (!extent.count || extent.first >= info.blocks ||
            extent.count > info.blocks - extent.first || extent.count > UINT64_MAX - sectors) {
            rc = -EINVAL;
            goto error;
        }
        map->extents[i] = (struct map_extent){sectors, extent.first, extent.count};
        sectors += extent.count;
    }
    if (sectors > UINT64_MAX / SECTOR_SIZE) {
        rc = -EINVAL;
        goto error;
    }

    static const struct block_device_operations operations = {.submit_bio = map_submit_bio};
    *map = (struct block_map){
        .registration = {
            .info = {
                .device = device,
                .blocks = sectors,
                .block_size = SECTOR_SIZE,
                .max_blocks = MAP_BATCH_BLOCKS * (ISO9660_BLOCK_SIZE / SECTOR_SIZE),
                .transport = BLOCK_TRANSPORT_MAPPER,
                .flags = BLOCK_DEVICE_READ_ONLY,
                .model = "Read-only extent map",
            },
            .fops = &operations,
            .context = map,
        },
        .source = info.device,
        .sequence = block_device_sequence(source),
        .count = count,
        .source_batch = info.max_blocks,
    };
    rc = register_block_readonly_map(&map->registration, source, generation, map);
    if (!rc) return 0;
error:
    kernel_free(map);
    return rc;
}
