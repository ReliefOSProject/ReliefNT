/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/pci.h>

/* CF8/CFC exposes the first 256 bytes of segment zero. Validate before
 * narrowing the offset so extended-register requests cannot wrap. */
static int config_status(const struct pci_dev *dev, int where, unsigned int width)
{
    if (!dev || !dev->bus)
        return PCIBIOS_DEVICE_NOT_FOUND;
    if ((unsigned int)where > 256 - width || (where & (width - 1)))
        return PCIBIOS_BAD_REGISTER_NUMBER;
    return PCIBIOS_SUCCESSFUL;
}

int pci_read_config_byte(const struct pci_dev *dev, int where, u8 *value)
{
    int status = config_status(dev, where, 1);
    if (status)
        return status;
    u32 word = pci_config_read32(dev->bus->number, PCI_SLOT(dev->devfn), PCI_FUNC(dev->devfn), where & ~3);
    *value = word >> (8 * (where & 3));
    return 0;
}
EXPORT_SYMBOL(pci_read_config_byte);

int pci_read_config_word(const struct pci_dev *dev, int where, u16 *value)
{
    int status = config_status(dev, where, 2);
    if (status)
        return status;
    *value = pci_config_read16(dev->bus->number, PCI_SLOT(dev->devfn), PCI_FUNC(dev->devfn), where);
    return 0;
}
EXPORT_SYMBOL(pci_read_config_word);

int pci_read_config_dword(const struct pci_dev *dev, int where, u32 *value)
{
    int status = config_status(dev, where, 4);
    if (status)
        return status;
    *value = pci_config_read32(dev->bus->number, PCI_SLOT(dev->devfn), PCI_FUNC(dev->devfn), where);
    return 0;
}
EXPORT_SYMBOL(pci_read_config_dword);

/* Native byte and word writes preserve neighboring write-one-to-clear bits. */
int pci_write_config_byte(const struct pci_dev *dev, int where, u8 value)
{
    int status = config_status(dev, where, 1);
    if (status)
        return status;
    pci_config_write8(dev->bus->number, PCI_SLOT(dev->devfn), PCI_FUNC(dev->devfn), where, value);
    return 0;
}
EXPORT_SYMBOL(pci_write_config_byte);

int pci_write_config_word(const struct pci_dev *dev, int where, u16 value)
{
    int status = config_status(dev, where, 2);
    if (status)
        return status;
    pci_config_write16(dev->bus->number, PCI_SLOT(dev->devfn), PCI_FUNC(dev->devfn), where, value);
    return 0;
}
EXPORT_SYMBOL(pci_write_config_word);

int pci_write_config_dword(const struct pci_dev *dev, int where, u32 value)
{
    int status = config_status(dev, where, 4);
    if (status)
        return status;
    pci_config_write32(dev->bus->number, PCI_SLOT(dev->devfn), PCI_FUNC(dev->devfn), where, value);
    return 0;
}
EXPORT_SYMBOL(pci_write_config_dword);

/* The platform keeps the firmware's BAR assignments. Enable only address
 * spaces that have an assigned BAR, skipping the upper half of 64-bit BARs.
 * The driver core serializes probe and teardown for a given function. */
static int enable_bars(struct pci_dev *pdev, u16 requested)
{
    if (!pdev || pdev->hdr_type != PCI_HEADER_TYPE_NORMAL) return -ENODEV;
    if (atomic_inc_return(&pdev->enable_cnt) > 1) return 0;
    u16 command, wanted = 0;
    if (pci_read_config_word(pdev, PCI_COMMAND, &command) || command == UINT16_MAX)
        goto failed;
    for (int pos = PCI_BASE_ADDRESS_0; pos <= PCI_BASE_ADDRESS_5; pos += 4) {
        u32 bar;
        if (pci_read_config_dword(pdev, pos, &bar)) goto failed;
        if (!bar || bar == UINT32_MAX) continue;
        if (bar & PCI_BASE_ADDRESS_SPACE_IO) {
            if (bar & PCI_BASE_ADDRESS_IO_MASK) wanted |= PCI_COMMAND_IO;
        } else {
            u64 address = bar & PCI_BASE_ADDRESS_MEM_MASK;
            if ((bar & PCI_BASE_ADDRESS_MEM_TYPE_MASK) == PCI_BASE_ADDRESS_MEM_TYPE_64) {
                u32 high;
                if (pos == PCI_BASE_ADDRESS_5 || pci_read_config_dword(pdev, pos + 4, &high))
                    goto failed;
                address |= (u64)high << 32;
                pos += 4;
            }
            if (address) wanted |= PCI_COMMAND_MEMORY;
        }
    }
    wanted &= requested;
    if ((command & wanted) != wanted) {
        u16 readback;
        if (pci_write_config_word(pdev, PCI_COMMAND, command | wanted) ||
            pci_read_config_word(pdev, PCI_COMMAND, &readback) || readback == UINT16_MAX ||
            (readback & wanted) != wanted) {
            pci_write_config_word(pdev, PCI_COMMAND, command);
            goto failed;
        }
    }
    return 0;
failed:
    atomic_dec(&pdev->enable_cnt);
    return -EIO;
}

int pci_enable_device(struct pci_dev *dev)
{
    return enable_bars(dev, PCI_COMMAND_IO | PCI_COMMAND_MEMORY);
}
EXPORT_SYMBOL(pci_enable_device);

int pci_enable_device_mem(struct pci_dev *dev)
{
    return enable_bars(dev, PCI_COMMAND_MEMORY);
}
EXPORT_SYMBOL(pci_enable_device_mem);

static void change_master(struct pci_dev *dev, bool enable)
{
    u16 command;
    if (pci_read_config_word(dev, PCI_COMMAND, &command) || command == UINT16_MAX) return;
    u16 value = enable ? command | PCI_COMMAND_MASTER : command & ~PCI_COMMAND_MASTER;
    if (command != value && pci_write_config_word(dev, PCI_COMMAND, value)) return;
    if (!pci_read_config_word(dev, PCI_COMMAND, &command) && command != UINT16_MAX)
        dev->is_busmaster = (command & PCI_COMMAND_MASTER) != 0;
}

void pci_set_master(struct pci_dev *dev) { change_master(dev, true); }
EXPORT_SYMBOL(pci_set_master);
void pci_clear_master(struct pci_dev *dev) { change_master(dev, false); }
EXPORT_SYMBOL(pci_clear_master);

void pci_disable_device(struct pci_dev *dev)
{
    if (pci_is_enabled(dev) && atomic_dec_and_test(&dev->enable_cnt)) pci_clear_master(dev);
}
EXPORT_SYMBOL(pci_disable_device);
