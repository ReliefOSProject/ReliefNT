/* SPDX-License-Identifier: Apache-2.0 */
#include "storage_nvme.h"
#include <linux/pci.h>
#include <reliefnt/console.h>

static const struct pci_device_id nvme_ids[] = {
    { PCI_DEVICE_CLASS(PCI_CLASS_STORAGE_EXPRESS, 0xffffff) },
    { }
};
MODULE_DEVICE_TABLE(pci, nvme_ids);

static int first_error;
static unsigned int bound_controllers;

static int nvme_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    (void)id;
    int rc = nvme_probe_controller(pdev);
    if (rc) {
        if (!first_error) first_error = rc;
        console_warn("[nvme] %s probe failed (%d)\n", pci_name(pdev), rc);
    } else {
        ++bound_controllers;
    }
    return rc;
}

static void nvme_remove(struct pci_dev *pdev)
{
    --bound_controllers;
    nvme_remove_controller(pdev);
}

static struct pci_driver nvme_driver = {
    .name = "nvme", .id_table = nvme_ids,
    .probe = nvme_probe, .remove = nvme_remove,
};

/* Keep block-init ordering and report a hard probe failure when no function
 * bound. A failed init does not receive module_exit, so unbind here. */
static int nvme_init(void)
{
    first_error = 0;
    int rc = pci_register_driver(&nvme_driver);
    if (rc) return rc;
    if (!bound_controllers && first_error) {
        pci_unregister_driver(&nvme_driver);
        return first_error;
    }
    return 0;
}

static void nvme_exit(void)
{
    pci_unregister_driver(&nvme_driver);
}

block_initcall(nvme_init);
module_exit(nvme_exit);
MODULE_LICENSE("Apache-2.0");
MODULE_DESCRIPTION("ReliefNT NVMe block transport");
#ifndef MODULE
MODULE_ALIAS("pci:v*d*sv*sd*bc01sc08i02*");
#endif
