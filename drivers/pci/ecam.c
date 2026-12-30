/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/pci-ecam.h>
#include <linux/slab.h>

struct pci_config_window *pci_ecam_create(struct device *dev, struct resource *cfgres,
                                           struct resource *busr, const struct pci_ecam_ops *ops)
{
    if (!cfgres || !busr || !ops || busr->end < busr->start || busr->end > 255 ||
        cfgres->end < cfgres->start) return ERR_PTR(-EINVAL);
    unsigned int shift = ops->bus_shift ? ops->bus_shift : PCIE_ECAM_BUS_SHIFT;
    if (shift < 16 || shift >= sizeof(resource_size_t) * 8) return ERR_PTR(-EINVAL);
    resource_size_t buses = resource_size(cfgres) >> shift;
    if (!buses) return ERR_PTR(-EINVAL);
    struct pci_config_window *cfg = kzalloc(sizeof(*cfg), GFP_KERNEL);
    if (!cfg) return ERR_PTR(-ENOMEM);
    cfg->parent = dev;
    cfg->ops = ops;
    cfg->bus_shift = shift;
    cfg->busr = *busr;
    if (resource_size(busr) > buses) cfg->busr.end = busr->start + buses - 1;
    cfg->res = (struct resource){ .start = cfgres->start, .end = cfgres->end,
                                  .flags = IORESOURCE_MEM | IORESOURCE_BUSY, .name = "PCI ECAM" };
    int rc = request_resource(&iomem_resource, &cfg->res);
    if (rc) goto fail;
    cfg->win = ioremap(cfg->res.start, resource_size(&cfg->busr) << shift);
    if (!cfg->win) { rc = -ENOMEM; goto fail; }
    if (ops->init && (rc = ops->init(cfg))) goto fail;
    return cfg;
fail:
    pci_ecam_free(cfg);
    return ERR_PTR(rc);
}
EXPORT_SYMBOL_GPL(pci_ecam_create);

void pci_ecam_free(struct pci_config_window *cfg)
{
    if (!cfg) return;
    if (cfg->win) iounmap(cfg->win);
    if (cfg->res.parent) release_resource(&cfg->res);
    kfree(cfg);
}
EXPORT_SYMBOL_GPL(pci_ecam_free);

void __iomem *pci_ecam_map_bus(struct pci_bus *bus, unsigned int devfn, int where)
{
    struct pci_config_window *cfg = bus->sysdata;
    if (!cfg || bus->number < cfg->busr.start || bus->number > cfg->busr.end ||
        devfn > 255 || where < 0 || where >= PCI_CFG_SPACE_EXP_SIZE) return NULL;
    unsigned int devfn_shift = cfg->bus_shift - 8;
    if ((unsigned int)where >= (1UL << devfn_shift)) return NULL;
    resource_size_t bus_offset = (bus->number - cfg->busr.start) << cfg->bus_shift;
    return cfg->win + bus_offset + ((resource_size_t)devfn << devfn_shift) + where;
}
EXPORT_SYMBOL_GPL(pci_ecam_map_bus);

const struct pci_ecam_ops pci_generic_ecam_ops = {
    .pci_ops = { .map_bus = pci_ecam_map_bus,
                 .read = pci_generic_config_read, .write = pci_generic_config_write },
};
EXPORT_SYMBOL_GPL(pci_generic_ecam_ops);
