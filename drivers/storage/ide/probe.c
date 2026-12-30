#include "../disk.h"
#include <reliefnt/console.h>
/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/storage_request.h>
#include "storage_ide.h"
#include "../../../block/core/storage_core_api.h"
#include <reliefnt/blkdev.h>
#include <reliefnt/module.h>
#include <linux/pci.h>
#include <reliefnt/heap.h>
#include <linux/errno.h>

struct ide_disk {
    struct ide_disk *next;
    struct ide_device_info native;
    struct storage_disk registration;
};

/** @brief Dispatch one bounded request while the transport and disk are pinned.
 * Every attempt completes here. Pending reads retain only device-owned storage.
 */
static blk_status_t ide_queue_rq(struct blk_mq_hw_ctx *hctx, const struct blk_mq_queue_data *bd)
{
    struct request *rq = bd->rq;
    struct ide_disk *disk = hctx->queue->queuedata;
    struct storage_extent x = {0};
    blk_mq_start_request(rq);
    int rc = storage_request_extent(rq, &x);
    if (!rc) {
        if (req_op(rq) == REQ_OP_FLUSH)
            rc = disk->native.atapi ? 0 : ide_flush_cache(&disk->native);
        else if (disk->native.atapi)
            rc = req_op(rq) == REQ_OP_WRITE ? -EROFS :
                 ide_atapi_read_blocks(&disk->native, x.first, x.count, x.buffer);
        else
            rc = ide_pio_transfer(&disk->native, x.first, x.count, x.buffer,
                                  req_op(rq) == REQ_OP_WRITE);
    }
    return storage_end_request(rq, rc);
}

static const struct blk_mq_ops ide_mq_ops = { .queue_rq = ide_queue_rq };
static const struct block_device_operations ide_fops = {
    .owner = THIS_MODULE,
};

/** @brief Release one CPU-PIO context after registration/code users drain.
 * @param context Owned heap disk, consumed once. No pending DMA or interrupt
 * handler exists; owner quiesce already closes admission before final release.
 * Execution cleanup task, no callback, hardware I/O or allocation occurs.
 */
static void ide_disk_release(void *context)
{
    struct ide_disk *disk = context;
    storage_disk_del(&disk->registration);
    kernel_free(disk);
}

/** @brief Decode one big-endian capacity word without provider state changes.
 * @param bytes Borrowed readable four-byte field. @return Native wire value.
 * Pure arithmetic, no locks, callbacks, allocations or ownership transfer.
 */
static uint32_t ide_be32(const uint8_t *bytes)
{ return (uint32_t)bytes[0]<<24|(uint32_t)bytes[1]<<16|(uint32_t)bytes[2]<<8|bytes[3]; }

/** @brief Probe one ATA/ATAPI endpoint and publish independent immutable geometry.
 * @param pdev Exact controller identity. @param channel Primary/secondary index.
 * @param drive Master/slave index. @param command Native command port base.
 * @param control Native alternate-status/control port.
 * @return Zero when absent or published, negative allocation/registration errno.
 * Init task after MM/IRQ, caller serializes PIO. Context ownership predates
 * publication, and module init failure unwinds registrations before heap state.
 */
static int ide_probe_disk(struct pci_dev *pdev,uint8_t channel,uint8_t drive,uint16_t command,uint16_t control)
{
    struct ide_device_info device;ide_fill_device(&device,channel,drive,command,control);
    if(ide_identify_device(&device)<0)return 0;
    struct block_device_info info={.block_size=device.atapi ? 2048u : 512u,
        .max_blocks=device.atapi ? IDE_MAX_ATAPI_BLOCKS : IDE_MAX_PIO_SECTORS,
        .transport=STORAGE_TRANSPORT_IDE_PIO,.bus=pdev->bus->number,.slot=PCI_SLOT(pdev->devfn),
        .function=PCI_FUNC(pdev->devfn),.port=channel*2u+drive,.blocks=device.sector_count};
    storage_copy_text(info.model,sizeof(info.model),device.model);
    if(device.atapi) {
        uint8_t response[8];if(ide_read_capacity(&device,response)<0)return 0;
        if(ide_be32(response+4)!=2048 || ide_be32(response)==UINT32_MAX)return 0;
        info.blocks=(uint64_t)ide_be32(response)+1u;
        info.flags=BLOCK_DEVICE_READ_ONLY|BLOCK_DEVICE_REMOVABLE|BLOCK_DEVICE_OPTICAL;
    }
    struct ide_disk *disk=kernel_malloc(sizeof(*disk));if(!disk)return -ENOMEM;
    *disk = (struct ide_disk){.native=device, .registration.info=info};
    int rc=module_add_resource(THIS_MODULE,NULL,ide_disk_release,disk);
    if(rc){kernel_free(disk);return rc;}
    rc = storage_disk_add(&disk->registration, &pdev->dev, &ide_fops, &ide_mq_ops, disk, NULL);
    if(rc && !THIS_MODULE)kernel_free(disk);
    if (!rc) {
        disk->next = pci_get_drvdata(pdev);
        pci_set_drvdata(pdev, disk);
    }
    if(!rc)console_info("[ide] registered pci=%u:%u.%u channel=%u drive=%u blocks=%llu block_size=%u model=%s\n",
        pdev->bus->number,PCI_SLOT(pdev->devfn),PCI_FUNC(pdev->devfn),channel,drive,(unsigned long long)info.blocks,info.block_size,info.model);
    return rc;
}

