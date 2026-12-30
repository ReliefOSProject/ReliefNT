/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/lock.h>
#include "platform.h"
#include "transport_internal.h"
#include <reliefnt/mount.h>
#include <linux/dma-mapping.h>
#include <linux/delay.h>
#include <linux/ktime.h>

/** @brief Record firmware session-protection replies and notifications without frame data.
 * @param device Retained device with worker-owned context. @param level Log priority.
 */
static void platform_time_event_diagnose(const struct iwl9000_device *device, const char *level)
{
    const struct iwl9000_context *context = &device->station.context;
    if (context->time_event_response_received) {
        const struct iwm_time_event_resp *response = &context->time_event_response;
        dev_printk(level, &device->pdev->dev,
            "[iwl9000] time-event response action=%u status=%08x type=%u uid=%08x mac-id-color=%08x\n",
            context->time_event_action, response->status, response->id,
            response->unique_id, response->id_and_color);
    }
    if (context->time_event_notification_received) {
        const struct iwm_time_event_notif *notification = &context->time_event_notification;
        dev_printk(level, &device->pdev->dev,
            "[iwl9000] time-event notification action=%x status=%u uid=%08x mac-id-color=%08x "
            "active=%u started=%u ended=%u error=%d\n",
            notification->action, notification->status, notification->unique_id,
            notification->id_and_color, context->time_event_active, context->time_event_started,
            context->time_event_ended, context->time_event_error);
    }
}

/** @brief Retain production initialization and recovery stage transitions in dmesg.
 * @param context Exclusively admitted device. @param stage Static stage name.
 * @param result -EINPROGRESS for entry, zero for completion or a negative errno.
 * Reads retained metadata only and remains available in both product profiles.
 */
static void platform_trace(void *context, const char *stage, int result)
{
    const struct iwl9000_device *device = context;
    const struct iwl9000_transport *transport = &device->transport;
    const char *level = result && result != -EINPROGRESS ? KERN_WARNING : KERN_INFO;
    dev_printk(level, &device->pdev->dev,
        "[iwl9000] %02x:%02x.%u stage=%s result=%d phase=%u state=%u image=%u\n",
        device->pdev->bus->number, PCI_SLOT(device->pdev->devfn), PCI_FUNC(device->pdev->devfn), stage, result,
        device->radio.phase, transport->state, transport->image_type);
    if (!__builtin_strncmp(stage, "time-event-", 11))
        platform_time_event_diagnose(device, level);
    if (!__builtin_strncmp(stage, "scan-", 5)) {
        const struct iwl9000_scan *scan = &device->radio.scan;
        dev_printk(level, &device->pdev->dev,
            "[iwl9000] scan request-version=%u channel-format=%u active=%u aborting=%u done=%u results=%u dropped=%u error=%d\n",
            scan->request_version, scan->extended_tail ? 2u : 1u,
            scan->active, scan->aborting, scan->done, scan->count, scan->dropped, scan->error);
    }
    if (device->radio.phase == IWL9000_RADIO_NVM &&
        (!__builtin_strcmp(stage, "nvm-read") || !__builtin_strcmp(stage, "nvm-section")))
        dev_printk(level, &device->pdev->dev,
            "[iwl9000] nvm section=%u offset=%u bytes=%u reply-valid=%u reply-type=%u reply-offset=%u length=%u status=%u\n",
            transport->nvm_trace.section, transport->nvm_trace.offset,
            transport->nvm_trace.response_size, transport->nvm_trace.response_valid,
            transport->nvm_trace.response_type, transport->nvm_trace.response_offset,
            transport->nvm_trace.response_length, transport->nvm_trace.response_status);
}

