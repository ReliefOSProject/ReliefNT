/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"

/** @brief Wait with a millisecond bound while initialization owns the device.
 * @param d Live MMIO device. @param reg Register offset. @param mask Bits to inspect.
 * @param want Required masked value. @param milliseconds Maximum sleeps.
 * @return Zero for matching bits, -ETIMEDOUT otherwise; task context, no spinlock held.
 */
static int wait_bits(struct e1k_device *d, unsigned reg, uint32_t mask,
                     uint32_t want, unsigned milliseconds)
{
    for (unsigned i=0;;++i) {
        if ((e1k_read(d,reg)&mask)==want) return 0;
        if (i==milliseconds) return -110;
        msleep(1);
    }
}

/** @brief Map and reset one already selected supported PCIe controller.
 * @param d Selected PCI identity with validated services; retains partial state.
 * @return Zero, -ENODEV, -EINVAL, -ENOMEM or -ETIMEDOUT; no DMA buffers are allocated.
 */
int e1k_hardware_start(struct e1k_device *d)
{
    d->present=true;
    struct pci_dev *pdev = d->pdev;
    if (pci_read_config_word(pdev, PCI_COMMAND, &d->original_command) ||
        d->original_command == UINT16_MAX)
        return -EIO;
    d->command_saved = true;
    u16 command = d->original_command & ~(PCI_COMMAND_MEMORY | PCI_COMMAND_IO | PCI_COMMAND_MASTER);
    if (pci_write_config_word(pdev, PCI_COMMAND, command)) return -EIO;
    int err = pci_set_power_state(pdev, PCI_D0);
    if (err) return err;
    err = pci_request_regions(pdev, "e1000e");
    if (err) return err;
    d->regions_requested = true;
    if (!(pci_resource_flags(pdev, 0) & IORESOURCE_MEM) ||
        pci_resource_len(pdev, 0) < E1K_MMIO_BYTES) return -ENODEV;
    d->registers = pci_iomap(pdev, 0, E1K_MMIO_BYTES);
    if (!d->registers) return -ENOMEM;
    if (pci_write_config_word(pdev, PCI_COMMAND, command | PCI_COMMAND_INTX_DISABLE |
                              PCI_COMMAND_MEMORY)) return -EIO;
    /* EEPROM may still be loading after PCI D0 entry. All waits are bounded. */
    msleep(10);
    e1k_write(d,E1K_IMC,0xffffffffu);
    e1k_write(d,E1K_RCTL,0);
    e1k_write(d,E1K_TCTL,0);
    e1k_write(d,E1K_CTRL,e1k_read(d,E1K_CTRL)|E1K_CTRL_GIO_DISABLE);
    e1k_flush(d);
    int rc=wait_bits(d,E1K_STATUS,E1K_STATUS_MASTER,0,100);
    if (rc) return rc;
    e1k_write(d,E1K_CTRL,e1k_read(d,E1K_CTRL)|E1K_CTRL_RST);
    e1k_flush(d);
    msleep(20);
    rc=wait_bits(d,E1K_CTRL,E1K_CTRL_RST,0,100);
    if (rc) return rc;
    e1k_write(d,E1K_IMC,0xffffffffu);
    (void)e1k_read(d,E1K_ICR);
    rc=wait_bits(d,E1K_EECD,1u<<9,1u<<9,1000);
    if (rc) return rc;
    e1k_write(d,E1K_GCR,e1k_read(d,E1K_GCR)|(1u<<22));
    /* No pause offload is advertised: protocol checksums remain in software. */
    e1k_write(d,E1K_FCAL,0); e1k_write(d,E1K_FCAH,0); e1k_write(d,E1K_FCT,0);
    return e1k_setup_link(d);
}

/** @brief Stop all ring DMA before backing or MMIO can be released.
 * @param d Retained device after callback admission closes and existing callbacks drain.
 * @return Zero if hardware stopped, -ETIMEDOUT if any backing must remain retained.
 */
int e1k_hardware_stop(struct e1k_device *d)
{
    d->active=false;
    if (!d->registers) return 0;
    e1k_write(d,E1K_IMC,0xffffffffu);
    e1k_write(d,E1K_RCTL,0); e1k_write(d,E1K_TCTL,0);
    e1k_write(d,E1K_CTRL_EXT,e1k_read(d,E1K_CTRL_EXT)&~E1K_DRV_LOAD);
    e1k_write(d,E1K_CTRL,e1k_read(d,E1K_CTRL)|E1K_CTRL_GIO_DISABLE);
    e1k_flush(d);
    msleep(10);
    pci_clear_master(d->pdev);
    if (d->pdev->is_busmaster) return -EIO;
    int rc=wait_bits(d,E1K_STATUS,E1K_STATUS_MASTER,0,100);
    if (rc) return rc;
    e1k_write(d,E1K_CTRL,e1k_read(d,E1K_CTRL)|E1K_CTRL_RST);
    e1k_flush(d);
    msleep(20);
    return wait_bits(d,E1K_CTRL,E1K_CTRL_RST,0,100);
}
