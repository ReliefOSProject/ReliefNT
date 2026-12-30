/* SPDX-License-Identifier: Apache-2.0 */
#include "pci.h"
#include <linux/export.h>

struct pci_host_bridge *pci_find_host_bridge(struct pci_bus *bus)
{
    if (!bus) return NULL;
    while (bus->parent) bus = bus->parent;
    return bus->bridge ? to_pci_host_bridge(bus->bridge) : NULL;
}
EXPORT_SYMBOL_GPL(pci_find_host_bridge);

static void pci_release_host_bridge_dev(struct device *dev)
{
    struct pci_host_bridge *bridge = to_pci_host_bridge(dev);
    if (bridge->release_fn) bridge->release_fn(bridge);
    pci_free_resource_list(&bridge->windows);
    pci_free_resource_list(&bridge->dma_ranges);
    kfree(bridge);
}

/** @brief Allocate a host bridge and its driver-owned private data together. */
struct pci_host_bridge *pci_alloc_host_bridge(size_t priv)
{
    if (priv > SIZE_MAX - sizeof(struct pci_host_bridge)) return NULL;
    struct pci_host_bridge *bridge = kzalloc(sizeof(*bridge) + priv, GFP_KERNEL);
    if (!bridge) return NULL;
    device_initialize(&bridge->dev);
    bridge->dev.release = pci_release_host_bridge_dev;
    INIT_LIST_HEAD(&bridge->windows);
    INIT_LIST_HEAD(&bridge->dma_ranges);
    bridge->domain_nr = -1;
    return bridge;
}
EXPORT_SYMBOL(pci_alloc_host_bridge);

void pci_free_host_bridge(struct pci_host_bridge *bridge)
{
    if (bridge) put_device(&bridge->dev);
}
EXPORT_SYMBOL(pci_free_host_bridge);

static void devm_pci_release_host_bridge(void *data)
{
    pci_free_host_bridge(data);
}

struct pci_host_bridge *devm_pci_alloc_host_bridge(struct device *dev, size_t priv)
{
    struct pci_host_bridge *bridge = pci_alloc_host_bridge(priv);
    if (!bridge) return NULL;
    bridge->dev.parent = dev;
    if (devm_add_action_or_reset(dev, devm_pci_release_host_bridge, bridge)) return NULL;
    return bridge;
}
EXPORT_SYMBOL(devm_pci_alloc_host_bridge);