/** @copydoc iwl9000_platform_diagnose */
void iwl9000_platform_diagnose(const struct iwl9000_device *device, int error)
{
    const struct iwl9000_transport *transport = &device->transport;
    dev_warn(&device->pdev->dev,
        "[iwl9000] %02x:%02x.%u phase=%u error=%d state=%u image=%u fatal=%d\n",
        device->pdev->bus->number, PCI_SLOT(device->pdev->devfn), PCI_FUNC(device->pdev->devfn), device->radio.phase,
        error, transport->state, transport->image_type,
        __atomic_load_n(&transport->fatal_error, __ATOMIC_ACQUIRE));
    dev_warn(&device->pdev->dev,
        "[iwl9000] transport alive=%u dma=%u commands=%u hw-rev=%x irq-mask=%x pending=%x\n",
        transport->alive_received, transport->dma_started, transport->commands_ready,
        transport->hardware_revision, transport->interrupt_mask,
        __atomic_load_n(&transport->pending_interrupts, __ATOMIC_ACQUIRE));
    dev_warn(&device->pdev->dev,
        "[iwl9000] command cmd=%02x group=%02x queue=%u index=%u active=%u done=%u error=%d bytes=%u capacity=%u\n",
        transport->command.opcode, transport->command.group, transport->command_queue,
        transport->command.index, transport->command.active, transport->command.done,
        transport->command.error, transport->command.length, transport->command.capacity);
    dev_warn(&device->pdev->dev,
        "[iwl9000] rx next=%u write=%u published=%u\n",
        transport->rx_next, transport->rx_write, transport->rx_published);
    const struct iwl9000_context *context = &device->station.context;
    dev_warn(&device->pdev->dev,
        "[iwl9000] context phy=%u channel-format=%u mac=%u station=%u binding=%u quota=%u ready=%u\n",
        context->phy_version, context->channel_version,
        context->mac_version, context->station_version, context->binding_version,
        context->quota_version, context->ready);
    if (!transport->alive_received && transport->boot_trace.cpu)
        dev_warn(&device->pdev->dev,
            "[iwl9000] upload cpu=%u section=%u offset=%u bytes=%u completed=%u\n",
            transport->boot_trace.cpu, transport->boot_trace.section, transport->boot_trace.offset,
            transport->boot_trace.length, transport->boot_trace.completed);
    if (transport->boot_trace.timeout)
        dev_warn(&device->pdev->dev,
            "[iwl9000] boot-timeout csr=%x fh=%x gp=%x reset=%x\n",
            transport->boot_trace.csr, transport->boot_trace.fh,
            transport->boot_trace.gp, transport->boot_trace.reset);
    if (device->radio.phase == IWL9000_RADIO_NVM) {
        dev_warn(&device->pdev->dev,
            "[iwl9000] nvm-read section=%u offset=%u bytes=%u parsing=%u state=%u\n",
            transport->nvm_trace.section, transport->nvm_trace.offset,
            transport->nvm_trace.response_size, transport->nvm_trace.parsing, transport->state);
        if (transport->nvm_trace.response_valid)
            dev_warn(&device->pdev->dev,
                "[iwl9000] nvm-reply type=%u offset=%u length=%u status=%u\n",
                transport->nvm_trace.response_type, transport->nvm_trace.response_offset,
                transport->nvm_trace.response_length, transport->nvm_trace.response_status);
        if (transport->nvm_trace.parsing) {
            const uint32_t *sizes = transport->nvm_trace.section_sizes;
            dev_warn(&device->pdev->dev,
                "[iwl9000] nvm-sections sw=%u phy=%u reg=%u mac=%u hw=%u\n",
                sizes[IWM_NVM_SECTION_TYPE_SW], sizes[IWM_NVM_SECTION_TYPE_PHY_SKU],
                sizes[IWM_NVM_SECTION_TYPE_REGULATORY], sizes[IWM_NVM_SECTION_TYPE_MAC_OVERRIDE],
                sizes[IWM_NVM_SECTION_TYPE_HW_8000]);
            dev_warn(&device->pdev->dev,
                "[iwl9000] nvm-fields version=%x radio=%x sku=%x phy-config=%x addresses=%x\n",
                transport->nvm_trace.version, transport->nvm_trace.radio, transport->nvm_trace.sku,
                transport->nvm_trace.phy_config, transport->nvm_trace.address_count);
        }
    }
    if (device->radio.phase == IWL9000_RADIO_CALIBRATION)
        dev_warn(&device->pdev->dev,
            "[iwl9000] calibration sections=%05x init-complete=%u\n",
            device->radio.database.present, device->radio.database.init_complete);
    if (transport->last_rx.valid)
        dev_warn(&device->pdev->dev,
            "[iwl9000] last-rx cmd=%02x group=%02x queue=%u index=%u bytes=%u\n",
            transport->last_rx.opcode, transport->last_rx.group,
            transport->last_rx.queue, transport->last_rx.index, transport->last_rx.size);
    if (transport->station_trace.valid)
        dev_warn(&device->pdev->dev,
            "[iwl9000] station-cmd opcode=%02x group=%02x version=%u station-version=%u queue=%u "
            "sta-id=%u type=%u mac-id-color=%08x tfd-queue-msk=%08x raw-status=%08x "
            "status-mask=%08x expected=%08x\n",
            transport->station_trace.opcode, transport->station_trace.group,
            transport->station_trace.version, transport->station_trace.station_version,
            transport->station_trace.queue, transport->station_trace.sta_id,
            transport->station_trace.station_type, transport->station_trace.mac_id_n_color,
            transport->station_trace.tfd_queue_msk, transport->station_trace.raw_status,
            transport->station_trace.status_mask, transport->station_trace.expected_status);
    platform_time_event_diagnose(device, KERN_WARNING);
}

