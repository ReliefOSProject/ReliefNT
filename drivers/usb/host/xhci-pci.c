/* SPDX-License-Identifier: Apache-2.0 */
#include "xhci.h"

static const struct pci_device_id pci_ids[] = {
    { PCI_DEVICE_CLASS(PCI_CLASS_SERIAL_USB_XHCI, 0xffffff) },
    { }
};
MODULE_DEVICE_TABLE(pci, pci_ids);

/* Only the primary HCD owns the PCI BAR, IRQ, DMA tables and event ring.
 * A controller that describes just one protocol needs only one bus. */
static int xhci_pci_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    (void)id;
    int rc = usb_hcd_pci_probe(pdev, &xhci_hc_driver);
    if (rc) return rc;
    struct usb_hcd *primary = pci_get_drvdata(pdev);
    struct xhci_hcd *xhci = hcd_to_xhci(primary);
    if (!xhci->usb2_rhub.num_ports || !xhci->usb3_rhub.num_ports) return 0;
    struct usb_hcd *shared = usb_create_shared_hcd(primary->driver, &pdev->dev,
                                                    pci_name(pdev), primary);
    if (!shared) { rc = -ENOMEM; goto remove; }
    shared->regs = primary->regs;
    shared->rsrc_start = primary->rsrc_start;
    shared->rsrc_len = primary->rsrc_len;
    xhci->shared_hcd = shared;
    rc = usb_add_hcd(shared, primary->irq, IRQF_SHARED);
    if (!rc) return 0;
    xhci->shared_hcd = NULL;
    xhci->usb3_rhub.hcd = NULL;
    usb_put_hcd(shared);
remove:
    usb_hcd_pci_remove(pdev);
    return rc;
}

static void xhci_pci_remove(struct pci_dev *pdev)
{
    struct usb_hcd *hcd = pci_get_drvdata(pdev);
    if (!hcd) return;
    struct xhci_hcd *xhci = hcd_to_xhci(hcd);
    struct usb_hcd *shared = xhci->shared_hcd;
    if (shared) {
        usb_remove_hcd(shared);
        xhci->shared_hcd = NULL;
        xhci->usb3_rhub.hcd = NULL;
        usb_put_hcd(shared);
    }
    usb_hcd_pci_remove(pdev);
}

static struct pci_driver xhci_pci_driver = {
    .name = "xhci_hcd", .id_table = pci_ids, .probe = xhci_pci_probe,
    .remove = xhci_pci_remove, .shutdown = usb_hcd_pci_shutdown,
};
module_pci_driver(xhci_pci_driver);
MODULE_LICENSE("Apache-2.0");
MODULE_DESCRIPTION("PCI xHCI Host Controller");
