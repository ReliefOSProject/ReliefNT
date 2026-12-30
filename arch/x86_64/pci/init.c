/* SPDX-License-Identifier: Apache-2.0 */
#include <asm/pci_x86.h>
#include <asm/irqdomain.h>

/** @brief Register the configuration mechanism 1 root on PCI segment zero. */
int pcibios_init(void)
{
    pci_mmcfg_early_init();
    struct pci_host_bridge *host = pci_alloc_host_bridge(0);
    if (!host) return -ENOMEM;
    host->domain_nr = 0;
    dev_set_msi_domain(&host->dev, x86_vector_domain);
    host->ops = &pci_root_ops;
    int rc = pci_host_probe(host);
    if (rc) pci_free_host_bridge(host);
    return rc;
}
