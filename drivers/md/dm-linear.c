/* SPDX-License-Identifier: Apache-2.0 */
#include "dm.h"

struct linear_c {
    struct dm_dev *dev;
    sector_t start;
};

static int linear_ctr(struct dm_target *ti, unsigned int argc, char **argv)
{
    if (argc != 2)
        return -EINVAL;
    const char *p = argv[1];
    u64 start;
    if (dm_parse_number(&p, UINT64_MAX, &start) || *p)
        return -EINVAL;
    struct linear_c *lc = kzalloc(sizeof(*lc), GFP_KERNEL);
    if (!lc)
        return -ENOMEM;
    int rc = dm_get_device(ti, argv[0], dm_table_get_mode(ti->table), &lc->dev);
    if (rc) {
        kfree(lc);
        return rc;
    }
    struct block_device *bdev = lc->dev->bdev;
    unsigned int granularity = bdev_logical_block_size(bdev) >> SECTOR_SHIFT;
    if (start >= bdev_nr_sectors(bdev) || ti->len > bdev_nr_sectors(bdev) - start ||
        (start | ti->begin | ti->len) & (granularity - 1)) {
        dm_put_device(ti, lc->dev);
        kfree(lc);
        return -EINVAL;
    }
    lc->start = start;
    ti->private = lc;
    ti->num_flush_bios = 1;
    return 0;
}

static void linear_dtr(struct dm_target *ti)
{
    struct linear_c *lc = ti->private;
    dm_put_device(ti, lc->dev);
    kfree(lc);
}

static int linear_map(struct dm_target *ti, struct bio *bio)
{
    struct linear_c *lc = ti->private;
    bio_set_dev(bio, lc->dev->bdev);
    if (bio_sectors(bio))
        bio->bi_iter.bi_sector = lc->start + dm_target_offset(ti, bio->bi_iter.bi_sector);
    return DM_MAPIO_REMAPPED;
}

static void linear_status(struct dm_target *ti, status_type_t type, unsigned int flags,
                          char *result, unsigned int maxlen)
{
    (void)flags;
    struct linear_c *lc = ti->private;
    if (type == STATUSTYPE_TABLE)
        snprintf(result, maxlen, "%s %llu", lc->dev->name, (unsigned long long)lc->start);
    else if (maxlen)
        result[0] = 0;
}

static int linear_iterate_devices(struct dm_target *ti, iterate_devices_callout_fn fn, void *data)
{
    struct linear_c *lc = ti->private;
    return fn(ti, lc->dev, lc->start, ti->len, data);
}

struct target_type linear_target = {
    .name = "linear",
    .version = {1, 4, 0},
    .ctr = linear_ctr,
    .dtr = linear_dtr,
    .map = linear_map,
    .status = linear_status,
    .iterate_devices = linear_iterate_devices,
};
