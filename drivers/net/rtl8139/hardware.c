/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"

/** @brief Close DMA admission and verify the same controller accepted it. */
static int disable_master(struct r8139_device *d)
{
    struct pci_dev *pdev = d->pdev;
    uint16_t command;
    if (pci_read_config_word(pdev, PCI_COMMAND, &command) || command == UINT16_MAX)
        return -EIO;
    command = (command & ~PCI_COMMAND_MASTER) | PCI_COMMAND_INTX_DISABLE;
    if (pci_write_config_word(pdev, PCI_COMMAND, command) ||
        pci_read_config_word(pdev, PCI_COMMAND, &command))
        return -EIO;
    return command & PCI_COMMAND_MASTER ? -EIO : 0;
}

/** @brief Request D0 and reject malformed or cyclic capability chains.
 * @param d Controller with mastering disabled. @return Zero or a negative errno.
 * Initialization only. D3 settling may sleep.
 */
static int enter_d0(struct r8139_device *d)
{
    struct pci_dev *pdev = d->pdev;
    uint16_t status;
    uint8_t next;
    if (pci_read_config_word(pdev, PCI_STATUS, &status)) return -EIO;
    if (!(status & PCI_STATUS_CAP_LIST)) return 0;
    if (pci_read_config_byte(pdev, PCI_CAPABILITY_LIST, &next)) return -EIO;
    uint64_t visited = 0;
    while (next) {
        if (next < 0x40 || next > 0xfc || (next & 3)) return -EINVAL;
        uint64_t bit = 1ULL << (next / 4);
        if (visited & bit) return -EINVAL;
        visited |= bit;
        uint16_t cap;
        if (pci_read_config_word(pdev, next, &cap)) return -EIO;
        if ((cap & 0xff) == PCI_CAP_ID_PM) {
            if (next > 0xf8) return -EINVAL;
            int offset = next + PCI_PM_CTRL;
            uint16_t power;
            if (pci_read_config_word(pdev, offset, &power)) return -EIO;
            if (power & PCI_PM_CTRL_STATE_MASK) {
                /* Keep the write-one-to-clear PME status untouched. */
                power &= ~(PCI_PM_CTRL_PME_STATUS | PCI_PM_CTRL_STATE_MASK);
                if (pci_write_config_word(pdev, offset, power)) return -EIO;
                d->api->sleep_ms(10);
                if (pci_read_config_word(pdev, offset, &power) || (power & PCI_PM_CTRL_STATE_MASK))
                    return -EIO;
            }
        }
        next = cap >> 8;
    }
    return 0;
}

/** @brief Reset both DMA engines with a bounded completion wait.
 * @param d Retained I/O window, bus mastering disabled.
 * @param sleepable True only for init/fini without a device lock.
 * @return Zero or negative timeout/EIO; a failed reset never releases DMA.
 */
static int reset(struct r8139_device *d, bool sleepable)
{
    r8139_write16(d, R8139_IMR, 0);
    r8139_write8(d, R8139_COMMAND, R8139_CMD_RESET);
    unsigned attempts = sleepable ? 100u : 10000u;
    for (unsigned i = 0; i < attempts; ++i) {
        uint8_t command = r8139_read8(d, R8139_COMMAND);
        if (command == UINT8_MAX)
            return -5;
        if (!(command & R8139_CMD_RESET)) {
            r8139_write16(d, R8139_IMR, 0);
            r8139_write16(d, R8139_ISR, UINT16_MAX);
            return 0;
        }
        if (sleepable)
            d->api->sleep_ms(1);
        else
            __asm__ volatile("pause" : : : "memory");
    }
    return -110;
}

/** @brief Select the exact RTL8139 I/O BAR and leave both engines reset.
 * @param d Fresh device context with validated services.
 * @return Zero or negative errno, retaining partial PCI state for cleanup.
 */
int r8139_probe(struct r8139_device *d)
{
    struct pci_dev *pdev = d->pdev;
    if (pdev->hdr_type != PCI_HEADER_TYPE_NORMAL ||
        pci_read_config_word(pdev, PCI_COMMAND, &d->original_command) ||
        d->original_command == UINT16_MAX)
        return -ENODEV;
    d->command_saved = true;
    int rc = disable_master(d);
    if (!rc) rc = enter_d0(d);
    if (!rc) rc = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
    if (rc) return rc;
    uint32_t bar;
    if (pci_read_config_dword(pdev, PCI_BASE_ADDRESS_0, &bar)) return -EIO;
    uint32_t port = bar & PCI_BASE_ADDRESS_IO_MASK;
    if (!(bar & PCI_BASE_ADDRESS_SPACE_IO) || !port || (port & 0xffu) || port > 0xff00u)
        return -ENODEV;
    uint16_t command = (d->original_command & ~PCI_COMMAND_MASTER) |
                       PCI_COMMAND_IO | PCI_COMMAND_INTX_DISABLE;
    if (pci_write_config_word(pdev, PCI_COMMAND, command) ||
        pci_read_config_word(pdev, PCI_COMMAND, &command) ||
        command == UINT16_MAX || !(command & PCI_COMMAND_IO))
        return -EIO;
    d->io_base = port;
    r8139_write16(d, R8139_IMR, 0);
    r8139_write8(d, R8139_CFG9346, 0xc0);
    r8139_write8(d, R8139_CONFIG1, r8139_read8(d, R8139_CONFIG1) & ~3u);
    r8139_write8(d, R8139_CFG9346, 0);
    rc = reset(d, true);
    if (rc)
        return rc;
    unsigned any = 0;
    for (unsigned i = 0; i < 6; ++i) {
        d->mac[i] = r8139_read8(d, R8139_MAC + i);
        any |= d->mac[i];
    }
    return (!any || (d->mac[0] & 1)) ? -5 : 0;
}

