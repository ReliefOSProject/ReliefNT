#include "../disk.h"
#include <reliefnt/console.h>
/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/storage_request.h>
#include "ahci.h"
#include "../../../block/core/storage_core_api.h"
#include <reliefnt/module.h>
#include <linux/pci.h>
#include <reliefnt/heap.h>
#include <linux/errno.h>
#include <stddef.h>

struct ahci_disk {
    struct ahci_disk *next;
    struct ahci_hba_port *port;
    struct storage_disk registration;
};

/** @brief Dispatch one bounded request while the transport and disk are pinned.
 * Every attempt completes here. Pending reads retain only device-owned storage.
 */
static blk_status_t ahci_queue_rq(struct blk_mq_hw_ctx *hctx, const struct blk_mq_queue_data *bd)
{
    struct request *rq = bd->rq;
    struct ahci_disk *disk = hctx->queue->queuedata;
    struct storage_extent x = {0};
    blk_mq_start_request(rq);
    int rc = storage_request_extent(rq, &x);
    if (!rc) {
        bool optical = disk->registration.info.flags & BLOCK_DEVICE_OPTICAL;
        if (req_op(rq) == REQ_OP_FLUSH)
            rc = optical ? 0 : ahci_flush_cache(disk->port);
        else if (req_op(rq) == REQ_OP_WRITE)
            rc = optical ? -EROFS : ahci_write_lba_retry(disk->port, x.first, x.count, x.buffer);
        else
            rc = optical ? ahci_read_atapi_blocks_retry(disk->port, x.first, x.count, x.buffer) :
                           ahci_read_lba_retry(disk->port, x.first, x.count, x.buffer);
    }
    return storage_end_request(rq, rc);
}

static const struct blk_mq_ops ahci_mq_ops = { .queue_rq = ahci_queue_rq };
static const struct block_device_operations ahci_fops = {
    .owner = THIS_MODULE,
};

/** @brief Discard only this port's pending task command without touching task memory.
 * @param context Stable pinned disk. @param pid Exiting task identity.
 * Transport exclusion supplied by caller; shared driver cancellation is idempotent.
 */
static void ahci_disk_cancel(void *context,uint32_t pid)
{ (void)context;ahci_cancel_task(pid); }
static const struct block_transport_operations ahci_operations = { .cancel = ahci_disk_cancel };

/** @brief STOP all implemented engines before releasing any controller memory.
 * @param context Stable controller with new admission and external users closed.
 * @return Zero or -EIO; failed STOP retains BAR, contexts, DMA and module image.
 * Owner cleanup task under execution ownership; no registry/module lock spans
 * bounded hardware waits. All ports are attempted even after one fails.
 */
static int ahci_controller_stop(void *context)
{
    struct ahci_controller *controller=context;int rc=0;
    if (controller->stopped) return 0;
    ahci_interrupt_stop(controller);
    for(unsigned p=0;p<32;++p)if(controller->implemented&(1u<<p))
        if(ahci_stop_port(&controller->abar->ports[p]))rc=-EIO;
    if(!rc) {
        pci_clear_master(controller->pdev);
        controller->stopped = true;
    }
    return rc;
}
/** @brief Free registrations/backing and exact BAR lease only after complete STOP.
 * @param context Owned controller; all registry resources already retired.
 * Cleanup task with execution ownership, no callbacks/users/IRQs can restart it.
 * DMA buffers are consumed before MMIO unmapping and controller heap release.
 */
static void ahci_controller_release(void *context)
{
    struct ahci_controller *controller=context;
    for(unsigned p=0;p<32;++p)if(controller->implemented&(1u<<p))
        ahci_release_stopped_port(&controller->abar->ports[p]);
    while(controller->disks) {
        struct ahci_disk *disk = controller->disks;
        controller->disks = disk->next;
        storage_disk_del(&disk->registration);
        kernel_free(disk);
    }
    pci_iounmap(controller->pdev, controller->abar);
    pci_release_region(controller->pdev, 5);
    kernel_free(controller);
}

/** @brief Decode one fixed-width big-endian SCSI capacity response word.
 * @param bytes Borrowed readable four-byte wire field.
 * @return Native unsigned value; pure arithmetic, no lock or ownership changes.
 */
static uint32_t ahci_be32(const uint8_t *bytes)
{ return (uint32_t)bytes[0]<<24|(uint32_t)bytes[1]<<16|(uint32_t)bytes[2]<<8|bytes[3]; }

/** @brief Probe capacity then publish one disk independently of any filesystem.
 * @param controller Owned STOP-clean controller/BAR with busmaster enabled.
 * @param port Implemented attached port index, below 32.
 * @return Zero or allocation/geometry/native I/O error. Init task under execution
 * ownership; descriptor context is linked before publication and cleanup ledger
 * predates hardware DMA. Registration itself creates no module self-pin.
 */
