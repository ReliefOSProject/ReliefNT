/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/pci.h>
#include <linux/errno.h>
#include <reliefnt/export.h>
#include <linux/slab.h>
#include <reliefnt/text_stream.h>

/* The platform cache describes segment zero in stable BDF order. Keep
 * one device object per function for the lifetime of that snapshot. */
static struct pci_bus bus_numbers[256];
static struct pci_dev *functions;
static bool initialized;

static bool id_matches(uint32_t match, uint16_t value)
{
    return match == (uint32_t)PCI_ANY_ID || match == value;
}

const struct pci_device_id *pci_match_id(const struct pci_device_id *ids, struct pci_dev *pdev)
{
    if (!ids || !pdev)
        return NULL;
    for (; ids->vendor || ids->subvendor || ids->class_mask; ++ids) {
        if (!ids->override_only && id_matches(ids->vendor, pdev->vendor) &&
            id_matches(ids->device, pdev->device) &&
            id_matches(ids->subvendor, pdev->subsystem_vendor) &&
            id_matches(ids->subdevice, pdev->subsystem_device) &&
            !((ids->class ^ pdev->class) & ids->class_mask))
            return ids;
    }
    return NULL;
}
EXPORT_SYMBOL(pci_match_id);

static int pci_bus_match(struct device *dev, const struct device_driver *driver)
{
    return pci_match_id(to_pci_driver(driver)->id_table, to_pci_dev(dev)) != NULL;
}

static int pci_bus_probe(struct device *dev)
{
    struct pci_driver *driver = to_pci_driver(dev->driver);
    struct pci_dev *pdev = to_pci_dev(dev);
    const struct pci_device_id *id = pci_match_id(driver->id_table, pdev);
    if (!id || !driver->probe)
        return -ENODEV;
    pdev->driver = driver;
    int ret = driver->probe(pdev, id);
    if (ret)
        pdev->driver = NULL;
    return ret;
}

static void pci_bus_remove(struct device *dev)
{
    struct pci_dev *pdev = to_pci_dev(dev);
    if (pdev->driver->remove)
        pdev->driver->remove(pdev);
    pdev->driver = NULL;
}

static void pci_bus_shutdown(struct device *dev)
{
    struct pci_dev *pdev = to_pci_dev(dev);
    if (pdev->driver && pdev->driver->shutdown)
        pdev->driver->shutdown(pdev);
}

const struct bus_type pci_bus_type = {
    .name = "pci", .match = pci_bus_match, .probe = pci_bus_probe,
    .remove = pci_bus_remove, .shutdown = pci_bus_shutdown,
};
EXPORT_SYMBOL(pci_bus_type);

static void release_function(struct device *dev)
{
    kfree(to_pci_dev(dev));
}

static int register_function(const struct reliefos_driver_pci_device *info, struct pci_dev **result)
{
    struct pci_dev *pdev = kzalloc(sizeof(*pdev), GFP_KERNEL);
    if (!pdev)
        return -ENOMEM;
    struct pci_bus *bus = &bus_numbers[info->bus];
    bus->number = info->bus;
    *pdev = (struct pci_dev){
        .bus = bus, .devfn = PCI_DEVFN(info->slot, info->function),
        .vendor = info->vendor_id, .device = info->device_id,
        .class = ((unsigned int)info->class_code << 16) | (info->subclass << 8) | info->prog_if,
        .revision = pci_config_read32(info->bus, info->slot, info->function, 8),
        .hdr_type = info->header_type & 0x7f,
        .dma_mask = UINT32_MAX,
        .dev = {.bus = &pci_bus_type, .init_name = pdev->name, .release = release_function,
                .dma_mask = &pdev->dma_mask, .coherent_dma_mask = UINT32_MAX},
    };
    if (pdev->hdr_type == 0 || pdev->hdr_type == 2) {
        uint32_t sub = pci_config_read32(info->bus, info->slot, info->function,
                                         pdev->hdr_type == 0 ? 0x2c : 0x40);
        pdev->subsystem_vendor = sub;
        pdev->subsystem_device = sub >> 16;
    }
    struct text_stream name = {.buffer = pdev->name, .capacity = sizeof(pdev->name) - 1};
    text_string(&name, "0000:");
    text_hex(&name, info->bus, 2);
    text_string(&name, ":");
    text_hex(&name, info->slot, 2);
    text_string(&name, ".");
    text_unsigned(&name, info->function);
    pdev->name[name.written] = 0;
    int ret = device_register(&pdev->dev);
    if (ret)
        put_device(&pdev->dev);
    else
        *result = pdev;
    return ret;
}