/** @brief Read one aligned UC register from the retained device mapping.
 * @param context Device. @param offset Checked transport register offset.
 * @return Ordered raw register value.
 */
static uint32_t platform_read32(void *context, uint32_t offset)
{
    const struct iwl9000_device *device = context;
    return readl(device->registers + offset);
}

/** @brief Write one aligned UC register in the retained device mapping.
 * @param context Device. @param offset Checked register offset. @param value Word.
 */
static void platform_write32(void *context, uint32_t offset, uint32_t value)
{
    const struct iwl9000_device *device = context;
    writel(value, device->registers + offset);
}

/** @brief Write the byte-wide interrupt-coalescing register without adjacent I/O.
 * @param context Device. @param offset Checked byte offset. @param value Byte.
 */
static void platform_write8(void *context, uint32_t offset, uint8_t value)
{
    const struct iwl9000_device *device = context;
    writeb(value, device->registers + offset);
}

/** @brief Read a monotonic clock for bounded transport deadlines.
 * @param context Device, unused. @return Boot microseconds.
 */
static uint64_t platform_now_us(void *context)
{
    (void)context;
    return ktime_to_us(ktime_get());
}

/** @brief Suspend depth-one execution ownership while waiting for hardware.
 * @param context Retained device. @param microseconds Bounded requested delay.
 * @return Zero or suspension errno. The timer core selects a calibrated
 * short wait or a sleep according to the requested delay and IRQ state.
 */
static int platform_wait_us(void *context, uint32_t microseconds)
{
    (void)context;
    struct kernel_execution_suspend_token token = {0};
    int rc = kernel_execution_suspend_irqrestore(&token);
    if (rc) return rc;
    usleep_range(microseconds, (unsigned long)microseconds + 100);
    if (kernel_execution_resume_irqsave(&token)) __builtin_trap();
    return rc;
}

/** @brief Change only PCI bus mastering and verify the controller accepted it.
 * @param context Exclusive device. @param enable Desired master enable bit.
 * @return Zero, ENODEV for removal, or EIO for a rejected command write.
 */
static int platform_busmaster(void *context, bool enable)
{
    const struct iwl9000_device *device = context;
    struct pci_dev *pdev = device->pdev;
    if (enable) pci_set_master(pdev);
    else pci_clear_master(pdev);
    u16 actual;
    if (pci_read_config_word(pdev, PCI_COMMAND, &actual) || actual == UINT16_MAX) return -ENODEV;
    return !!(actual & PCI_COMMAND_MASTER) == enable ? 0 : -EIO;
}

/** @brief Allocate an init-owned coherent lease and obtain its supervisor alias.
 * @param context Device under init admission. @param size Nonzero byte request.
 * @param mask Inclusive final DMA byte. @param out_data Required CPU output.
 * @param out_address Required physical output. @return Zero or ENOMEM/ERANGE.
 */
static int platform_dma_alloc(void *context, uint32_t size, uint64_t mask,
                               uint8_t **out_data, uint64_t *out_address)
{
    const struct iwl9000_device *device = context;
    if (mask != device->pdev->dev.coherent_dma_mask) return -ERANGE;
    *out_data = dma_alloc_coherent(&device->pdev->dev, size, out_address, GFP_KERNEL);
    return *out_data ? 0 : -ENOMEM;
}

static void platform_dma_free(void *context, uint8_t *data, uint64_t address, uint32_t size)
{
    const struct iwl9000_device *device = context;
    dma_free_coherent(&device->pdev->dev, size, data, address);
}

