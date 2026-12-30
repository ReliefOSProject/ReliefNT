/* SPDX-License-Identifier: Apache-2.0 */
#include "platform.h"
#include "protocol.h"
#include <linux/module.h>
#include <linux/printk.h>
#include <linux/slab.h>
#include <linux/errno.h>

static const struct pci_device_id iwl9000_ids[] = {
    { PCI_DEVICE_SUB(0x8086, 0xa370, 0x8086, 0x42a4), .class = 0x028000, .class_mask = 0xffff00 },
    { }
};
MODULE_DEVICE_TABLE(pci, iwl9000_ids);

static void close_device(struct iwl9000_device *device)
{
    int rc = iwl9000_platform_close(device);
    if (rc)
        pr_err("[iwlwifi] %s failed to stop DMA (%d)\n", pci_name(device->pdev), rc);
    free_netdev(device->netdev);
}

static int iwl9000_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    (void)id;
    if (pdev->hdr_type != PCI_HEADER_TYPE_NORMAL || pdev->revision != 0x10) return -ENODEV;
    struct net_device *netdev = alloc_etherdev(sizeof(struct iwl9000_device));
    if (!netdev) return -ENOMEM;
    struct iwl9000_device *device = netdev_priv(netdev);
    SET_NETDEV_DEV(netdev, &pdev->dev);
    device->netdev = netdev;
    device->pdev = pdev;
    int rc = iwl9000_platform_open(device);
    if (!rc) rc = iwl9000_netdev_open(device);
    if (rc) iwl9000_platform_diagnose(device, rc);
    if (rc) {
        pr_warn("[iwl9000] %s phase=%u init=%d\n", pci_name(pdev), device->radio.phase, rc);
        close_device(device);
        return rc;
    }
    pci_set_drvdata(pdev, device);
    pr_info("[iwl9000] %s AC 9462 station ifindex=%u initialized\n", pci_name(pdev), device->netdev->ifindex);
    return 0;
}

static void iwl9000_remove(struct pci_dev *pdev)
{
    struct iwl9000_device *device = pci_get_drvdata(pdev);
    pci_set_drvdata(pdev, NULL);
    close_device(device);
}

static struct pci_driver iwl9000_pci_driver = {
    .name = "iwlwifi", .id_table = iwl9000_ids,
    .probe = iwl9000_probe, .remove = iwl9000_remove,
};

module_pci_driver(iwl9000_pci_driver);

MODULE_LICENSE("Apache-2.0 AND ISC AND BSD-3-Clause AND MIT");
MODULE_DESCRIPTION("ReliefNT Intel AC 9462 CNVi station");
