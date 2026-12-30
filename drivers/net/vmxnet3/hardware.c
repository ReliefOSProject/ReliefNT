/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"

/** @brief Issue a synchronous VMXNET3 command and read its completion.
 * @param d Mapped device. @param command Command word. @return Device's completion word.
 */
uint32_t vmx_command(struct vmx_device *d, uint32_t command)
{
    uint64_t flags;
    spin_lock_irqsave(&d->command_lock, flags);
    vmx_io_write(d->bar[1], VMX_COMMAND, command);
    uint32_t result = vmx_io_read(d->bar[1], VMX_COMMAND);
    spin_unlock_irqrestore(&d->command_lock, flags);
    return result;
}

/** @brief Map, stop and negotiate the revision 1 / UPT 1 protocol.
 * @param d Selected PCI device. @return Zero or negative errno, retaining any partial resources.
 */
int vmx_hardware_start(struct vmx_device *d)
{
    struct pci_dev *pdev = d->pdev;
    if (pci_read_config_word(pdev, PCI_COMMAND, &d->original_command) ||
        d->original_command == UINT16_MAX)
        return -EIO;
    d->command_saved = true;
    u16 command = d->original_command & ~(PCI_COMMAND_MEMORY | PCI_COMMAND_IO | PCI_COMMAND_MASTER);
    if (pci_write_config_word(pdev, PCI_COMMAND, command)) return -EIO;
    int err = pci_set_power_state(pdev, PCI_D0);
    if (err) return err;
    err = pci_request_regions(pdev, "vmxnet3");
    if (err) return err;
    d->regions_requested = true;
    for (unsigned i = 0; i < 2; ++i) {
        struct resource *res = pci_resource_n(pdev, i);
        if (resource_type(res) != IORESOURCE_MEM || (res->flags & IORESOURCE_MEM_64) ||
            resource_size(res) < VMX_BAR_BYTES)
            return -ENODEV;
        d->bar[i] = pci_iomap(pdev, i, VMX_BAR_BYTES);
        if (!d->bar[i]) return -ENOMEM;
    }
    if (pci_write_config_word(pdev, PCI_COMMAND, command | PCI_COMMAND_INTX_DISABLE |
                              PCI_COMMAND_MEMORY)) return -EIO;
    vmx_io_write(d->bar[0], VMX_IMR, 1);
    /* Until quiesced, the function may retain a previous owner's DMA state. */
    d->exposed = true;
    if (vmx_command(d, VMX_QUIESCE) || vmx_command(d, VMX_RESET))
        return -5;
    d->exposed = false;
    uint32_t revision = vmx_io_read(d->bar[1], VMX_REVISION);
    uint32_t upt = vmx_io_read(d->bar[1], VMX_UPT);
    if (revision == UINT32_MAX || upt == UINT32_MAX || !(revision & 1u) || !(upt & 1u))
        return -95;
    vmx_io_write(d->bar[1], VMX_REVISION, 1);
    vmx_io_write(d->bar[1], VMX_UPT, 1);
    uint32_t low = vmx_io_read(d->bar[1], VMX_MAC_LOW), high = vmx_io_read(d->bar[1], VMX_MAC_HIGH);
    for (unsigned i = 0; i < 4; ++i)
        d->mac[i] = (uint8_t)(low >> (8 * i));
    d->mac[4] = (uint8_t)high;
    d->mac[5] = (uint8_t)(high >> 8);
    unsigned any = 0;
    for (unsigned i = 0; i < 6; ++i)
        any |= d->mac[i];
    if (!any || (d->mac[0] & 1))
        return -22;
    return 0;
}

/** @brief Quiesce and reset synchronously, retaining backing on failed STOP.
 * @param d Context whose callbacks have already drained. @return Zero or -EIO.
 */
int vmx_hardware_stop(struct vmx_device *d)
{
    __atomic_store_n(&d->active,false,__ATOMIC_RELEASE);
    vmx_interrupt_stop(d);
    int failed = 0;
    if (d->exposed && d->bar[1]) {
        if (vmx_command(d, VMX_QUIESCE))
            failed = 1;
        if (!failed && vmx_command(d, VMX_RESET))
            failed = 1;
    }
    if (d->command_saved) {
        pci_clear_master(d->pdev);
        if (d->pdev->is_busmaster)
            failed = 1;
    }
    if (failed)
        return -5;
    d->exposed = false;
    return 0;
}

/** @brief Read IRQ-cached carrier, or query the device in polling fallback.
 * @param d Device retained by an admitted callback. @return Nonzero if link is up.
 * Task context under network execution; IRQ events may refresh the cache.
 */
int vmx_link(struct vmx_device *d)
{
    if (!d->active || __atomic_load_n(&d->broken, __ATOMIC_RELAXED))
        return 0;
    if (d->irq_handle) {
        if (vmx_interrupt_events(d)) return 0;
        if (!d->link_valid) vmx_refresh_link(d);
    } else {
        vmx_refresh_link(d);
    }
    return d->link_up;
}

/** @brief Refresh task-owned carrier state with one serialized device query.
 * @param d Active device retained through the calling driver callback.
 */
void vmx_refresh_link(struct vmx_device *d)
{
    uint32_t link=vmx_command(d,VMX_GET_LINK);
    d->link_up=link!=UINT32_MAX && (link&1u)!=0;
    d->link_valid=true;
}
