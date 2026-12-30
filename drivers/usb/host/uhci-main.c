/* SPDX-License-Identifier: Apache-2.0 */
#include "uhci-hcd.h"

static int uhci_halt(struct uhci_hcd *uhci)
{
    struct pci_dev *pdev = to_pci_dev(uhci_to_hcd(uhci)->self.controller);
    uhci_writew(uhci, 0, USBINTR);
    uhci_writew(uhci, 0, USBCMD);
    pci_clear_master(pdev);
    for (unsigned int attempt = 0; attempt < 100; ++attempt) {
        if (uhci_readw(uhci, USBSTS) & USBSTS_HCH) return 0;
        msleep(1);
    }
    return -ETIMEDOUT;
}

static int uhci_reset(struct usb_hcd *hcd)
{
    struct uhci_hcd *uhci = hcd_to_uhci(hcd);
    if (hcd->rsrc_len < USBPORTSC1 + 4 || hcd->rsrc_start > 0xffff) return -ENODEV;
    uhci->io_addr = hcd->rsrc_start;
    spin_lock_init(&uhci->lock);
    INIT_LIST_HEAD(&uhci->qh_list);
    INIT_LIST_HEAD(&uhci->retired);
    int ret = dma_set_mask_and_coherent(hcd->self.sysdev, DMA_BIT_MASK(32));
    if (ret) return ret;
    ret = uhci_halt(uhci);
    if (ret) return ret;
    uhci_writew(uhci, USBCMD_HCRESET, USBCMD);
    for (unsigned int i = 0; uhci_readw(uhci, USBCMD) & USBCMD_HCRESET; ++i) {
        if (i >= 1000) return -ETIMEDOUT;
        udelay(10);
    }
    for (unsigned int n = 0; n < UHCI_RH_MAXCHILD && USBPORTSC1 + 2 * n + 2 <= hcd->rsrc_len; ++n) {
        u16 value = uhci_readw(uhci, USBPORTSC1 + 2 * n);
        if (!(value & BIT(7)) || value == 0xffff) break;
        ++uhci->rh_numports;
    }
    if (uhci->rh_numports < 2) uhci->rh_numports = 2;
    hcd->self.root_hub->maxchild = uhci->rh_numports;
    return 0;
}

static void uhci_stop(struct usb_hcd *hcd)
{
    struct uhci_hcd *uhci = hcd_to_uhci(hcd);
    struct pci_dev *pdev = to_pci_dev(hcd->self.controller);
    uhci->running = false;
    int rc = uhci_halt(uhci);
    u16 command;
    if (rc || pci_read_config_word(pdev, PCI_COMMAND, &command) ||
        (command & PCI_COMMAND_MASTER) || !pci_wait_for_pending_transaction(pdev)) {
        pdev->error_state = pci_channel_io_perm_failure;
        pr_err("[usb] UHCI %s failed to drain DMA, retaining schedule\n", pci_name(pdev));
        return;
    }
    uhci_free_schedule(uhci);
    if (uhci->schedule)
        dma_free_coherent(hcd->self.sysdev, sizeof(*uhci->schedule), uhci->schedule,
                          uhci->frame_dma_handle);
    uhci->schedule = NULL;
}

static int uhci_start(struct usb_hcd *hcd)
{
    struct uhci_hcd *uhci = hcd_to_uhci(hcd);
    struct pci_dev *pdev = to_pci_dev(hcd->self.controller);
    uhci->schedule = dma_alloc_coherent(hcd->self.sysdev, sizeof(*uhci->schedule),
                                        &uhci->frame_dma_handle, GFP_KERNEL);
    if (!uhci->schedule) return -ENOMEM;
    uhci_init_schedule(uhci);
    outl(uhci->frame_dma_handle, uhci->io_addr + USBFLBASEADD);
    uhci_writew(uhci, 0, USBFRNUM);
    outb(0x40, uhci->io_addr + USBSOF);
    uhci_writew(uhci, 0x1f, USBSTS);
    pci_set_master(pdev);
    if (!pdev->is_busmaster) {
        uhci_stop(hcd);
        return -EIO;
    }
    uhci_writew(uhci, USBCMD_RS | USBCMD_CF | USBCMD_MAXP, USBCMD);
    uhci->running = true;
    hcd->uses_new_polling = 1;
    set_bit(HCD_FLAG_POLL_RH, &hcd->flags);
    return 0;
}

static void uhci_shutdown(struct usb_hcd *hcd)
{
    struct uhci_hcd *uhci = hcd_to_uhci(hcd);
    uhci->running = false;
    uhci_halt(uhci);
}

static const struct hc_driver uhci_driver = {
    .description = "uhci_hcd", .product_desc = "UHCI Host Controller",
    .hcd_priv_size = sizeof(struct uhci_hcd),
    .flags = HCD_DMA | HCD_USB11,
    .reset = uhci_reset, .start = uhci_start, .stop = uhci_stop, .shutdown = uhci_shutdown,
    .get_frame_number = uhci_get_frame_number,
    .urb_enqueue = uhci_urb_enqueue, .urb_dequeue = uhci_urb_dequeue,
    .endpoint_disable = uhci_endpoint_disable,
    .hub_control = uhci_hub_control, .hub_status_data = uhci_hub_status_data,
};

static const struct pci_device_id uhci_pci_ids[] = {
    { PCI_DEVICE_CLASS(PCI_CLASS_SERIAL_USB_UHCI, 0xffffff) },
    { }
};
MODULE_DEVICE_TABLE(pci, uhci_pci_ids);

static int uhci_pci_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    (void)id;
    return usb_hcd_pci_probe(pdev, &uhci_driver);
}

static struct pci_driver uhci_pci_driver = {
    .name = "uhci_hcd", .id_table = uhci_pci_ids, .probe = uhci_pci_probe,
    .remove = usb_hcd_pci_remove, .shutdown = usb_hcd_pci_shutdown,
};
module_pci_driver(uhci_pci_driver);
MODULE_LICENSE("Apache-2.0");
MODULE_DESCRIPTION("UHCI USB 1.1 host controller");
