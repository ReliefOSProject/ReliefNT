/* SPDX-License-Identifier: Apache-2.0 */
#include <asm/processor.h>
#include "xhci.h"
#include <linux/printk.h>
#include <linux/slab.h>

#define XHCI_CMD 0x00u
#define XHCI_STATUS 0x04u
#define XHCI_PAGESIZE 0x08u
#define XHCI_HALTED 1u
#define XHCI_HCRST 2u
#define XHCI_CNR (1u<<11)


u32 xhci_read(struct xhci_hcd *xhci,u32 offset)
{ return readl(xhci->mapping + offset); }
void xhci_write(struct xhci_hcd *xhci,u32 offset,u32 value)
{
    writel(value, xhci->mapping + offset);
    (void)readl(xhci->mapping + offset);
}
void xhci_write64(struct xhci_hcd *xhci,u32 offset,u64 value)
{
    if(xhci_mmio_address(xhci->mapping,offset,value,xhci->dma_mask==UINT64_MAX))
        __atomic_store_n(&xhci->stop.failed,true,__ATOMIC_RELEASE);
}
int xhci_wait(struct xhci_hcd *xhci,u32 offset,u32 mask,
              u32 value,unsigned milliseconds)
{
    u32 reg;
    return read_poll_timeout_atomic(xhci_read, reg, (reg & mask) == value, 1,
                                    (u64)milliseconds * 1000, false, xhci, offset);
}

int xhci_dma_alloc(struct xhci_hcd *xhci,struct xhci_dma *dma,u32 pages)
{
    if (!xhci || !dma || !pages || dma->physical)return -EINVAL;
    struct device *dev = &xhci->pdev->dev;
    dma_addr_t physical;
    size_t len = (size_t)pages * 4096u;
    void *cpu = dma_alloc_coherent(dev, len, &physical, GFP_KERNEL);
    if (!cpu) return -ENOMEM;
    if ((physical & 4095u) || ((uintptr_t)cpu & 4095u)) {
        dma_free_coherent(dev, len, cpu, physical);
        return -EIO;
    }
    *dma = (struct xhci_dma){.dev = dev, .physical = physical, .pages = pages, .cpu = cpu};
    return 0;
}
void xhci_dma_release(struct xhci_dma *dma)
{
    if (dma->cpu && !pci_dev_is_disconnected(to_pci_dev(dma->dev)))
        dma_free_coherent(dma->dev, (size_t)dma->pages * 4096u, dma->cpu, dma->physical);
    *dma = (struct xhci_dma){0};
}

static int firmware_read(void *context,u32 offset,u32 *value)
{
    struct xhci_hcd *xhci=context;
    if (offset>xhci->mapping_bytes-4u)return -EOPNOTSUPP;
    *value=xhci_read(xhci,offset);
    return 0;
}
static int firmware_write32(void *context,u32 offset,u32 value)
{
    struct xhci_hcd *xhci=context;
    if (offset>xhci->mapping_bytes-4u)return -EOPNOTSUPP;
    xhci_write(xhci,offset,value);
    return 0;
}
static int firmware_write8(void *context,u32 offset,u8 value)
{
    struct xhci_hcd *xhci=context;
    if (offset>=xhci->mapping_bytes)return -EOPNOTSUPP;
    volatile u8 *reg=xhci->mapping+offset;
    writeb(value, reg); (void)readb(reg);
    return 0;
}

int xhci_halt(struct xhci_hcd *xhci)
{
    if (!xhci->owned || xhci->stop.stopped) return 0;
    __atomic_store_n(&xhci->stop.failed, true, __ATOMIC_RELEASE);
    unsigned int op = xhci->operational;
    int rc = xhci_wait(xhci, op + XHCI_STATUS, XHCI_CNR, 0, 1000);
    if (!rc) {
        xhci_write(xhci, op + XHCI_CMD, 0);
        rc = xhci_wait(xhci, op + XHCI_STATUS, XHCI_HALTED, XHCI_HALTED, 1000);
    }
    pci_clear_master(xhci->pdev);
    u16 command;
    if (pci_read_config_word(xhci->pdev, PCI_COMMAND, &command) ||
        (command & PCI_COMMAND_MASTER) || !pci_wait_for_pending_transaction(xhci->pdev))
        return -EIO;
    xhci->stop.stopped = !rc;
    return rc;
}

static void xhci_shutdown(struct usb_hcd *hcd)
{
    xhci_halt(hcd_to_xhci(hcd));
}

