/* SPDX-License-Identifier: Apache-2.0 */
#include <asm/processor.h>
#include "ehci.h"
#include <linux/printk.h>
#include <linux/slab.h>


/** @brief Read one operational register in the controller's retained UC BAR. */
uint32_t ehci_read(struct ehci_hcd *controller, unsigned offset)
{ return readl(controller->operational + offset); }

/** @brief Publish a register write and flush posted MMIO through a readback. */
void ehci_write(struct ehci_hcd *controller, unsigned offset, uint32_t value)
{
    writel(value, controller->operational + offset);
    (void)readl(controller->operational + offset);
}

/** @brief Bound a hardware handshake even if a device never changes its register. */
int ehci_wait(struct ehci_hcd *controller, unsigned offset, uint32_t mask,
               uint32_t wanted, unsigned milliseconds)
{
    u32 value;
    return read_poll_timeout_atomic(ehci_read, value, (value & mask) == wanted, 1,
                                    (u64)milliseconds * 1000u, false, controller, offset);
}

/** @brief Take firmware's standard EHCI ownership semaphore before touching RUN. */
static int take_ownership(struct pci_dev *pci, uint32_t hcc)
{
    uint8_t offset = hcc >> 8; uint64_t visited = 0;
    for (unsigned n = 0; offset && n < 48; ++n) {
        if (offset < 0x40 || (offset & 3u) || (visited & (1ull << (offset / 4)))) return -EINVAL;
        visited |= 1ull << (offset / 4);
        uint32_t cap;
        if (pci_read_config_dword(pci, offset, &cap)) return -EIO;
        if ((cap & 0xffu) == 1) {
            if (offset > 0xf8) return -EINVAL;
            if (pci_write_config_dword(pci, offset, cap | (1u << 24))) return -EIO;
            for (unsigned waited = 0;; ++waited) {
                u32 semaphore;
                if (pci_read_config_dword(pci, offset, &semaphore)) return -EIO;
                if (!(semaphore & (1u << 16))) break;
                if (waited == 100) return -EBUSY;
                mdelay(10);
            }
            /* USBLEGCTLSTS: disable SMI enables, acknowledge only status bits. */
            if (pci_write_config_dword(pci, offset + 4, 0xe0000000u)) return -EIO;
        }
        offset = cap >> 8;
    }
    return offset ? -EINVAL : 0;
}

/** @brief Halt the engine and confirm that it cannot issue new PCI DMA. */
int ehci_halt(struct ehci_hcd *controller)
{
    ehci_write(controller,EHCI_INTR,0);
    ehci_write(controller,EHCI_CMD,0);
    int halted = ehci_wait(controller,EHCI_STATUS,EHCI_HALTED,EHCI_HALTED,100);
    u16 command;
    pci_clear_master(controller->pdev);
    if (pci_read_config_word(controller->pdev, PCI_COMMAND, &command) ||
        (command & PCI_COMMAND_MASTER)) return -EIO;
    return halted;
}

static void ehci_shutdown(struct usb_hcd *hcd)
{
    ehci_halt(hcd_to_ehci(hcd));
}

static void ehci_stop(struct usb_hcd *hcd)
{
    struct ehci_hcd *controller = hcd_to_ehci(hcd);
    __atomic_store_n(&controller->failed, true, __ATOMIC_RELEASE);
    int rc = ehci_halt(controller);
    if (!rc) ehci_write(controller, EHCI_CONFIGFLAG, 0);
    if (rc || !pci_wait_for_pending_transaction(controller->pdev)) {
        controller->pdev->error_state = pci_channel_io_perm_failure;
        pr_err("[usb] EHCI %s did not halt, keeping DMA buffers\n", pci_name(controller->pdev));
        return;
    }
    ehci_free_async(controller);
    if (controller->dma)
        dma_free_coherent(&controller->pdev->dev, sizeof(*controller->dma),
                          controller->dma, controller->dma_phys);
    controller->dma = NULL;
}

static int ehci_setup(struct usb_hcd *hcd)
{
    int rc;
    if (hcd->rsrc_len < 0x10 || hcd->rsrc_len > UINT32_MAX) return -ENODEV;
    struct pci_dev *pci = to_pci_dev(hcd->self.controller);
    struct ehci_hcd *controller = hcd_to_ehci(hcd);
    u8 __iomem *mapping = hcd->regs;
    u32 header = readl(mapping), hcs = readl(mapping + 4), hcc = readl(mapping + 8);
    unsigned int cap_length = header & 0xffu, ports = hcs & EHCI_MAX_PORTS;
    if (cap_length < 0x10 || cap_length > 0x80 || (cap_length & 3) ||
        (header >> 16) < 0x100 || !ports ||
        cap_length + EHCI_PORTSC + ports * sizeof(u32) > hcd->rsrc_len)
        return -EINVAL;
    rc = take_ownership(pci, hcc);
    if (rc) return rc;
    controller->pdev = pci;
    controller->mapping = mapping;
    controller->operational = mapping + cap_length;
    controller->mapping_bytes = hcd->rsrc_len;
    controller->port_count = ports;
    controller->per_port_power = !!(hcs & BIT(4));
    hcd->self.root_hub->maxchild = ports;
    return ehci_halt(controller);
}

