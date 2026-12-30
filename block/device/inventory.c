/* SPDX-License-Identifier: Apache-2.0 */
#include "../core/storage_internal.h"
#include <reliefnt/export.h>
#include <reliefnt/heap.h>
#include <linux/errno.h>
#include <linux/blkdev.h>
#include <reliefnt/devfs.h>

/** @brief Grow permanent scalar identity slots without copying native ownership.
 * @return Zero, -ENOMEM or -ENOSPC at the encoded node-ID namespace boundary.
 * Execution ownership; no record pointer may escape its transaction. Allocation
 * occurs outside registry/module locks, old metadata/cache pointers survive OOM
 * and every successful growth retires exactly the old core-owned heap array.
 */
static int storage_grow_inventory(void)
{
    if(g_install_disk_count<g_install_disk_capacity)return 0;
    if(g_install_disk_capacity>=STORAGE_BLOCK_OPTICAL_BIT)return -ENOSPC;
    uint32_t capacity=g_install_disk_capacity*2u;
    if(capacity>STORAGE_BLOCK_OPTICAL_BIT)capacity=STORAGE_BLOCK_OPTICAL_BIT;
    struct install_disk_state *grown=kernel_malloc((size_t)capacity*sizeof(*grown));
    if(!grown)return -ENOMEM;
    storage_memzero(grown,(size_t)capacity*sizeof(*grown));
    __builtin_memcpy(grown,g_install_disks,(size_t)g_install_disk_count*sizeof(*grown));
    struct install_disk_state *previous=g_install_disks;uint32_t old_capacity=g_install_disk_capacity;
    g_install_disks=grown;g_install_disk_capacity=capacity;
    if(old_capacity!=STORAGE_INSTALL_DISK_INITIAL_CAPACITY)kernel_free(previous);
    return 0;
}

/** @brief Refresh scalar disk inventory from independent admitted block devices.
 * Execution ownership required; no registration self-pins or driver callbacks.
 * Old slots are never reused or reordered after publication. Absence clears
 * only present, preserving stale-node identity without aliasing reload. Legacy
 * physical-name hints can be reused only when no live disk holds that name.
 * Optical devices are enumerated directly in their major-11 namespace.
 * @return Zero or first metadata-allocation/namespace errno; prior identities
 * remain intact on failure and temporary block references are always consumed.
 */
int storage_refresh_disks(void)
{
    int result=0;
    for(uint32_t i=0;i<g_install_disk_count;++i) {
        struct block_device_ref ref={0};
        g_install_disks[i].present = !block_device_get(g_install_disks[i].device, &ref) &&
            block_device_sequence(&ref) == g_install_disks[i].diskseq;
        block_device_put(&ref);
        if(!g_install_disks[i].present) {
            kernel_free(g_install_disks[i].block_cache);g_install_disks[i].block_cache=NULL;
        }
    }
    uint64_t cursor=0;struct block_device_ref ref={0};
    while(!block_device_next(&cursor,&ref)) {
        struct block_device_info info;int rc=block_device_info(&ref,&info);
        if(!rc && !(info.flags&BLOCK_DEVICE_OPTICAL)) {
            uint32_t i=0;
            while (i < g_install_disk_count &&
                   g_install_disks[i].diskseq != block_device_sequence(&ref)) ++i;
            if(i==g_install_disk_count) {
                int grown=storage_grow_inventory();
                if(grown){if(!result)result=grown;block_device_put(&ref);continue;}
                struct install_disk_state *disk=&g_install_disks[g_install_disk_count++];
                *disk=(struct install_disk_state){.present=true,.device=info.device,.diskseq=block_device_sequence(&ref),
                    .transport=info.transport,.bus=info.bus,.slot=info.slot,.function=info.function,
                    .port=info.port,.nvme_controller_index=info.controller,.nvme_nsid=info.namespace_id,
                    .sector_count=info.blocks,.logical_block_size=info.block_size,.flags=info.flags};
                storage_copy_text(disk->disk_name, sizeof(disk->disk_name),
                                  ref.device->bd_disk->disk_name);
                if (info.transport == STORAGE_TRANSPORT_MEMORY)
                    disk->name_index = info.controller;
                storage_copy_text(disk->device_model, sizeof(disk->device_model), info.model);
            } else {
                g_install_disks[i].flags = info.flags;
                g_install_disks[i].sector_count = info.blocks;
            }
        }
        block_device_put(&ref);
    }
    return result;
}