static void xhci_stop(struct usb_hcd *hcd)
{
    struct xhci_hcd *xhci = hcd_to_xhci(hcd);
    if (!usb_hcd_is_primary_hcd(hcd)) return;
    int rc = xhci_halt(xhci);
    if (rc) {
        xhci->pdev->error_state = pci_channel_io_perm_failure;
        pr_err("[usb] xHCI %s failed to halt, keeping DMA buffers (%d)\n",
               pci_name(xhci->pdev), rc);
    }
    xhci_giveback_urbs(xhci);
    for (unsigned int slot = 1; slot <= xhci->max_slots; ++slot)
        xhci_free_virt_device(xhci, slot);
    xhci_free_port_arrays(xhci);
    xhci_dma_release(&xhci->scratch_pages);xhci_dma_release(&xhci->scratch_array);
    xhci_dma_release(&xhci->erst);
    xhci_dma_release(&xhci->events);xhci_dma_release(&xhci->commands);
    xhci_dma_release(&xhci->dcbaa);
}

static int controller_handoff(struct xhci_hcd *xhci,u32 header,u32 hcs)
{
    if ((header>>16)<0x100u)return -EINVAL;
    u32 hcc=xhci_read(xhci,0x10);
    u32 doorbells=xhci_read(xhci,0x14),runtime=xhci_read(xhci,0x18);
    struct xhci_geometry geometry;
    int rc=xhci_geometry_init(header&0xffu,hcs,doorbells,runtime,xhci->mapping_bytes,&geometry);
    if (rc)return rc;

    u32 legacy,cap_extent;
    rc=xhci_firmware_extent(firmware_read,xhci,&geometry,hcc,&legacy,&cap_extent);
    if (rc) {
        pr_warn("[usb] xHCI firmware capability walk error=%d xecp=0x%x bar_bytes=%u\n",
                     rc,(hcc>>16)*4u,geometry.bar_bytes);
        return rc;
    }
    xhci->operational=geometry.operational;
    xhci->doorbells=geometry.doorbells;xhci->runtime=geometry.runtime;
    xhci->max_ports=(u8)(hcs>>24);xhci->max_slots=(u8)hcs;
    xhci->stride=(hcc&(1u<<2)) ? 64 : 32;
    xhci->dma_mask=(hcc&1u) ? UINT64_MAX : UINT32_MAX;
    xhci->per_port_power=(hcc&(1u<<3))!=0;
    rc=xhci_protocol_parse((volatile u32 *)xhci->mapping,cap_extent,
                           (hcc>>16)*4u,xhci->max_ports,xhci->port_caps);
    if (rc)return rc;
    return xhci_firmware_handoff(firmware_read,firmware_write8,firmware_write32,
                                 xhci,legacy,&xhci->owned);
}

static int xhci_setup(struct usb_hcd *hcd)
{
    struct xhci_hcd *xhci = hcd_to_xhci(hcd);
    struct pci_dev *pci = to_pci_dev(hcd->self.controller);
    if (usb_hcd_is_primary_hcd(hcd)) {
        if (hcd->rsrc_len < 4096 || hcd->rsrc_len > UINT32_MAX) return -ENODEV;
        xhci->pdev = pci;
        xhci->main_hcd = hcd;
        xhci->mapping = hcd->regs;
        xhci->mapping_bytes = hcd->rsrc_len;
        spin_lock_init(&xhci->lock);
        INIT_LIST_HEAD(&xhci->cmd_list);
        INIT_LIST_HEAD(&xhci->giveback);
        u32 header = xhci_read(xhci, 0), hcs = xhci_read(xhci, 4);
        int rc = controller_handoff(xhci, header, hcs);
        if (rc) return rc;
        rc = xhci_halt(xhci);
        if (rc) return rc;
        rc = dma_set_mask_and_coherent(&pci->dev, xhci->dma_mask);
        if (rc) return rc;
        rc = xhci_setup_port_arrays(xhci);
        if (rc) return rc;
    }
    struct xhci_hub *rhub = usb_hcd_is_primary_hcd(hcd) && xhci->usb2_rhub.num_ports ?
                            &xhci->usb2_rhub : &xhci->usb3_rhub;
    rhub->hcd = hcd;
    hcd->self.sg_tablesize = XHCI_TD_MAX_TRBS;
    hcd->speed = rhub->maj_rev == 2 ? HCD_USB2 : rhub->min_rev >= 0x20 ? HCD_USB32 :
                 rhub->min_rev >= 0x10 ? HCD_USB31 : HCD_USB3;
    hcd->self.root_hub->maxchild = rhub->num_ports;
    return 0;
}