static int ahci_probe_disk(struct ahci_controller *controller,unsigned port)
{
    struct ahci_hba_port *p=&controller->abar->ports[port];
    bool optical;
    int rc = ahci_probe_port(p, &controller->pdev->dev, &optical);
    if(rc)return rc;
    controller->ports[port]=ahci_dma_find(p);
    struct block_device_info info={.block_size=optical ? 2048u : 512u,.max_blocks=optical ? 32u : AHCI_MAX_SECTORS,
        .transport=STORAGE_TRANSPORT_AHCI,.bus=controller->bus,.slot=controller->slot,
        .function=controller->function,.port=port};
    if(optical) {
        uint8_t response[8];rc=ahci_read_capacity(p,response);if(rc)return rc;
        if(ahci_be32(response+4)!=2048 || ahci_be32(response)==UINT32_MAX)return -EOPNOTSUPP;
        info.blocks=(uint64_t)ahci_be32(response)+1u;
        info.flags=BLOCK_DEVICE_READ_ONLY|BLOCK_DEVICE_REMOVABLE|BLOCK_DEVICE_OPTICAL;
        storage_copy_text(info.model,sizeof(info.model),"SATA ATAPI optical drive");
    } else {
        uint16_t identify[256];rc=ahci_identify_device(p,identify);if(rc)return rc;
        if(!(identify[83]&(1u<<10)))return -EOPNOTSUPP;
        if((identify[106]&0xc000u)==0x4000u && (identify[106]&(1u<<12)) &&
            ((uint32_t)identify[117]|(uint32_t)identify[118]<<16)!=256u)return -EOPNOTSUPP;
        info.blocks=(uint64_t)identify[100]|(uint64_t)identify[101]<<16|
            (uint64_t)identify[102]<<32|(uint64_t)identify[103]<<48;
        if(!info.blocks || info.blocks>(1ull<<48))return -EOPNOTSUPP;
        /* In synchronous mode retries end in STOP or retain quarantined,
         * driver-owned DMA; the existing port context supplies all buffers. */
        info.flags|=BLOCK_DEVICE_SWAP_SAFE;
        for(unsigned i=0;i<20;++i){info.model[2*i]=identify[27+i]>>8;info.model[2*i+1]=identify[27+i];}
        for(unsigned i=40;i && info.model[i-1]==' ';--i)info.model[i-1]=0;
    }
    struct ahci_disk *disk=kernel_malloc(sizeof(*disk));if(!disk)return -ENOMEM;
    *disk = (struct ahci_disk){.next=controller->disks, .port=p, .registration.info=info};
    controller->disks = disk;
    rc = storage_disk_add(&disk->registration, &controller->pdev->dev, &ahci_fops,
                          &ahci_mq_ops, disk, &ahci_operations);
    if(!rc)console_info("[ahci] registered pci=%u:%u.%u port=%u blocks=%llu block_size=%u model=%s\n",
        info.bus,info.slot,info.function,port,(unsigned long long)info.blocks,info.block_size,info.model);
    return rc;
}

/** @brief Map only the implemented AHCI BAR extent and take over stopped engines.
 * @param pdev Exact class-validated PCI function, borrowed during probe.
 * @return Zero or probe/STOP/allocation errno; failed STOP retains ledger/code.
 * Init task under execution ownership, before any registration is admitted.
 * ABAR is BAR5 (32-bit, last BAR); configuration offset 0x28 is never its high
 * word. Memory decode/BME ordering keeps firmware DMA off until STOP/owned CLBs.
 */