/** @brief Retain complete RX and TX mappings before enabling either engine.
 * @param d Reset controller. @return Zero or ENOMEM with partial leases retained.
 */
int r8139_allocate(struct r8139_device *d)
{
    struct device *dev = &d->pdev->dev;
    d->rx = dma_alloc_coherent(dev, R8139_RX_PAGES * 4096, &d->rx_dma, GFP_KERNEL);
    if (!d->rx) return -ENOMEM;
    d->tx = dma_alloc_coherent(dev, R8139_TX_PAGES * 4096, &d->tx_dma, GFP_KERNEL);
    return d->tx ? 0 : -ENOMEM;
}

/** @brief Reinitialize classic-mode registers from complete, quiesced DMA leases.
 * @param d Exclusively owned reset controller. @return Zero or negative EIO.
 * No sleep or allocation; callable during a lock-held recovery.
 */
int r8139_activate(struct r8139_device *d)
{
    struct pci_dev *pdev = d->pdev;
    d->rx_next = d->tx_next = 0;
    for (unsigned i = 0; i < R8139_RX_PAGES * 4096; ++i)
        d->rx[i] = 0;
    for (unsigned i = 0; i < R8139_TX_COUNT; ++i) {
        d->tx_pending[i] = false;
        r8139_write32(d, R8139_TSAD + i * 4, d->tx_dma + i * R8139_TX_BYTES);
    }
    r8139_write32(d, R8139_RBSTART, d->rx_dma);
    r8139_write32(d, R8139_MAR, UINT32_MAX);
    r8139_write32(d, R8139_MAR + 4, UINT32_MAX);
    r8139_write32(d, R8139_MISSED, 0);
    r8139_write16(d, R8139_IMR, 0);
    r8139_write16(d, R8139_ISR, UINT16_MAX);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    uint16_t command;
    const uint16_t enable = PCI_COMMAND_IO | PCI_COMMAND_MASTER;
    if (pci_read_config_word(pdev, PCI_COMMAND, &command) || command == UINT16_MAX ||
        pci_write_config_word(pdev, PCI_COMMAND, command | enable | PCI_COMMAND_INTX_DISABLE) ||
        pci_read_config_word(pdev, PCI_COMMAND, &command) ||
        command == UINT16_MAX || (command & enable) != enable)
        return -EIO;
    /* The receive configuration is writable once RX/TX have been enabled. */
    r8139_write8(d, R8139_COMMAND, R8139_CMD_RX | R8139_CMD_TX);
    r8139_write32(d, R8139_TCR, R8139_TX_CONFIG);
    r8139_write32(d, R8139_RCR, R8139_RX_CONFIG);
    r8139_write16(d, R8139_CAPR, (uint16_t)-16);
    command = r8139_read8(d, R8139_COMMAND);
    return (command == UINT8_MAX ||
            (command & (R8139_CMD_RX | R8139_CMD_TX)) != (R8139_CMD_RX | R8139_CMD_TX)) ? -5 : 0;
}

/** @brief Close packet admission and DMA without freeing unproven resources.
 * @param d Callback-pinned controller under its device lock.
 */
void r8139_fault(struct r8139_device *d)
{
    d->fault = true;
    r8139_write16(d, R8139_IMR, 0);
    r8139_write8(d, R8139_COMMAND, 0);
    (void)disable_master(d);
}

/** @brief Recover lost progress by resetting both engines before DMA reuse.
 * @param d Callback-pinned device under its lock. @return Zero or negative errno.
 */
int r8139_recover(struct r8139_device *d)
{
    int rc = disable_master(d);
    if (!rc)
        rc = reset(d, false);
    if (!rc)
        rc = r8139_activate(d);
    if (rc)
        r8139_fault(d);
    else
        ++d->recoveries;
    return rc;
}

/** @brief Prove both controller reset and bus-master disable before teardown.
 * @param d Context after callback drain, including partial initialization.
 * @return Zero on safe STOP; negative errno retains device and all DMA leases.
 */
int r8139_stop(struct r8139_device *d)
{
    d->active = false;
    int rc = d->command_saved ? disable_master(d) : 0;
    if (d->io_base && !rc) {
        int reset_rc = reset(d, true);
        if (!rc)
            rc = reset_rc;
    }
    if (!rc && d->command_saved)
        rc = disable_master(d);
    return rc;
}

/** @brief Release the exact DMA leases only after the caller proved STOP.
 * @param d Stopped device; fields are cleared to make partial cleanup idempotent.
 */
void r8139_free(struct r8139_device *d)
{
    if (d->rx)
        dma_free_coherent(&d->pdev->dev, R8139_RX_PAGES * 4096, d->rx, d->rx_dma);
    if (d->tx)
        dma_free_coherent(&d->pdev->dev, R8139_TX_PAGES * 4096, d->tx, d->tx_dma);
    d->rx_dma = d->tx_dma = 0;
    d->rx = d->tx = NULL;
}