static int xhci_run(struct xhci_hcd *xhci)
{
    struct pci_dev *pci = xhci->pdev;
    int rc;
    u32 cap_length=xhci->operational,hcs2=xhci_read(xhci,8);
    xhci_write(xhci,cap_length+XHCI_CMD,XHCI_HCRST);
    rc=xhci_wait(xhci,cap_length+XHCI_CMD,XHCI_HCRST,0,1000);if(rc)return rc;
    rc=xhci_wait(xhci,cap_length+XHCI_STATUS,XHCI_CNR,0,1000);if(rc)return rc;
    if (!(xhci_read(xhci,cap_length+XHCI_PAGESIZE)&1u))return -EOPNOTSUPP;
    unsigned scratch=((hcs2>>27)&31u)|(((hcs2>>21)&31u)<<5);
    if (scratch>512)return -EOPNOTSUPP;
    if ((rc=xhci_dma_alloc(xhci,&xhci->dcbaa,1)) ||
        (rc=xhci_dma_alloc(xhci,&xhci->commands,1)) ||
        (rc=xhci_dma_alloc(xhci,&xhci->events,1)) ||
        (rc=xhci_dma_alloc(xhci,&xhci->erst,1)))return rc;
    if (scratch && ((rc=xhci_dma_alloc(xhci,&xhci->scratch_array,1)) ||
                    (rc=xhci_dma_alloc(xhci,&xhci->scratch_pages,scratch))))return rc;
    rc=xhci_scratchpad_layout(xhci->dcbaa.cpu,xhci->scratch_array.cpu,scratch,
                              xhci->scratch_array.physical,xhci->scratch_pages.physical,
                              xhci->dma_mask==UINT64_MAX);if(rc)return rc;
    rc=xhci_ring_init(&xhci->command_ring,xhci->commands.cpu,
                      xhci->commands.physical,256);if(rc)return rc;
    u32 *erst=xhci->erst.cpu;
    erst[0]=(u32)xhci->events.physical;erst[1]=(u32)(xhci->events.physical>>32);
    erst[2]=XHCI_EVENT_COUNT;xhci->event_cycle=1;
    rc=xhci_start_rings(xhci);if(rc)return rc;
    pr_info("[usb] xHCI %s ports=%u slots=%u context=%u ac64=%u scratchpads=%u\n",
            pci_name(pci), xhci->max_ports, xhci->max_slots, xhci->stride,
            xhci->dma_mask == UINT64_MAX, scratch);
    return 0;
}

static int xhci_start(struct usb_hcd *hcd)
{
    if (usb_hcd_is_primary_hcd(hcd)) {
        int rc = xhci_run(hcd_to_xhci(hcd));
        if (rc) {
            xhci_stop(hcd);
            return rc;
        }
    }
    hcd->uses_new_polling = 1;
    set_bit(HCD_FLAG_POLL_RH, &hcd->flags);
    return 0;
}

static int xhci_get_frame(struct usb_hcd *hcd)
{
    struct xhci_hcd *xhci = hcd_to_xhci(hcd);
    return (xhci_read(xhci, xhci->runtime) & 0x3fff) >> 3;
}

const struct hc_driver xhci_hc_driver = {
    .description = "xhci_hcd", .product_desc = "xHCI Host Controller",
    .hcd_priv_size = sizeof(struct xhci_hcd),
    .flags = HCD_MEMORY | HCD_DMA | HCD_USB3 | HCD_SHARED,
    .reset = xhci_setup, .start = xhci_start, .stop = xhci_stop, .shutdown = xhci_shutdown,
    .get_frame_number = xhci_get_frame,
    .hub_status_data = xhci_hub_status_data, .hub_control = xhci_hub_control,
    .alloc_dev = xhci_alloc_dev, .free_dev = xhci_free_dev,
    .enable_device = xhci_enable_device, .address_device = xhci_address_device,
    .update_hub_device = xhci_update_hub_device,
    .add_endpoint = xhci_add_endpoint, .drop_endpoint = xhci_drop_endpoint,
    .check_bandwidth = xhci_check_bandwidth, .reset_bandwidth = xhci_reset_bandwidth,
    .endpoint_reset = xhci_endpoint_reset,
    .urb_enqueue = xhci_urb_enqueue, .urb_dequeue = xhci_urb_dequeue,
};