/** @copydoc storage_bdev_node */
int storage_bdev_node(struct block_device *bdev, struct storage_node *out)
{
    struct gendisk *disk = bdev->bd_disk;
    uint32_t id;
    if (!disk_live(disk) || test_bit(GD_DEAD, &disk->state))
        return -ENODEV;
    if (MAJOR(disk_devt(disk)) == 11) {
        id = STORAGE_BLOCK_OPTICAL_BIT | MINOR(disk_devt(disk));
    } else {
        for (id = 0; id < g_install_disk_count; ++id)
            if (g_install_disks[id].diskseq == disk->diskseq)
                break;
        if (id == g_install_disk_count) {
            int ret = storage_refresh_disks();
            if (ret)
                return ret;
            while (id < g_install_disk_count && g_install_disks[id].diskseq != disk->diskseq)
                ++id;
            if (id == g_install_disk_count)
                return -ENODEV;
        }
    }
    *out = (struct storage_node){
        .type = RELIEFOS_FS_TYPE_DEVICE,
        .flags = STORAGE_NODE_FLAG_DEV_NODE | STORAGE_NODE_FLAG_DEV_BLOCK,
        .first_cluster = STORAGE_DEV_KIND_DISK,
        .volume_id = STORAGE_BLOCK_VOLUME_ID(id, (int)bdev_partno(bdev) - 1),
        .size = bdev_nr_bytes(bdev),
    };
    return 0;
}

/** @brief Hold the original block/code identity through an OFD or disk transaction.
 * @param disk_id Stable inventory slot, or flagged optical minor.
 * @param out Required empty owned block token, unchanged on failure.
 * @return Zero or -ENODEV/registry errno. Execution ownership; never callbacks
 * or I/O, and old slots retain their dev_t rather than resolving a replacement.
 */
int storage_disk_block_get(uint32_t disk_id,struct block_device_ref *out)
{
    int refreshed=storage_refresh_disks();
    uint64_t device=storage_block_rdev(STORAGE_BLOCK_VOLUME_ID(disk_id,-1));
    if (!device)
        return refreshed ? refreshed : -ENODEV;
    int rc = block_device_get(device, out);
    if (!rc && !(disk_id & STORAGE_BLOCK_OPTICAL_BIT) &&
        g_install_disks[disk_id].diskseq != block_device_sequence(out)) {
        block_device_put(out);
        return -ENODEV;
    }
    return rc;
}
EXPORT_SYMBOL(storage_disk_block_get);

/** @copydoc storage_disk_next */
int storage_disk_next(uint32_t *cursor, uint32_t *disk_id)
{
    if (!cursor || !disk_id) return -EINVAL;
    if (!*cursor) {
        int rc = storage_acquire_task_io();
        if (rc) return rc;
        rc = storage_refresh_disks();
        if (rc) return rc;
    }
    while (*cursor < g_install_disk_count) {
        uint32_t index = (*cursor)++;
        if (!g_install_disks[index].present) continue;
        *disk_id = index;
        return 1;
    }
    return 0;
}

/** @brief Enumerate independently admitted optical block identities.
 * @param cursor Required monotonic registration cursor, zero begins.
 * @param disk_id Required optical node ID output, valid when one is returned.
 * @return One entry, zero at end, or negative geometry/registry errno.
 * Execution ownership; snapshots scalar metadata then drops temporary code pin,
 * never reads media or requires an ISO9660 parser to exist.
 */
int storage_optical_next(uint64_t *cursor,uint32_t *disk_id)
{
    if(!cursor || !disk_id)return -22;
    struct block_device_ref ref={0};int rc;
    while(!(rc=block_device_next(cursor,&ref))) {
        struct block_device_info info;rc=block_device_info(&ref,&info);
        block_device_put(&ref);if(rc)return rc;
        if(!(info.flags&BLOCK_DEVICE_OPTICAL))continue;
        uint32_t major=(info.device>>8)&4095u;
        uint32_t minor=(info.device&255u)|((info.device>>12)&0xfffff00u);
        if(major!=11 || minor>=STORAGE_BLOCK_OPTICAL_BIT)return -75;
        *disk_id=STORAGE_BLOCK_OPTICAL_BIT|minor;return 1;
    }
    return rc==-2 ? 0 : rc;
}