/** @brief Resolve a native-mode I/O BAR including its alternate-status offset.
 * @param pci Exact controller. @param offset BAR configuration offset.
 * @param control Whether the BAR denotes a control block (alternate status +2).
 * @return Valid 16-bit port or zero when malformed; never invent legacy ports
 * for a controller declaring native mode. Init-only PCI config observation.
 */
static uint16_t ide_io_bar(struct pci_dev *pdev, unsigned int bar, bool control)
{
    if (!(pci_resource_flags(pdev, bar) & IORESOURCE_IO) ||
        pci_resource_len(pdev, bar) < (control ? 3u : 8u))
        return 0;
    return pci_resource_start(pdev, bar) + (control ? 2u : 0u);
}

/** @brief Identify CPU-PIO drives without enabling bus mastering or device IRQs. */
static int ide_probe_controller(struct pci_dev *pdev)
{
    uint16_t command;
    if (pci_read_config_word(pdev, PCI_COMMAND, &command) ||
        pci_write_config_word(pdev, PCI_COMMAND, (command | PCI_COMMAND_IO) & ~PCI_COMMAND_MASTER))
        return -EIO;
    int result = 0;
    for (unsigned channel = 0; channel < 2; ++channel) {
        bool native = pdev->class & (channel ? 4u : 1u);
        uint16_t cmd = native ? ide_io_bar(pdev, channel * 2, false) :
                       channel ? IDE_SECONDARY_CMD_DEFAULT : IDE_PRIMARY_CMD_DEFAULT;
        uint16_t ctl = native ? ide_io_bar(pdev, channel * 2 + 1, true) :
                       channel ? IDE_SECONDARY_CTRL_DEFAULT : IDE_PRIMARY_CTRL_DEFAULT;
        if (!cmd || !ctl) continue;
        if (native) {
            int rc = pcim_request_region(pdev, channel * 2, "ide");
            if (!rc) {
                rc = pcim_request_region(pdev, channel * 2 + 1, "ide");
                if (rc) pcim_release_region(pdev, channel * 2);
            }
            if (rc) {
                if (!result) result = rc;
                continue;
            }
        }
        for (unsigned drive = 0; drive < 2; ++drive) {
            int rc = ide_probe_disk(pdev, channel, drive, cmd, ctl);
            if (rc && !result) result = rc;
        }
    }
    /* A later disk failure must not detach earlier registrations. */
    return pci_get_drvdata(pdev) ? 0 : result;
}

static const struct pci_device_id ide_ids[] = {
    { PCI_DEVICE_CLASS(PCI_CLASS_STORAGE_IDE << 8, 0xffff00) },
    { }
};
MODULE_DEVICE_TABLE(pci, ide_ids);

static int first_error;
static unsigned int bound_controllers;

static int ide_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    (void)id;
    int rc = ide_probe_controller(pdev);
    if (rc) {
        if (!first_error) first_error = rc;
        console_warn("[ide] %s probe failed (%d)\n", pci_name(pdev), rc);
    } else {
        ++bound_controllers;
    }
    return rc;
}

static void ide_remove(struct pci_dev *pdev)
{
    --bound_controllers;
    struct ide_disk *disk = pci_get_drvdata(pdev);
    pci_set_drvdata(pdev, NULL);
    while (disk) {
        struct ide_disk *next = disk->next;
        storage_disk_del(&disk->registration);
        if (!THIS_MODULE) ide_disk_release(disk);
        disk = next;
    }
}

static struct pci_driver ide_driver = {
    .name = "ide", .id_table = ide_ids,
    .probe = ide_probe, .remove = ide_remove,
};

/* Keep block-init ordering and report a hard probe failure when no function
 * bound. A failed init does not receive module_exit, so unbind here. */
static int ide_init(void)
{
    first_error = 0;
    int rc = pci_register_driver(&ide_driver);
    if (rc) return rc;
    if (!bound_controllers && first_error) {
        pci_unregister_driver(&ide_driver);
        return first_error;
    }
    return 0;
}

static void ide_exit(void)
{
    pci_unregister_driver(&ide_driver);
}

module_init(ide_init);
module_exit(ide_exit);
MODULE_LICENSE("Apache-2.0");
MODULE_DESCRIPTION("ReliefNT PCI IDE ATA and ATAPI PIO block transport");
#ifndef MODULE
MODULE_ALIAS("pci:v*d*sv*sd*bc01sc01i*");
#endif
