/* SPDX-License-Identifier: Apache-2.0 */
#include "r8169_internal.h"

static int map_registers(struct rtl_device *d)
{
    static const unsigned int preference[] = {2, 1, 0, 4, 3, 5};
    struct pci_dev *pdev = d->pdev;
    for (unsigned int i = 0; i < PCI_STD_NUM_BARS; ++i) {
        int bar = preference[i];
        if (!(pci_resource_flags(pdev, bar) & IORESOURCE_MEM) ||
            pci_resource_len(pdev, bar) < d->mmio_bytes)
            continue;
        d->registers = pci_iomap(pdev, bar, d->mmio_bytes);
        if (d->registers) return 0;
    }
    if (d->family != RTL_FAMILY_8168) return -ENODEV;
    /* Older 8168 chips expose the same register bank through port I/O. */
    for (int bar = 0; bar < PCI_STD_NUM_BARS; ++bar) {
        if (!(pci_resource_flags(pdev, bar) & IORESOURCE_IO) ||
            pci_resource_len(pdev, bar) < 0x100)
            continue;
        d->registers = pci_iomap(pdev, bar, 0x100);
        if (!d->registers) continue;
        d->io_base = pci_resource_start(pdev, bar);
        d->mmio_bytes = 0x100;
        return 0;
    }
    return -ENODEV;
}

/** @brief Probe a selected Realtek function and retain its MMIO/PCI state.
 * @param d Selected PCI identity with validated kernel services.
 * @return Zero with identified hardware and valid station address, or negative errno.
 * Bus mastering remains disabled until rings have been fully allocated.
 */
int rtl_hardware_probe(struct rtl_device *d)
{
    d->present = true;
    struct pci_dev *pdev = d->pdev;
    if (pdev->hdr_type != PCI_HEADER_TYPE_NORMAL || pdev->class >> 8 != 0x0200)
        return -ENODEV;
    d->family = pdev->device == 0x8125 ? RTL_FAMILY_8125 : RTL_FAMILY_8168;
    d->mmio_bytes = d->family == RTL_FAMILY_8125 ? 0x10000 : 0x1000;
    if (pci_read_config_word(pdev, PCI_COMMAND, &d->original_command) ||
        d->original_command == UINT16_MAX)
        return -EIO;
    d->command_saved = true;
    u16 command = (d->original_command & ~(PCI_COMMAND_MEMORY | PCI_COMMAND_IO |
                                          PCI_COMMAND_MASTER)) | PCI_COMMAND_INTX_DISABLE;
    if (pci_write_config_word(pdev, PCI_COMMAND, command)) return -EIO;
    int rc = pci_set_power_state(pdev, PCI_D0);
    if (rc) return rc;
    rc = pci_request_regions(pdev, "r8169");
    if (rc) return rc;
    d->regions_requested = true;
    rc = map_registers(d);
    if (rc) return rc;
    command |= d->io_base ? PCI_COMMAND_IO : PCI_COMMAND_MEMORY;
    if (pci_write_config_word(pdev, PCI_COMMAND, command)) return -EIO;
    d->xid = rtl_read32(d, 0x40) & 0x7cf00000u;
    rc = d->family == RTL_FAMILY_8125 ? rtl8125_identify(d) : rtl8168_identify(d);
    if (rc) {
        pr_warn(
            "[r8169] unsupported Realtek %04x:%04x XID=%08x\n",
            pdev->vendor, pdev->device, d->xid);
        return rc;
    }
    /* The firmware-loaded station address is retained before MAC reset. */
    if (d->family == RTL_FAMILY_8125) {
        uint32_t low = rtl_read32(d, 0x19e0);
        uint16_t high = rtl_read16(d, 0x19e4);
        for (unsigned i = 0; i < 4; ++i)
            d->mac[i] = low >> (i * 8);
        d->mac[4] = high;
        d->mac[5] = high >> 8;
    } else {
        rc = rtl8168_read_mac(d);
        if (rc)
            return rc;
    }
    unsigned any = 0;
    for (unsigned i = 0; i < 6; ++i)
        any |= d->mac[i];
    if (!any || (d->mac[0] & 1))
        return -5;
    return 0;
}

/** @brief Confirm controller reset and close PCI bus-master admission.
 * @param d Device with callback users drained; partial probe is accepted.
 * @return Zero if allocations may be released, or negative errno retaining them.
 */
int rtl_hardware_stop(struct rtl_device *d)
{
    d->active = false;
    int rc = 0;
    if ((d->registers || d->io_base) && d->chip_name) {
        /* Clear a previous initialization timeout before attempting recovery. */
        d->io_error = 0;
        rc = d->family == RTL_FAMILY_8125 ? rtl8125_stop(d) : rtl8168_stop(d);
    }
    if (d->command_saved) {
        pci_clear_master(d->pdev);
        if (d->pdev->is_busmaster)
            rc = -5;
    }
    return rc;
}