static const struct iwl9000_bus_ops platform_ops = {
    .read32 = platform_read32, .write32 = platform_write32, .write8 = platform_write8,
    .now_us = platform_now_us, .wait_us = platform_wait_us, .busmaster = platform_busmaster,
    .dma_alloc = platform_dma_alloc, .dma_free = platform_dma_free,
    .trace = platform_trace,
};

/** @brief Capture and acknowledge MSI without entering firmware callbacks.
 * @param context Device retained until its MSI lease is synchronized.
 */
static irqreturn_t platform_interrupt(int irq, void *context)
{
    (void)irq;
    struct iwl9000_device *device = context;
    if (!iwl9000_transport_interrupt(&device->transport)) return IRQ_NONE;
    iwl9000_netdev_notify(device);
    return IRQ_HANDLED;
}

static int platform_power_on(struct iwl9000_device *device)
{
    struct pci_dev *pdev = device->pdev;
    struct kernel_execution_suspend_token token = {0};
    int rc = kernel_execution_suspend_irqrestore(&token);
    if (rc) return rc;
    rc = pci_set_power_state(pdev, PCI_D0);
    if (kernel_execution_resume_irqsave(&token)) __builtin_trap();
    if (rc) return rc;
    int pos = pci_find_capability(pdev, PCI_CAP_ID_EXP);
    if (pos) {
        u16 link;
        if (pci_read_config_word(pdev, pos + PCI_EXP_LNKCTL, &link)) return -EBADMSG;
        device->aspm_l1 = (link & PCI_EXP_LNKCTL_ASPM_L1) != 0;
    }
    return 0;
}

static int platform_map(struct iwl9000_device *device)
{
    struct pci_dev *pdev = device->pdev;
    if (!(pci_resource_flags(pdev, 0) & IORESOURCE_MEM) ||
        pci_resource_len(pdev, 0) < IWL9000_MMIO_BYTES) return -EINVAL;
    int rc = pci_request_region(pdev, 0, "iwlwifi");
    if (rc) return rc;
    device->registers = pci_iomap(pdev, 0, IWL9000_MMIO_BYTES);
    if (!device->registers) {
        pci_release_region(pdev, 0);
        return -ENOMEM;
    }
    return 0;
}