static int ehci_run(struct ehci_hcd *controller)
{
    struct pci_dev *pci = controller->pdev;
    int rc;
    ehci_write(controller,EHCI_CONFIGFLAG,0);
    ehci_write(controller,EHCI_CMD,EHCI_RESET);
    rc = ehci_wait(controller,EHCI_CMD,EHCI_RESET,0,100); if (rc) return rc;
    rc = dma_set_mask_and_coherent(&pci->dev, DMA_BIT_MASK(32));
    if (rc) return rc;
    controller->dma = dma_alloc_coherent(&pci->dev, sizeof(*controller->dma),
                                         &controller->dma_phys, GFP_KERNEL);
    if (!controller->dma) return -ENOMEM;
    if (((uintptr_t)controller->dma | controller->dma_phys) & 4095u) return -EIO;
    ehci_schedule_init(controller);
    controller->failed=false;
    pci_set_master(pci);
    if (!pci->is_busmaster) return -EIO;
    ehci_write(controller,EHCI_INTR,0);
    ehci_write(controller,EHCI_STATUS,0x3fu);
    ehci_write(controller,EHCI_CMD,EHCI_RUN | 8u << 16);
    rc = ehci_wait(controller,EHCI_STATUS,EHCI_HALTED,0,100); if (rc) return rc;
    ehci_write(controller,EHCI_CONFIGFLAG,1);
    for (unsigned port=0;port<controller->port_count;++port) {
        uint32_t value=ehci_read(controller,EHCI_PORTSC+4*port)&~EHCI_PORT_W1C;
        if (controller->per_port_power) value|=EHCI_PORT_POWER;
        ehci_write(controller,EHCI_PORTSC+4*port,value);
    }
    mdelay(20);
    pr_info("[usb] EHCI %s ports=%u USB2 highspeed enabled\n",
            pci_name(pci), controller->port_count);
    return 0;
}

static int ehci_get_frame(struct usb_hcd *hcd)
{
    return (ehci_read(hcd_to_ehci(hcd), EHCI_FRINDEX) >> 3) & (EHCI_FRAME_COUNT - 1);
}

static int ehci_start(struct usb_hcd *hcd)
{
    struct ehci_hcd *controller = hcd_to_ehci(hcd);
    spin_lock_init(&controller->lock);
    INIT_LIST_HEAD(&controller->async);
    INIT_LIST_HEAD(&controller->intr_qh_list);
    INIT_LIST_HEAD(&controller->retired);
    int rc = ehci_run(controller);
    if (rc) {
        ehci_stop(hcd);
        return rc;
    }
    hcd->uses_new_polling = 1;
    set_bit(HCD_FLAG_POLL_RH, &hcd->flags);
    return 0;
}

static const struct hc_driver ehci_driver = {
    .description = "ehci_hcd",
    .product_desc = "EHCI Host Controller",
    .hcd_priv_size = sizeof(struct ehci_hcd),
    .flags = HCD_MEMORY | HCD_DMA | HCD_USB2,
    .reset = ehci_setup,
    .start = ehci_start,
    .stop = ehci_stop,
    .shutdown = ehci_shutdown,
    .get_frame_number = ehci_get_frame,
    .hub_control = ehci_hub_control,
    .hub_status_data = ehci_hub_status_data,
    .clear_tt_buffer_complete = ehci_clear_tt_buffer_complete,
    .urb_enqueue = ehci_urb_enqueue,
    .urb_dequeue = ehci_urb_dequeue,
    .endpoint_disable = ehci_endpoint_disable,
    .endpoint_reset = ehci_endpoint_reset,
};

static const struct pci_device_id host_ids[] = {
    { PCI_DEVICE_CLASS(PCI_CLASS_SERIAL_USB_EHCI, 0xffffff) },
    { }
};
MODULE_DEVICE_TABLE(pci, host_ids);

static int ehci_pci_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    (void)id;
    return usb_hcd_pci_probe(pdev, &ehci_driver);
}

static struct pci_driver ehci_pci_driver = {
    .name = "ehci_hcd", .id_table = host_ids, .probe = ehci_pci_probe,
    .remove = usb_hcd_pci_remove, .shutdown = usb_hcd_pci_shutdown,
};

module_pci_driver(ehci_pci_driver);
MODULE_LICENSE("Apache-2.0");
MODULE_DESCRIPTION("EHCI USB host controller");
