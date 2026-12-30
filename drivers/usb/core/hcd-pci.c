/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/pci.h>
#include <linux/usb/hcd.h>
#include <linux/printk.h>

static int hcd_bar(struct pci_dev *pdev, const struct hc_driver *driver)
{
    if (driver->flags & HCD_MEMORY)
        return (pci_resource_flags(pdev, 0) & IORESOURCE_MEM) ? 0 : -ENODEV;
    for (int i = 0; i < PCI_STD_NUM_BARS; ++i)
        if (pci_resource_flags(pdev, i) & IORESOURCE_IO)
            return i;
    return -ENODEV;
}

/** @brief Claim the host BAR and publish the root hub after HC initialization.
 * @param pdev PCI function selected by a USB host driver.
 * @param driver Host callbacks. A polling host leaves irq unset.
 * @return Zero for an active host, otherwise negative errno after unwinding.
 */
int usb_hcd_pci_probe(struct pci_dev *pdev, const struct hc_driver *driver)
{
    if (!driver || pdev->hdr_type != PCI_HEADER_TYPE_NORMAL) return -EINVAL;
    int rc = pci_enable_device(pdev);
    if (rc) return rc;
    int bar = hcd_bar(pdev, driver);
    if (bar < 0) { rc = bar; goto disable; }
    rc = pci_request_region(pdev, bar, driver->description);
    if (rc) goto disable;
    struct usb_hcd *hcd = usb_create_hcd(driver, &pdev->dev, pci_name(pdev));
    if (!hcd) { rc = -ENOMEM; goto release; }
    hcd->rsrc_start = pci_resource_start(pdev, bar);
    hcd->rsrc_len = pci_resource_len(pdev, bar);
    if (driver->flags & HCD_MEMORY) {
        hcd->regs = pci_iomap(pdev, bar, 0);
        if (!hcd->regs) { rc = -ENOMEM; goto put; }
    }
    unsigned int irq = 0;
    if (driver->irq && hcd->speed < HCD_USB3) {
        rc = pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_MSI | PCI_IRQ_INTX);
        if (rc < 0) goto unmap;
        rc = pci_irq_vector(pdev, 0);
        if (rc < 0) goto free_vectors;
        irq = rc;
    }
    rc = usb_add_hcd(hcd, irq, 0);
    if (!rc) return 0;
    pr_err("[usb] %s %s initialization failed (%d)\n", driver->description, pci_name(pdev), rc);
free_vectors:
    if (driver->irq && hcd->speed < HCD_USB3) pci_free_irq_vectors(pdev);
unmap:
    if (hcd->regs) pci_iounmap(pdev, hcd->regs);
put:
    usb_put_hcd(hcd);
release:
    pci_release_region(pdev, bar);
disable:
    pci_disable_device(pdev);
    return rc;
}
EXPORT_SYMBOL_GPL(usb_hcd_pci_probe);

void usb_hcd_pci_remove(struct pci_dev *pdev)
{
    struct usb_hcd *hcd = pci_get_drvdata(pdev);
    if (!hcd) return;
    int bar = hcd_bar(pdev, hcd->driver);
    usb_remove_hcd(hcd);
    if (hcd->driver->irq && hcd->speed < HCD_USB3) pci_free_irq_vectors(pdev);
    if (hcd->regs) pci_iounmap(pdev, hcd->regs);
    pci_set_drvdata(pdev, NULL);
    usb_put_hcd(hcd);
    if (bar >= 0) pci_release_region(pdev, bar);
    pci_disable_device(pdev);
}
EXPORT_SYMBOL_GPL(usb_hcd_pci_remove);

void usb_hcd_pci_shutdown(struct pci_dev *pdev)
{
    struct usb_hcd *hcd = pci_get_drvdata(pdev);
    if (!hcd || !HCD_HW_ACCESSIBLE(hcd)) return;
    if (hcd->driver->shutdown) hcd->driver->shutdown(hcd);
    pci_clear_master(pdev);
}
EXPORT_SYMBOL_GPL(usb_hcd_pci_shutdown);
