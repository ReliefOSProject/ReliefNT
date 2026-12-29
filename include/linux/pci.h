/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_PCI_H
#define RELIEFNT_LINUX_PCI_H
#include <linux/device.h>
#include <linux/atomic.h>
#include <linux/uuid.h>
#include <linux/module.h>
#include <linux/errno.h>
#include <linux/pci_regs.h>
#include <linux/pci_ids.h>
#include <linux/interrupt.h>
#include <reliefnt/pci.h>
#ifndef BITS_PER_LONG
#define BITS_PER_LONG 64
#endif
#ifndef __KERNEL__
typedef unsigned long kernel_ulong_t;
#endif
#include <linux/mod_devicetable.h>

#define PCI_DEVFN(slot, func) ((((slot) & 0x1f) << 3) | ((func) & 7))
#define PCI_SLOT(devfn) (((devfn) >> 3) & 0x1f)
#define PCI_FUNC(devfn) ((devfn) & 7)
#define PCI_IRQ_INTX       (1 << 0)
#define PCI_IRQ_MSI        (1 << 1)
#define PCI_IRQ_MSIX       (1 << 2)
#define PCI_IRQ_AFFINITY   (1 << 3)
#define PCI_IRQ_ALL_TYPES  (PCI_IRQ_INTX | PCI_IRQ_MSI | PCI_IRQ_MSIX)
#define PCI_DEVICE(vend, dev) .vendor = (vend), .device = (dev), \
    .subvendor = PCI_ANY_ID, .subdevice = PCI_ANY_ID
#define PCI_DEVICE_SUB(vend, dev, subvend, subdev) .vendor = (vend), .device = (dev), \
    .subvendor = (subvend), .subdevice = (subdev)
#define PCI_DEVICE_CLASS(cls, mask) PCI_DEVICE(PCI_ANY_ID, PCI_ANY_ID), \
    .class = (cls), .class_mask = (mask)

#define PCIBIOS_SUCCESSFUL           0x00
#define PCIBIOS_FUNC_NOT_SUPPORTED   0x81
#define PCIBIOS_BAD_VENDOR_ID        0x83
#define PCIBIOS_DEVICE_NOT_FOUND     0x86
#define PCIBIOS_BAD_REGISTER_NUMBER  0x87
#define PCIBIOS_SET_FAILED           0x88
#define PCIBIOS_BUFFER_TOO_SMALL     0x89

static inline int pcibios_err_to_errno(int status)
{
    if (status <= 0)
        return status;
    switch (status) {
    case PCIBIOS_FUNC_NOT_SUPPORTED: return -ENOENT;
    case PCIBIOS_BAD_VENDOR_ID: return -ENOTTY;
    case PCIBIOS_DEVICE_NOT_FOUND: return -ENODEV;
    case PCIBIOS_BAD_REGISTER_NUMBER: return -EFAULT;
    case PCIBIOS_SET_FAILED: return -EIO;
    case PCIBIOS_BUFFER_TOO_SMALL: return -ENOSPC;
    default: return -ERANGE;
    }
}

struct pci_bus {
    uint8_t number;
};

struct pci_dev {
    struct pci_bus *bus;
    unsigned int devfn;
    uint16_t vendor, device, subsystem_vendor, subsystem_device;
    unsigned int class;
    uint8_t revision, hdr_type;
    uint64_t dma_mask;
    atomic_t enable_cnt;
    bool is_busmaster;
    unsigned int irq;
    bool msi_enabled, msix_enabled;
    struct pci_driver *driver;
    struct device dev;
    struct pci_dev *next;
    char name[16];
};

struct pci_driver {
    const char *name;
    const struct pci_device_id *id_table;
    int (*probe)(struct pci_dev *pdev, const struct pci_device_id *id);
    void (*remove)(struct pci_dev *pdev);
    void (*shutdown)(struct pci_dev *pdev);
    struct device_driver driver;
};

int pci_read_config_byte(const struct pci_dev *dev, int where, u8 *value);
int pci_read_config_word(const struct pci_dev *dev, int where, u16 *value);
int pci_read_config_dword(const struct pci_dev *dev, int where, u32 *value);
int pci_write_config_byte(const struct pci_dev *dev, int where, u8 value);
int pci_write_config_word(const struct pci_dev *dev, int where, u16 value);
int pci_write_config_dword(const struct pci_dev *dev, int where, u32 value);
int pci_enable_device(struct pci_dev *dev);
int pci_enable_device_mem(struct pci_dev *dev);
void pci_disable_device(struct pci_dev *dev);
void pci_set_master(struct pci_dev *dev);
void pci_clear_master(struct pci_dev *dev);
int pci_alloc_irq_vectors(struct pci_dev *dev, unsigned int min_vecs, unsigned int max_vecs,
                          unsigned int flags);
void pci_free_irq_vectors(struct pci_dev *dev);
int pci_irq_vector(struct pci_dev *dev, unsigned int nr);
static inline int pci_is_enabled(struct pci_dev *dev) { return atomic_read(&dev->enable_cnt) > 0; }

extern const struct bus_type pci_bus_type;
#define to_pci_dev(ptr) ((struct pci_dev *)((char *)(ptr) - offsetof(struct pci_dev, dev)))
#define to_pci_driver(ptr) ((struct pci_driver *)((char *)(ptr) - offsetof(struct pci_driver, driver)))

static inline const char *pci_name(const struct pci_dev *pdev) { return dev_name(&pdev->dev); }
static inline void *pci_get_drvdata(struct pci_dev *pdev) { return dev_get_drvdata(&pdev->dev); }
static inline void pci_set_drvdata(struct pci_dev *pdev, void *data) { dev_set_drvdata(&pdev->dev, data); }
static inline struct pci_dev *pci_dev_get(struct pci_dev *pdev)
{
    return pdev && get_device(&pdev->dev) ? pdev : NULL;
}
static inline void pci_dev_put(struct pci_dev *pdev)
{
    if (pdev)
        put_device(&pdev->dev);
}

/* Scalar handoff to native IRQ, DMA, and BAR helpers during migration. */
static inline struct pci_device pci_native_identity(const struct pci_dev *pdev)
{
    return (struct pci_device){
        .bus = pdev->bus->number, .slot = PCI_SLOT(pdev->devfn), .function = PCI_FUNC(pdev->devfn),
        .vendor_id = pdev->vendor, .device_id = pdev->device, .revision = pdev->revision,
        .class_code = pdev->class >> 16, .subclass = pdev->class >> 8, .prog_if = pdev->class,
    };
}

const struct pci_device_id *pci_match_id(const struct pci_device_id *ids, struct pci_dev *pdev);
struct pci_dev *pci_get_device(unsigned int vendor, unsigned int device, struct pci_dev *from);
struct pci_dev *pci_get_class(unsigned int class, struct pci_dev *from);
struct pci_dev *pci_get_domain_bus_and_slot(int domain, unsigned int bus, unsigned int devfn);
int pci_scan_slot(struct pci_bus *bus, int devfn);
int __pci_register_driver(struct pci_driver *driver, struct module *owner, const char *name);
#define pci_register_driver(driver) __pci_register_driver(driver, THIS_MODULE, KBUILD_MODNAME)
void pci_unregister_driver(struct pci_driver *driver);
#define module_pci_driver(drv) module_driver(drv, pci_register_driver, pci_unregister_driver)
#define for_each_pci_dev(pdev) \
    for ((pdev) = pci_get_device(PCI_ANY_ID, PCI_ANY_ID, NULL); (pdev); \
         (pdev) = pci_get_device(PCI_ANY_ID, PCI_ANY_ID, (pdev)))
#endif