/** @copydoc iwl9000_platform_open */
int iwl9000_platform_open(struct iwl9000_device *device)
{
    if (!device || !device->pdev || !kernel_execution_is_outermost()) return -EINVAL;
    dev_info(&device->pdev->dev,
        "[iwl9000] %02x:%02x.%u probe vendor=%04x device=%04x diagnostics=3\n",
        device->pdev->bus->number, PCI_SLOT(device->pdev->devfn), PCI_FUNC(device->pdev->devfn),
        device->pdev->vendor, device->pdev->device);
    platform_trace(device, "firmware-request", -EINPROGRESS);
    struct mnt_namespace *namespace = vfs_system_namespace();
    if (!namespace) {
        platform_trace(device, "firmware-request", -ENOENT);
        return -ENOENT;
    }
    int rc = kernel_firmware_request(namespace, IWL9000_FIRMWARE_NAME,
                                     IWL9000_FIRMWARE_LIMIT, &device->firmware_file);
    platform_trace(device, "firmware-request", rc);
    if (rc) return rc;
    platform_trace(device, "firmware-parse", -EINPROGRESS);
    rc = iwl9000_firmware_parse(device->firmware_file.data, device->firmware_file.size,
                                 &device->firmware);
    platform_trace(device, "firmware-parse", rc);
    if (rc) return rc;
    dev_info(&device->pdev->dev,
        "[iwl9000] firmware name=%s bytes=%u version=%u.%u.%u init-sections=%u runtime-sections=%u phy-config=%x paging=%u\n",
        IWL9000_FIRMWARE_NAME, (uint32_t)device->firmware_file.size,
        device->firmware.version[0], device->firmware.version[1], device->firmware.version[2],
        device->firmware.images[IWL9000_IMAGE_INIT].count,
        device->firmware.images[IWL9000_IMAGE_RUNTIME].count,
        device->firmware.phy_config, device->firmware.paging_size);
    struct pci_dev *pdev = device->pdev;
    rc = dma_set_mask_and_coherent(&pdev->dev, IWL9000_DMA_MASK);
    if (rc) return rc;
    if (pci_read_config_word(pdev, PCI_COMMAND, &device->original_command) ||
        device->original_command == UINT16_MAX) return -ENODEV;
    device->command_saved = true;
    rc = platform_busmaster(device, false);
    platform_trace(device, "pci-busmaster-disable", rc);
    if (!rc) {
        platform_trace(device, "pci-power", -EINPROGRESS);
        rc = platform_power_on(device);
        platform_trace(device, "pci-power", rc);
    }
    if (!rc) {
        rc = platform_map(device);
        platform_trace(device, "pci-map", rc);
    }
    if (rc) return rc;
    uint16_t command = (device->original_command & ~7u) | PCI_COMMAND_MEMORY | PCI_COMMAND_INTX_DISABLE;
    if (pci_write_config_word(pdev, PCI_COMMAND, command) ||
        pci_read_config_word(pdev, PCI_COMMAND, &command)) return -EIO;
    if (command == UINT16_MAX) return -ENODEV;
    if ((command & (7u | (1u << 10))) != (2u | (1u << 10))) return -EIO;
    platform_write32(device, IWM_CSR_INT_MASK, 0);
    platform_write32(device, IWM_CSR_INT, UINT32_MAX);
    platform_write32(device, IWM_CSR_FH_INT_STATUS, UINT32_MAX);
    (void)platform_read32(device, IWM_CSR_INT_MASK);
    rc = iwl9000_transport_allocate(&device->transport, &platform_ops, device);
    platform_trace(device, "dma-allocate", rc);
    if (!rc) {
        rc = pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_MSI);
        if (rc > 0) {
            int irq = pci_irq_vector(pdev, 0);
            rc = irq < 0 ? irq : request_irq(irq, platform_interrupt, 0, "iwlwifi", device);
            if (rc) pci_free_irq_vectors(pdev);
            else device->irq_handle = irq;
        }
        platform_trace(device, "irq-request", rc);
    }
    if (!rc) rc = iwl9000_radio_initialize(&device->radio, &device->transport, &device->firmware,
                                           device->nvm_scratch, sizeof(device->nvm_scratch), device->aspm_l1);
    if (!rc) {
        /* Station service owns the later interrupt admission. */
        platform_write32(device, IWM_CSR_INT_MASK, 0);
        (void)platform_read32(device, IWM_CSR_INT_MASK);
    }
    return rc;
}

/** @copydoc iwl9000_platform_close */
int iwl9000_platform_close(struct iwl9000_device *device)
{
    if (!device || !device->pdev || !kernel_execution_is_outermost()) return -EINVAL;
    iwl9000_transport_cancel(&device->transport);
    if (device->irq_handle) {
        if (device->registers) {
            platform_write32(device, IWM_CSR_INT_MASK, 0);
            (void)platform_read32(device, IWM_CSR_INT_MASK);
        }
        /* The ISR takes only irq_lock, so the PCI provider can drain it under
         * execution ownership without waiting on this transaction.
         */
        free_irq(device->irq_handle, device);
        pci_free_irq_vectors(device->pdev);
        device->irq_handle = 0;
    }
    int rc = iwl9000_netdev_close(device);
    if (rc) return rc;
    rc = iwl9000_transport_stop(&device->transport);
    if (rc) rc = iwl9000_transport_stop(&device->transport);
    if (device->command_saved) {
        int disabled = platform_busmaster(device, false);
        if (disabled || !pci_wait_for_pending_transaction(device->pdev)) {
            __atomic_store_n(&device->pdev->error_state, pci_channel_io_perm_failure, __ATOMIC_RELEASE);
            rc = -EIO;
        } else if (rc) {
            /* The failed firmware cannot issue further DMA after PCI isolation. */
            device->transport.dma_started = false;
        }
    }
    iwl9000_station_detach(&device->station);
    iwl9000_scan_detach(&device->radio.scan, &device->transport);
    if (!pci_dev_is_disconnected(device->pdev)) {
        int release = iwl9000_transport_release(&device->transport);
        if (!rc) rc = release;
    }
    if (device->registers) {
        pci_iounmap(device->pdev, (void *)device->registers);
        pci_release_region(device->pdev, 0);
        device->registers = NULL;
    }
    if (device->command_saved) {
        pci_write_config_word(device->pdev, PCI_COMMAND, device->original_command & ~PCI_COMMAND_MASTER);
        device->command_saved = false;
    }
    kernel_firmware_release(&device->firmware_file);
    return rc;
}