static int pci_init_devices(void)
{
    if (initialized)
        return 0;
    int ret = bus_register(&pci_bus_type);
    if (ret)
        return ret;
    struct pci_dev **tail = &functions;
    for (uint32_t i = 0; ; ++i) {
        struct reliefos_driver_pci_device info;
        ret = pci_enumerate(i, &info);
        /* A later configuration-space I/O failure must not detach the
         * successfully enumerated prefix. pci_scan_slot can fill holes. */
        if (ret == -ENODEV || (ret == -EIO && functions)) {
            initialized = true;
            return 0;
        }
        if (ret || (ret = register_function(&info, tail)))
            break;
        tail = &(*tail)->next;
    }
    while (functions) {
        struct pci_dev *pdev = functions;
        functions = pdev->next;
        device_unregister(&pdev->dev);
    }
    bus_unregister(&pci_bus_type);
    return ret;
}

int __pci_register_driver(struct pci_driver *driver, struct module *owner, const char *name)
{
    if (!driver || !driver->name || !driver->id_table || !driver->probe)
        return -EINVAL;
    int ret = pci_init_devices();
    if (ret)
        return ret;
    driver->driver.name = driver->name;
    driver->driver.bus = &pci_bus_type;
    driver->driver.owner = owner;
    driver->driver.mod_name = name;
    return driver_register(&driver->driver);
}
EXPORT_SYMBOL(__pci_register_driver);

void pci_unregister_driver(struct pci_driver *driver)
{
    driver_unregister(&driver->driver);
}
EXPORT_SYMBOL(pci_unregister_driver);

static struct pci_dev *next_matching(struct pci_dev *from, struct pci_device_id *id)
{
    struct pci_dev *next = NULL;
    if (!pci_init_devices()) {
        for (struct pci_dev *p = from ? from->next : functions; p; p = p->next)
            if (pci_match_id(id, p)) {
                next = pci_dev_get(p);
                break;
            }
    }
    pci_dev_put(from);
    return next;
}

struct pci_dev *pci_get_device(unsigned int vendor, unsigned int device, struct pci_dev *from)
{
    struct pci_device_id ids[] = {{PCI_DEVICE(vendor, device)}, {0}};
    return next_matching(from, ids);
}
EXPORT_SYMBOL(pci_get_device);

struct pci_dev *pci_get_class(unsigned int class, struct pci_dev *from)
{
    struct pci_device_id ids[] = {{PCI_DEVICE_CLASS(class, 0xffffffu)}, {0}};
    return next_matching(from, ids);
}
EXPORT_SYMBOL(pci_get_class);

struct pci_dev *pci_get_domain_bus_and_slot(int domain, unsigned int bus, unsigned int devfn)
{
    if (domain || pci_init_devices())
        return NULL;
    for (struct pci_dev *p = functions; p; p = p->next)
        if (p->bus->number == bus && p->devfn == devfn)
            return pci_dev_get(p);
    return NULL;
}
EXPORT_SYMBOL(pci_get_domain_bus_and_slot);

/** @brief Discover newly present functions in one slot under PCI enumeration ownership.
 * Existing functions retain their device identity, references and bindings.
 */
int pci_scan_slot(struct pci_bus *bus, int devfn)
{
    if (!bus || devfn < 0 || devfn > 255 || pci_init_devices()) return 0;
    int added = 0;
    for (uint32_t index = 0; ; ++index) {
        struct reliefos_driver_pci_device info;
        if (pci_enumerate(index, &info)) break;
        if (info.bus != bus->number || info.slot != PCI_SLOT(devfn)) continue;
        unsigned int function = PCI_DEVFN(info.slot, info.function);
        struct pci_dev **link = &functions;
        while (*link && ((*link)->bus->number != info.bus || (*link)->devfn != function))
            link = &(*link)->next;
        if (!*link && !register_function(&info, link)) ++added;
    }
    return added;
}
EXPORT_SYMBOL(pci_scan_slot);