static int ahci_probe_controller(struct pci_dev *pdev)
{
    uint16_t command;
    if (pci_read_config_word(pdev, PCI_COMMAND, &command) ||
        pci_write_config_word(pdev, PCI_COMMAND, (command | PCI_COMMAND_MEMORY) & ~PCI_COMMAND_MASTER))
        return -EIO;
    if (!(pci_resource_flags(pdev, 5) & IORESOURCE_MEM)) return -EOPNOTSUPP;
    uint64_t bytes = pci_resource_len(pdev, 5);
    if (bytes > sizeof(struct ahci_hba_mem)) bytes = sizeof(struct ahci_hba_mem);
    int rc = pci_request_region(pdev, 5, "ahci");
    if (rc) return rc;
    struct ahci_hba_mem *abar = pci_iomap(pdev, 5, bytes);
    if (!abar) {
        pci_release_region(pdev, 5);
        return -ENOMEM;
    }
    const size_t port_base=offsetof(struct ahci_hba_mem,ports);
    if(bytes<port_base) {
        pci_iounmap(pdev, abar); pci_release_region(pdev, 5);
        return -EOPNOTSUPP;
    }
    u64 mask = (readl(&abar->cap) & (1u << 31)) ? DMA_BIT_MASK(64) : DMA_BIT_MASK(32);
    rc = dma_set_mask_and_coherent(&pdev->dev, mask);
    if (rc) {
        pci_iounmap(pdev, abar);
        pci_release_region(pdev, 5);
        return rc;
    }
    uint32_t implemented = readl(&abar->pi);
    unsigned ports=32;while(ports && !(implemented&(1u<<(ports-1))))--ports;
    if(bytes<port_base+ports*sizeof(abar->ports[0])) {
        pci_iounmap(pdev, abar); pci_release_region(pdev, 5);
        return -EOPNOTSUPP;
    }
    struct ahci_controller *controller=kernel_malloc(sizeof(*controller));
    if(!controller){pci_iounmap(pdev, abar); pci_release_region(pdev, 5);return -ENOMEM;}
    *controller=(struct ahci_controller){.pdev=pdev,.abar=abar,.bytes=bytes,.implemented=implemented,
        .bus=pdev->bus->number,.slot=PCI_SLOT(pdev->devfn),.function=PCI_FUNC(pdev->devfn)};
    rc=module_add_resource(THIS_MODULE,ahci_controller_stop,ahci_controller_release,controller);
    if(rc){pci_iounmap(pdev, abar); pci_release_region(pdev, 5);kernel_free(controller);return rc;}
    abar->ghc=(abar->ghc|AHCI_GHC_AE)&~2u;
    for(unsigned p=0;p<32;++p)if(implemented&(1u<<p))abar->ports[p].ie=0;
    rc=ahci_controller_stop(controller);
    if(rc)return rc;
    pci_set_master(pdev);
    if (!pdev->is_busmaster) {
        if (!THIS_MODULE) ahci_controller_release(controller);
        return -EIO;
    }
    pci_set_drvdata(pdev, controller);
    controller->stopped = false;
    for(unsigned p=0;p<32;++p)if(implemented&(1u<<p)) {
        struct ahci_hba_port *port=&abar->ports[p];
        unsigned det=port->ssts&AHCI_PORT_DET_MASK;
        if(det!=AHCI_PORT_DET_PRESENT && det!=AHCI_PORT_DET_NO_LINK)continue;
        int result=ahci_probe_disk(controller,p);
        if(result)console_warn("[ahci] unavailable pci=%u:%u.%u port=%u status=%d ssts=0x%x sig=0x%x tfd=0x%x\n",
            pdev->bus->number,PCI_SLOT(pdev->devfn),PCI_FUNC(pdev->devfn),p,result,port->ssts,port->sig,port->tfd);
    }
    ahci_interrupt_start(controller);
    console_info("[ahci] controller pci=%u:%u.%u irq=%s\n",controller->bus,
        controller->slot,controller->function,controller->irq_handle ? "msi" : "poll");
    return 0;
}

static const struct pci_device_id ahci_ids[] = {
    { PCI_DEVICE_CLASS(PCI_CLASS_STORAGE_SATA_AHCI, 0xffffff) },
    { }
};
MODULE_DEVICE_TABLE(pci, ahci_ids);

static int first_error;
static unsigned int bound_controllers;

static int ahci_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    (void)id;
    int rc = ahci_probe_controller(pdev);
    if (rc) {
        if (!first_error) first_error = rc;
        console_warn("[ahci] %s probe failed (%d)\n", pci_name(pdev), rc);
    } else {
        ++bound_controllers;
    }
    return rc;
}

static void ahci_remove(struct pci_dev *pdev)
{
    --bound_controllers;
    struct ahci_controller *c = pci_get_drvdata(pdev);
    pci_set_drvdata(pdev, NULL);
    for (struct ahci_disk *disk = c->disks; disk; disk = disk->next)
        storage_disk_del(&disk->registration);
    /* The module ledger performs the fallible STOP before module_exit.
     * Direct unbind must never release DMA still owned by a command. */
    if (!ahci_controller_stop(c) && !THIS_MODULE) ahci_controller_release(c);
}

static struct pci_driver ahci_driver = {
    .name = "ahci", .id_table = ahci_ids,
    .probe = ahci_probe, .remove = ahci_remove,
};

/* Keep block-init ordering and report a hard probe failure when no function
 * bound. A failed init does not receive module_exit, so unbind here. */
static int ahci_init(void)
{
    first_error = 0;
    int rc = pci_register_driver(&ahci_driver);
    if (rc) return rc;
    if (!bound_controllers && first_error) {
        pci_unregister_driver(&ahci_driver);
        return first_error;
    }
    return 0;
}

static void ahci_exit(void)
{
    pci_unregister_driver(&ahci_driver);
}

module_init(ahci_init);
module_exit(ahci_exit);
MODULE_LICENSE("Apache-2.0");
MODULE_DESCRIPTION("ReliefNT AHCI ATA and ATAPI block transport");
#ifndef MODULE
MODULE_ALIAS("pci:v*d*sv*sd*bc01sc06i01*");
#endif
