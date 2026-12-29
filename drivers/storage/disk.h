/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_STORAGE_DISK_H
#define RELIEFNT_STORAGE_DISK_H
#include <linux/blk-mq.h>
#include <reliefnt/text_stream.h>

struct storage_disk {
    struct block_device_info info;
    struct blk_mq_tag_set tags;
    struct gendisk *disk;
};

/** @brief Revoke new I/O and drain callbacks before releasing transport state. */
static inline void storage_disk_del(struct storage_disk *media)
{
    if (!media->disk) return;
    del_gendisk(media->disk);
    put_disk(media->disk);
    media->disk = NULL;
    blk_mq_free_tag_set(&media->tags);
}

/** @brief Publish a single-command PCI disk with a stable whole-device identity.
 * A native continuation may outlive an attempt but never retains a request tag.
 */
static inline int storage_disk_add(struct storage_disk *media, struct device *parent,
                                   const struct block_device_operations *fops,
                                   const struct blk_mq_ops *ops, void *data,
                                   const struct block_transport_operations *transport)
{
    const struct block_device_info *info = &media->info;
    unsigned int ratio = info->block_size >> SECTOR_SHIFT;
    if (!ratio || info->blocks > UINT64_MAX / ratio || info->max_blocks > UINT32_MAX / ratio)
        return -EINVAL;
    struct queue_limits lim = {
        .logical_block_size = info->block_size,
        .max_hw_sectors = info->max_blocks * ratio,
    };
    media->tags = (struct blk_mq_tag_set){
        .ops = ops, .nr_hw_queues = 1, .queue_depth = 1, .numa_node = NUMA_NO_NODE,
        .flags = BLK_MQ_F_BLOCKING, .driver_data = data,
    };
    int rc = blk_mq_alloc_tag_set(&media->tags);
    if (rc) return rc;
    struct gendisk *disk = blk_mq_alloc_disk(&media->tags, &lim, data);
    if (IS_ERR(disk)) {
        blk_mq_free_tag_set(&media->tags);
        return PTR_ERR(disk);
    }
    disk->fops = fops;
    disk->private_data = data;
    struct text_stream name = {.buffer=disk->disk_name, .capacity=DISK_NAME_LEN - 1};
    if (info->transport == BLOCK_TRANSPORT_NVME) {
        text_string(&name, "nvme");
        text_unsigned(&name, info->controller);
        text_string(&name, "n");
        text_unsigned(&name, info->namespace_id);
    } else if (info->flags & BLOCK_DEVICE_OPTICAL) {
        text_string(&name, "sr");
        text_unsigned(&name, MINOR(new_decode_dev(info->device)));
    } else {
        /* The inventory assigns the public sd/vd suffix on first discovery. */
        text_string(&name, info->transport == BLOCK_TRANSPORT_VIRTIO ? "vd" : "sd");
        text_unsigned(&name, MINOR(new_decode_dev(info->device)) / 256u);
    }
    disk->disk_name[name.written] = 0;
    set_capacity(disk, info->blocks * ratio);
    rc = block_disk_set_info(disk, info, transport);
    if (!rc) rc = device_add_disk(parent, disk, NULL);
    if (rc) {
        put_disk(disk);
        blk_mq_free_tag_set(&media->tags);
        return rc;
    }
    media->disk = disk;
    return 0;
}
#endif
