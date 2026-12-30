/* SPDX-License-Identifier: Apache-2.0 */
#include "device/internal.h"
#include <linux/errno.h>

#define BDEV_ATTR(name, format, expr)                                          \
    static ssize_t name##_show(struct device *dev, struct device_attribute *attr, char *buf) \
    {                                                                          \
        (void)attr;                                                            \
        struct block_device *bdev = dev_to_bdev(dev);                          \
        return sysfs_emit(buf, format "\n", (expr));                           \
    }                                                                          \
    static DEVICE_ATTR_RO(name)

BDEV_ATTR(size, "%llu", (unsigned long long)bdev_nr_sectors(bdev));
BDEV_ATTR(start, "%llu", (unsigned long long)get_start_sect(bdev));
BDEV_ATTR(partition, "%u", bdev_partno(bdev));
BDEV_ATTR(ro, "%d", !!bdev_read_only(bdev));
BDEV_ATTR(alignment_offset, "%d", bdev_alignment_offset(bdev));
BDEV_ATTR(removable, "%d", !!(bdev->bd_disk->flags & GENHD_FL_REMOVABLE));
BDEV_ATTR(diskseq, "%llu", (unsigned long long)bdev->bd_disk->diskseq);
BDEV_ATTR(range, "%d", bdev->bd_disk->minors);
BDEV_ATTR(ext_range, "%u", disk_has_partscan(bdev->bd_disk) ? DISK_MAX_PARTS : 1U);
BDEV_ATTR(logical_block_size, "%u", bdev_logical_block_size(bdev));
BDEV_ATTR(physical_block_size, "%u", bdev_physical_block_size(bdev));
BDEV_ATTR(minimum_io_size, "%u", queue_io_min(bdev_get_queue(bdev)));
BDEV_ATTR(optimal_io_size, "%u", queue_io_opt(bdev_get_queue(bdev)));
BDEV_ATTR(max_sectors_kb, "%u", queue_max_sectors(bdev_get_queue(bdev)) >> 1);
BDEV_ATTR(max_hw_sectors_kb, "%u", queue_max_hw_sectors(bdev_get_queue(bdev)) >> 1);
BDEV_ATTR(max_segments, "%u", queue_max_segments(bdev_get_queue(bdev)));
BDEV_ATTR(max_segment_size, "%u", queue_max_segment_size(bdev_get_queue(bdev)));
BDEV_ATTR(rotational, "%d", !!(bdev->bd_queue->limits.features & BLK_FEAT_ROTATIONAL));
BDEV_ATTR(fua, "%d", !!(bdev->bd_queue->limits.features & BLK_FEAT_FUA));
BDEV_ATTR(write_cache, "%s", (bdev->bd_queue->limits.features & BLK_FEAT_WRITE_CACHE) ?
                             "write back" : "write through");

static ssize_t stat_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    struct block_device_ref ref = { .device = dev_to_bdev(dev) };
    struct block_io_stats st;
    int ret = block_device_statistics(&ref, &st);
    if (ret)
        return ret;
    return sysfs_emit(buf, "%llu 0 %llu %llu %llu 0 %llu %llu %llu %llu %llu 0 0 0 0 0 0\n",
        (unsigned long long)st.reads, (unsigned long long)st.read_sectors,
        (unsigned long long)st.read_ms, (unsigned long long)st.writes,
        (unsigned long long)st.write_sectors, (unsigned long long)st.write_ms,
        (unsigned long long)st.in_flight, (unsigned long long)st.io_ms,
        (unsigned long long)st.weighted_ms);
}
static DEVICE_ATTR_RO(stat);

static struct attribute *queue_attrs[] = {
    &dev_attr_logical_block_size.attr, &dev_attr_physical_block_size.attr,
    &dev_attr_minimum_io_size.attr, &dev_attr_optimal_io_size.attr,
    &dev_attr_max_sectors_kb.attr, &dev_attr_max_hw_sectors_kb.attr,
    &dev_attr_max_segments.attr, &dev_attr_max_segment_size.attr,
    &dev_attr_rotational.attr, &dev_attr_fua.attr, &dev_attr_write_cache.attr, NULL,
};
static struct attribute *disk_attrs[] = {
    &dev_attr_size.attr, &dev_attr_ro.attr, &dev_attr_alignment_offset.attr,
    &dev_attr_removable.attr, &dev_attr_diskseq.attr, &dev_attr_range.attr,
    &dev_attr_ext_range.attr, &dev_attr_stat.attr, NULL,
};
static struct attribute *part_attrs[] = {
    &dev_attr_size.attr, &dev_attr_ro.attr, &dev_attr_alignment_offset.attr,
    &dev_attr_partition.attr, &dev_attr_start.attr, NULL,
};
static const struct attribute_group queue_group = { .name = "queue", .attrs = queue_attrs };
static const struct attribute_group disk_group = { .attrs = disk_attrs };
static const struct attribute_group part_group = { .attrs = part_attrs };
static const struct attribute_group holders_group = { .name = "holders" };
static const struct attribute_group slaves_group = { .name = "slaves" };

const struct attribute_group *disk_attr_groups[] = {
    &disk_group, &holders_group, &slaves_group, &queue_group, NULL,
};
const struct attribute_group *part_attr_groups[] = { &part_group, &holders_group, NULL };
