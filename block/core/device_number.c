/* SPDX-License-Identifier: Apache-2.0 */
#include "storage_internal.h"
#include <reliefnt/export.h>
#include <linux/blkdev.h>
#include <linux/major.h>

/** @copydoc storage_volume_device_number */
uint64_t storage_volume_device_number(const struct storage_volume *volume)
{
    if (volume->tmpfs) return tmpfs_device_number(volume->volume_id);
    uint64_t device = 0;
    /* ISO may live on a registered memory/loop-style block device as well as
     * an optical drive. Its held whole-device identity is authoritative. */
    if(volume->filesystem==STORAGE_FILESYSTEM_ISO9660 && volume->device_ref.device) {
        struct block_device_info info;
        return block_device_info(&volume->device_ref,&info) ? 0 : info.device;
    }
    if(volume->filesystem==STORAGE_FILESYSTEM_ISO9660 &&
       (volume->source_disk_id&STORAGE_BLOCK_OPTICAL_BIT))
        return storage_block_rdev(STORAGE_BLOCK_VOLUME_ID(volume->source_disk_id,-1));
    if (volume->data_partition_mount)
        device = storage_block_rdev(STORAGE_BLOCK_VOLUME_ID(
            volume->source_disk_id, volume->source_partition_index));
    else if (volume->filesystem == STORAGE_FILESYSTEM_FAT32) device = volume->esp_device;
    else if (storage_filesystem_is_ext(volume)) device = volume->ext_device;
    else if (volume->filesystem == STORAGE_FILESYSTEM_EXFAT) device = volume->exfat_device;
    return device ? device : (uint64_t)volume->volume_id + 1;
}

EXPORT_SYMBOL(storage_volume_device_number);

/** @copydoc storage_block_rdev */
uint64_t storage_block_rdev(uint32_t value)
{
    uint32_t id = STORAGE_BLOCK_DISK_ID(value);
    int32_t part = STORAGE_BLOCK_PARTITION(value);
    if (id & STORAGE_BLOCK_OPTICAL_BIT)
        return part < 0 ? new_encode_dev(MKDEV(SCSI_CDROM_MAJOR, id & ~STORAGE_BLOCK_OPTICAL_BIT)) : 0;
    if (id >= g_install_disk_count)
        return 0;
    struct install_disk_state *slot = &g_install_disks[id];
    if (part < 0)
        return slot->device;
    struct device *dev = class_find_device_by_devt(&block_class, new_decode_dev(slot->device));
    if (!dev)
        return 0;
    struct gendisk *disk = dev_to_bdev(dev)->bd_disk;
    struct block_device *bdev = disk->diskseq == slot->diskseq ?
        xa_load(&disk->part_tbl, part + 1) : NULL;
    uint64_t result = bdev ? new_encode_dev(bdev->bd_dev) : 0;
    put_device(dev);
    return result;
}
EXPORT_SYMBOL(storage_block_rdev);
