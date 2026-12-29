/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <linux/errno.h>
#include <reliefnt/console.h>
#include <reliefnt/heap.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <reliefnt/storage_wait.h>

/* The queue consumer runs only in the I/O owner, not the IRQ. This callback
 * never takes the execution writer or any driver lock needed by reset. */
static void interrupt(void *context)
{
    (void)context;
    storage_completion_notify();
}

/* Consume DMA only after the reset handshake (including IRQ drain). */
static void release_hardware(struct virtio_blk *disk)
{
    storage_disk_del(&disk->registration);
    (void)virtio_pci_queue_destroy(&disk->transport, &disk->queue);
    if (disk->request) {
        dma_free_coherent(disk->dev, disk->request_size, disk->request, disk->request_dma);
        disk->request = NULL;
    }
    put_device(disk->dev);
    disk->dev = NULL;
    virtio_pci_close(&disk->transport);
}

static void release(void *context)
{
    struct virtio_blk *disk = context;
    release_hardware(disk);
    kernel_free(disk);
}

static int virtio_blk_create(struct pci_dev *pdev, const struct pci_device *pci)
{
    struct virtio_blk *disk = kernel_malloc(sizeof(*disk));
    if (!disk) return -ENOMEM;
    __builtin_memset(disk, 0, sizeof(*disk));
    /* Register cleanup before DMA publication, including partially initialized
     * controllers. A failed device STOP must also keep unload from freeing code. */
    int rc = module_add_resource(THIS_MODULE, virtio_blk_stop, release, disk);
    if (rc) { kernel_free(disk); return rc; }

    disk->dev = get_device(&pdev->dev);
    if (!disk->dev) { rc = -ENODEV; goto failed; }
    rc = dma_set_mask_and_coherent(disk->dev, DMA_BIT_MASK(64));
    if (rc) goto failed;
    rc = virtio_pci_open(&disk->transport, pdev, VIRTIO_BLK_FEATURES);
    if (rc) goto failed;
    rc = virtio_blk_configure(disk);
    if (rc) goto failed;
    struct block_device_info *info = &disk->registration.info;
    disk->request_size = (size_t)info->max_blocks * info->block_size + VIRTIO_BLK_DATA_OFFSET;
    disk->request = dma_alloc_coherent(disk->dev, disk->request_size, &disk->request_dma, GFP_KERNEL);
    if (!disk->request) { rc = -ENOMEM; goto failed; }

    virtio_pci_interrupt_prepare(&disk->transport, interrupt, disk);
    rc = virtio_pci_queue_create(&disk->transport, &disk->queue, 0, 8);
    if (rc) goto failed;
    if (disk->queue.size < 3) { rc = -EOPNOTSUPP; goto failed; }
    rc = virtio_pci_ready(&disk->transport);
    if (rc) goto failed;

    info->device = block_device_allocate_number(false);
    if (!info->device) { rc = -ENOSPC; goto failed; }
    info->transport = BLOCK_TRANSPORT_VIRTIO;
    info->bus = pci->bus;
    info->slot = pci->slot;
    info->function = pci->function;
    __builtin_memcpy(info->model, "VirtIO Block Device", sizeof("VirtIO Block Device"));
    disk->online = true;
    rc = storage_disk_add(&disk->registration, &pdev->dev, &virtio_blk_operations,
                          &virtio_blk_mq_ops, disk, &virtio_blk_transport);
    if (rc) goto failed;

    pci_set_drvdata(pdev, disk);
    console_info("[virtio-blk] pci=%02x:%02x.%u blocks=%llu logical=%u max=%u ro=%u flush=%u irq=%s\n",
                 pci->bus, pci->slot, pci->function, (unsigned long long)info->blocks,
                 info->block_size, info->max_blocks, !!(info->flags & BLOCK_DEVICE_READ_ONLY),
                 !!(disk->transport.features & VIRTIO_BLK_F_FLUSH),
                 disk->transport.irq_mode == 1 ? "msix" : disk->transport.irq_mode == 2 ? "msi" : "poll");
    return 0;
failed:
    if (!virtio_blk_stop(disk)) {
        release_hardware(disk);
#ifndef MODULE
        kernel_free(disk);
#endif
    } else {
        console_error("[virtio-blk] pci=%02x:%02x.%u did not reset; retaining DMA resources\n",
                      pci->bus, pci->slot, pci->function);
    }
    return rc;
}

static const struct pci_device_id virtio_blk_ids[] = {
    { PCI_DEVICE(VIRTIO_BLK_VENDOR, VIRTIO_BLK_DEVICE) },
    { PCI_DEVICE(VIRTIO_BLK_VENDOR, VIRTIO_BLK_TRANSITIONAL) },
    { }
};
MODULE_DEVICE_TABLE(pci, virtio_blk_ids);

/* Registration runs during the block init phase. Keep the first hard error
 * for boot diagnostics without rejecting unrelated transitional devices. */
static int first_error;
static unsigned int bound_disks;

static int virtio_blk_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    struct pci_device pci = pci_native_identity(pdev);
    int ret = virtio_blk_create(pdev, &pci);
    if (!ret) {
        ++bound_disks;
    } else if (ret == -ENODEV && id->device == VIRTIO_BLK_TRANSITIONAL) {
        console_debug("[virtio-blk] %s has no usable modern interface\n", pci_name(pdev));
    } else {
        if (!first_error) first_error = ret;
        console_warn("[virtio-blk] probe %s failed: %d\n", pci_name(pdev), ret);
    }
    return ret;
}

static void virtio_blk_remove(struct pci_dev *pdev)
{
    struct virtio_blk *disk = pci_get_drvdata(pdev);
    if (!disk) return;
    pci_set_drvdata(pdev, NULL);
    --bound_disks;
    /* Module STOP closes admission and drains I/O before ->exit. Manual
     * unbind must revoke held disk identities before touching the hardware. */
    storage_disk_del(&disk->registration);
    if (virtio_blk_stop(disk)) {
        console_error("[virtio-blk] %s reset failed, DMA retained\n", pci_name(pdev));
        return;
    }
#ifndef MODULE
    release(disk);
#endif
}

static struct pci_driver virtio_blk_driver = {
    .name = "virtio_blk", .id_table = virtio_blk_ids,
    .probe = virtio_blk_probe, .remove = virtio_blk_remove,
};

static int virtio_blk_init(void)
{
    first_error = 0;
    int ret = pci_register_driver(&virtio_blk_driver);
    if (ret) return ret;
    if (!bound_disks && first_error) {
        pci_unregister_driver(&virtio_blk_driver);
        return first_error;
    }
    return 0;
}

static void virtio_blk_exit(void)
{
    pci_unregister_driver(&virtio_blk_driver);
}
block_initcall(virtio_blk_init);
module_exit(virtio_blk_exit);
MODULE_LICENSE("Apache-2.0");
MODULE_DESCRIPTION("ReliefNT modern VirtIO PCI block transport");
#ifndef MODULE
MODULE_ALIAS("pci:v00001AF4d00001042sv*sd*bc*sc*i*");
MODULE_ALIAS("pci:v00001AF4d00001001sv*sd*bc*sc*i*");
#endif
