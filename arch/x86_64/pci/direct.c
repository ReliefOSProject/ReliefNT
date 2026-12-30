/* SPDX-License-Identifier: Apache-2.0 */
#include <asm/pci_x86.h>
#include <linux/io.h>
#include <linux/spinlock.h>

#define PCI_CONF1_ADDRESS 0xcf8
#define PCI_CONF1_DATA 0xcfc

DEFINE_RAW_SPINLOCK(pci_config_lock);

static int conf1_address(unsigned int domain, unsigned int bus, unsigned int devfn,
                         int reg, int len, u32 *address)
{
    if (domain || bus > 255 || devfn > 255) return PCIBIOS_DEVICE_NOT_FOUND;
    if ((len != 1 && len != 2 && len != 4) || reg < 0 ||
        reg > PCI_CFG_SPACE_SIZE - len || (reg & (len - 1)))
        return PCIBIOS_BAD_REGISTER_NUMBER;
    *address = 0x80000000u | (bus << 16) | (devfn << 8) | (reg & ~3u);
    return PCIBIOS_SUCCESSFUL;
}

static int pci_conf1_read(unsigned int domain, unsigned int bus, unsigned int devfn,
                          int reg, int len, u32 *val)
{
    u32 address;
    int rc = conf1_address(domain, bus, devfn, reg, len, &address);
    if (rc) return rc;
    unsigned long flags;
    raw_spin_lock_irqsave(&pci_config_lock, flags);
    outl(address, PCI_CONF1_ADDRESS);
    if (len == 1) *val = inb(PCI_CONF1_DATA + (reg & 3));
    else if (len == 2) *val = inw(PCI_CONF1_DATA + (reg & 2));
    else *val = inl(PCI_CONF1_DATA);
    raw_spin_unlock_irqrestore(&pci_config_lock, flags);
    return PCIBIOS_SUCCESSFUL;
}

static int pci_conf1_write(unsigned int domain, unsigned int bus, unsigned int devfn,
                           int reg, int len, u32 val)
{
    u32 address;
    int rc = conf1_address(domain, bus, devfn, reg, len, &address);
    if (rc) return rc;
    unsigned long flags;
    raw_spin_lock_irqsave(&pci_config_lock, flags);
    outl(address, PCI_CONF1_ADDRESS);
    if (len == 1) outb(val, PCI_CONF1_DATA + (reg & 3));
    else if (len == 2) outw(val, PCI_CONF1_DATA + (reg & 2));
    else outl(val, PCI_CONF1_DATA);
    raw_spin_unlock_irqrestore(&pci_config_lock, flags);
    return PCIBIOS_SUCCESSFUL;
}

const struct pci_raw_ops pci_direct_conf1 = { .read = pci_conf1_read, .write = pci_conf1_write };
