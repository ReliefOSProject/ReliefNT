/* SPDX-License-Identifier: Apache-2.0 */
#include "pci.h"
#include <linux/delay.h>
#include <linux/compiler.h>
#include <linux/wait.h>


/* Honor host bridge operations even for config accesses before device_add().
 * The segment-zero firmware path has no heap or registered bus yet. */
static int config_status(struct pci_bus *bus, unsigned int devfn, int where, int width)
{
    if (!bus || !bus->ops || devfn > 255)
        return PCIBIOS_DEVICE_NOT_FOUND;
    if (where < 0 || where > 4096 - width || (where & (width - 1)))
        return PCIBIOS_BAD_REGISTER_NUMBER;
    return PCIBIOS_SUCCESSFUL;
}

#define PCI_CONFIG_ACCESSORS(suffix, type)                                          \
int pci_bus_read_config_##suffix(struct pci_bus *bus, unsigned int devfn,            \
                                 int where, type *value)                            \
{                                                                                    \
    int ret = config_status(bus, devfn, where, sizeof(type));                       \
    if (ret || !value) return ret ? ret : PCIBIOS_BAD_REGISTER_NUMBER;              \
    struct pci_ops *ops = bus->ops;                                                 \
    u32 data = UINT32_MAX;                                                          \
    ret = ops->read ? ops->read(bus, devfn, where, sizeof(type), &data) :           \
                      PCIBIOS_FUNC_NOT_SUPPORTED;                                   \
    *value = ret ? (type)~0u : (type)data;                                          \
    return ret;                                                                     \
}                                                                                    \
EXPORT_SYMBOL(pci_bus_read_config_##suffix);                                         \
int pci_bus_write_config_##suffix(struct pci_bus *bus, unsigned int devfn,           \
                                  int where, type value)                            \
{                                                                                    \
    int ret = config_status(bus, devfn, where, sizeof(type));                       \
    if (ret) return ret;                                                            \
    struct pci_ops *ops = bus->ops;                                                 \
    return ops->write ? ops->write(bus, devfn, where, sizeof(type), value) :        \
                        PCIBIOS_FUNC_NOT_SUPPORTED;                                 \
}                                                                                    \
EXPORT_SYMBOL(pci_bus_write_config_##suffix);                                        \
int pci_read_config_##suffix(const struct pci_dev *dev, int where, type *value)      \
{                                                                                    \
    return dev ? pci_bus_read_config_##suffix(dev->bus, dev->devfn, where, value) : \
                 PCIBIOS_DEVICE_NOT_FOUND;                                          \
}                                                                                    \
EXPORT_SYMBOL(pci_read_config_##suffix);                                             \
int pci_write_config_##suffix(const struct pci_dev *dev, int where, type value)      \
{                                                                                    \
    return dev ? pci_bus_write_config_##suffix(dev->bus, dev->devfn, where, value) :\
                 PCIBIOS_DEVICE_NOT_FOUND;                                          \
}                                                                                    \
EXPORT_SYMBOL(pci_write_config_##suffix)

PCI_CONFIG_ACCESSORS(byte, u8);
PCI_CONFIG_ACCESSORS(word, u16);
PCI_CONFIG_ACCESSORS(dword, u32);

int pci_generic_config_read(struct pci_bus *bus, unsigned int devfn, int where, int size, u32 *val)
{
    if (!val || (size != 1 && size != 2 && size != 4) || config_status(bus, devfn, where, size))
        return PCIBIOS_BAD_REGISTER_NUMBER;
    void __iomem *addr = bus->ops->map_bus(bus, devfn, where);
    if (!addr) { *val = UINT32_MAX; return PCIBIOS_DEVICE_NOT_FOUND; }
    *val = size == 1 ? readb(addr) : size == 2 ? readw(addr) : readl(addr);
    return PCIBIOS_SUCCESSFUL;
}
EXPORT_SYMBOL_GPL(pci_generic_config_read);

int pci_generic_config_write(struct pci_bus *bus, unsigned int devfn, int where, int size, u32 val)
{
    if ((size != 1 && size != 2 && size != 4) || config_status(bus, devfn, where, size))
        return PCIBIOS_BAD_REGISTER_NUMBER;
    void __iomem *addr = bus->ops->map_bus(bus, devfn, where);
    if (!addr) return PCIBIOS_DEVICE_NOT_FOUND;
    if (size == 1) writeb(val, addr);
    else if (size == 2) writew(val, addr);
    else writel(val, addr);
    return PCIBIOS_SUCCESSFUL;
}
EXPORT_SYMBOL_GPL(pci_generic_config_write);

int pci_generic_config_read32(struct pci_bus *bus, unsigned int devfn, int where, int size, u32 *val)
{
    if (!val || (size != 1 && size != 2 && size != 4) || config_status(bus, devfn, where, size))
        return PCIBIOS_BAD_REGISTER_NUMBER;
    int rc = pci_generic_config_read(bus, devfn, where & ~3, 4, val);
    if (!rc && size != 4) *val = (*val >> (8 * (where & 3))) & (size == 1 ? 0xff : 0xffff);
    return rc;
}
EXPORT_SYMBOL_GPL(pci_generic_config_read32);

int pci_generic_config_write32(struct pci_bus *bus, unsigned int devfn, int where, int size, u32 val)
{
    if (size == 4) return pci_generic_config_write(bus, devfn, where, size, val);
    if ((size != 1 && size != 2) || config_status(bus, devfn, where, size))
        return PCIBIOS_BAD_REGISTER_NUMBER;
    void __iomem *addr = bus->ops->map_bus(bus, devfn, where & ~3);
    if (!addr) return PCIBIOS_DEVICE_NOT_FOUND;
    unsigned int shift = 8 * (where & 3);
    u32 mask = (size == 1 ? 0xffu : 0xffffu) << shift;
    writel((readl(addr) & ~mask) | ((val << shift) & mask), addr);
    return PCIBIOS_SUCCESSFUL;
}
EXPORT_SYMBOL_GPL(pci_generic_config_write32);

bool pcie_cap_has_lnkctl(const struct pci_dev *dev)
{
    switch (pci_pcie_type(dev)) {
    case PCI_EXP_TYPE_ENDPOINT:
    case PCI_EXP_TYPE_LEG_END:
    case PCI_EXP_TYPE_ROOT_PORT:
    case PCI_EXP_TYPE_UPSTREAM:
    case PCI_EXP_TYPE_DOWNSTREAM:
    case PCI_EXP_TYPE_PCI_BRIDGE:
    case PCI_EXP_TYPE_PCIE_BRIDGE:
        return true;
    default:
        return false;
    }
}

bool pcie_cap_has_lnkctl2(const struct pci_dev *dev)
{
    return pcie_cap_version(dev) > 1 && pcie_cap_has_lnkctl(dev);
}

bool pcie_cap_has_rtctl(const struct pci_dev *dev)
{
    return pci_pcie_type(dev) == PCI_EXP_TYPE_ROOT_PORT ||
           pci_pcie_type(dev) == PCI_EXP_TYPE_RC_EC;
}

/* Optional capability registers read as hardwired values. Never issue a
 * transaction into an adjacent capability when the register isn't present. */
static bool pcie_capability_reg_implemented(struct pci_dev *dev, int pos)
{
    if (!pci_is_pcie(dev)) return false;
    switch (pos) {
    case PCI_EXP_FLAGS: case PCI_EXP_DEVCAP: case PCI_EXP_DEVCTL: case PCI_EXP_DEVSTA:
        return true;
    case PCI_EXP_LNKCAP: case PCI_EXP_LNKCTL: case PCI_EXP_LNKSTA:
        return pcie_cap_has_lnkctl(dev);
    case PCI_EXP_SLTCAP: case PCI_EXP_SLTCTL: case PCI_EXP_SLTSTA:
        return pcie_downstream_port(dev) && (pcie_caps_reg(dev) & PCI_EXP_FLAGS_SLOT);
    case PCI_EXP_RTCTL: case PCI_EXP_RTCAP: case PCI_EXP_RTSTA:
        return pcie_cap_has_rtctl(dev);
    case PCI_EXP_DEVCAP2: case PCI_EXP_DEVCTL2:
        return pcie_cap_version(dev) > 1;
    case PCI_EXP_LNKCAP2: case PCI_EXP_LNKCTL2: case PCI_EXP_LNKSTA2:
        return pcie_cap_has_lnkctl2(dev);
    default:
        return false;
    }
}

#define PCIE_CAPABILITY_ACCESSORS(suffix, type)                                       \
int pcie_capability_read_##suffix(struct pci_dev *dev, int pos, type *val)            \
{                                                                                    \
    *val = 0;                                                                        \
    if (pos & (sizeof(type) - 1)) return PCIBIOS_BAD_REGISTER_NUMBER;                 \
    if (!pcie_capability_reg_implemented(dev, pos)) {                                \
        if (pos == PCI_EXP_SLTSTA && pci_is_pcie(dev) && pcie_downstream_port(dev))   \
            *val = PCI_EXP_SLTSTA_PDS;                                               \
        return 0;                                                                    \
    }                                                                                \
    int rc = pci_read_config_##suffix(dev, pci_pcie_cap(dev) + pos, val);             \
    if (rc) *val = 0;                                                                \
    return rc;                                                                       \
}                                                                                    \
EXPORT_SYMBOL(pcie_capability_read_##suffix);                                        \
int pcie_capability_write_##suffix(struct pci_dev *dev, int pos, type val)            \
{                                                                                    \
    if (pos & (sizeof(type) - 1)) return PCIBIOS_BAD_REGISTER_NUMBER;                 \
    if (!pcie_capability_reg_implemented(dev, pos)) return 0;                         \
    return pci_write_config_##suffix(dev, pci_pcie_cap(dev) + pos, val);              \
}                                                                                    \
EXPORT_SYMBOL(pcie_capability_write_##suffix)

PCIE_CAPABILITY_ACCESSORS(word, u16);
PCIE_CAPABILITY_ACCESSORS(dword, u32);

int pcie_capability_clear_and_set_word_unlocked(struct pci_dev *dev, int pos, u16 clear, u16 set)
{
    u16 value;
    int rc = pcie_capability_read_word(dev, pos, &value);
    return rc ? rc : pcie_capability_write_word(dev, pos, (value & ~clear) | set);
}
EXPORT_SYMBOL(pcie_capability_clear_and_set_word_unlocked);

int pcie_capability_clear_and_set_word_locked(struct pci_dev *dev, int pos, u16 clear, u16 set)
{
    unsigned long flags;
    spin_lock_irqsave(&dev->pcie_cap_lock, flags);
    int rc = pcie_capability_clear_and_set_word_unlocked(dev, pos, clear, set);
    spin_unlock_irqrestore(&dev->pcie_cap_lock, flags);
    return rc;
}
EXPORT_SYMBOL(pcie_capability_clear_and_set_word_locked);

int pcie_capability_clear_and_set_dword(struct pci_dev *dev, int pos, u32 clear, u32 set)
{
    u32 value;
    int rc = pcie_capability_read_dword(dev, pos, &value);
    return rc ? rc : pcie_capability_write_dword(dev, pos, (value & ~clear) | set);
}
EXPORT_SYMBOL(pcie_capability_clear_and_set_dword);

bool pcie_relaxed_ordering_enabled(struct pci_dev *dev)
{
    u16 ctrl;
    return !pcie_capability_read_word(dev, PCI_EXP_DEVCTL, &ctrl) &&
           (ctrl & PCI_EXP_DEVCTL_RELAX_EN);
}
EXPORT_SYMBOL(pcie_relaxed_ordering_enabled);

static DEFINE_RAW_SPINLOCK(pci_lock);
static DECLARE_WAIT_QUEUE_HEAD(pci_cfg_wait);

bool pci_cfg_access_trylock(struct pci_dev *dev)
{
    unsigned long flags;
    raw_spin_lock_irqsave(&pci_lock, flags);
    bool available = !dev->block_cfg_access;
    if (available) WRITE_ONCE(dev->block_cfg_access, true);
    raw_spin_unlock_irqrestore(&pci_lock, flags);
    return available;
}
EXPORT_SYMBOL_GPL(pci_cfg_access_trylock);

void pci_cfg_access_lock(struct pci_dev *dev)
{
    while (!pci_cfg_access_trylock(dev))
        wait_event(pci_cfg_wait, !READ_ONCE(dev->block_cfg_access));
}
EXPORT_SYMBOL_GPL(pci_cfg_access_lock);

void pci_cfg_access_unlock(struct pci_dev *dev)
{
    unsigned long flags;
    raw_spin_lock_irqsave(&pci_lock, flags);
    WRITE_ONCE(dev->block_cfg_access, false);
    raw_spin_unlock_irqrestore(&pci_lock, flags);
    wake_up_all(&pci_cfg_wait);
}
EXPORT_SYMBOL_GPL(pci_cfg_access_unlock);

/* User config cycles use the same lock that publishes the reset barrier.
 * Kernel accessors stay usable by the thread performing the reset. */
static unsigned long pci_user_access_begin(struct pci_dev *dev)
{
    unsigned long flags;
    for (;;) {
        raw_spin_lock_irqsave(&pci_lock, flags);
        if (!dev->block_cfg_access) return flags;
        raw_spin_unlock_irqrestore(&pci_lock, flags);
        wait_event(pci_cfg_wait, !READ_ONCE(dev->block_cfg_access));
    }
}

#define PCI_USER_CONFIG_ACCESSORS(suffix, type)                                     \
int pci_user_read_config_##suffix(struct pci_dev *dev, int where, type *val)         \
{                                                                                   \
    if (where & (sizeof(type) - 1)) return -EINVAL;                                 \
    unsigned long flags = pci_user_access_begin(dev);                               \
    int rc = pci_read_config_##suffix(dev, where, val);                             \
    raw_spin_unlock_irqrestore(&pci_lock, flags);                                   \
    return pcibios_err_to_errno(rc);                                                \
}                                                                                   \
EXPORT_SYMBOL_GPL(pci_user_read_config_##suffix);                                    \
int pci_user_write_config_##suffix(struct pci_dev *dev, int where, type val)         \
{                                                                                   \
    if (where & (sizeof(type) - 1)) return -EINVAL;                                 \
    unsigned long flags = pci_user_access_begin(dev);                               \
    int rc = pci_write_config_##suffix(dev, where, val);                            \
    raw_spin_unlock_irqrestore(&pci_lock, flags);                                   \
    return pcibios_err_to_errno(rc);                                                \
}                                                                                   \
EXPORT_SYMBOL_GPL(pci_user_write_config_##suffix)

PCI_USER_CONFIG_ACCESSORS(byte, u8);
PCI_USER_CONFIG_ACCESSORS(word, u16);
PCI_USER_CONFIG_ACCESSORS(dword, u32);
