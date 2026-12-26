/* SPDX-License-Identifier: Apache-2.0 */
#include "platform.h"
#include "transport_internal.h"
#include <reliefnt/kthread.h>
#include <reliefnt/mount.h>
#include <reliefnt/pci.h>
#include <reliefnt/time.h>

/** @brief Record firmware session-protection replies and notifications without frame data.
 * @param device Retained device with worker-owned context. @param level Log priority.
 */
static void platform_time_event_diagnose(const struct iwl9000_device *device, uint32_t level)
{
    const struct iwl9000_context *context = &device->station.context;
    if (context->time_event_response_received) {
        const struct iwm_time_event_resp *response = &context->time_event_response;
        device->api->console_log(level,
            "[iwl9000] time-event response action=%u status=%08x type=%u uid=%08x mac-id-color=%08x\n",
            context->time_event_action, response->status, response->id,
            response->unique_id, response->id_and_color);
    }
    if (context->time_event_notification_received) {
        const struct iwm_time_event_notif *notification = &context->time_event_notification;
        device->api->console_log(level,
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
    uint32_t level = result && result != -EINPROGRESS ? CONSOLE_LOG_WARN : CONSOLE_LOG_INFO;
    device->api->console_log(level,
        "[iwl9000] %02x:%02x.%u stage=%s result=%d phase=%u state=%u image=%u\n",
        device->pci.bus, device->pci.slot, device->pci.function, stage, result,
        device->radio.phase, transport->state, transport->image_type);
    if (!__builtin_strncmp(stage, "time-event-", 11))
        platform_time_event_diagnose(device, level);
    if (!__builtin_strncmp(stage, "scan-", 5)) {
        const struct iwl9000_scan *scan = &device->radio.scan;
        device->api->console_log(level,
            "[iwl9000] scan request-version=%u channel-format=%u active=%u aborting=%u done=%u results=%u dropped=%u error=%d\n",
            scan->request_version, scan->extended_tail ? 2u : 1u,
            scan->active, scan->aborting, scan->done, scan->count, scan->dropped, scan->error);
    }
    if (device->radio.phase == IWL9000_RADIO_NVM &&
        (!__builtin_strcmp(stage, "nvm-read") || !__builtin_strcmp(stage, "nvm-section")))
        device->api->console_log(level,
            "[iwl9000] nvm section=%u offset=%u bytes=%u reply-valid=%u reply-type=%u reply-offset=%u length=%u status=%u\n",
            transport->nvm_trace.section, transport->nvm_trace.offset,
            transport->nvm_trace.response_size, transport->nvm_trace.response_valid,
            transport->nvm_trace.response_type, transport->nvm_trace.response_offset,
            transport->nvm_trace.response_length, transport->nvm_trace.response_status);
}

/** @copydoc iwl9000_platform_diagnose */
void iwl9000_platform_diagnose(const struct iwl9000_device *device, int error)
{
    const struct reliefos_driver_kernel_api *api = device->api;
    const struct iwl9000_transport *transport = &device->transport;
    api->console_log(CONSOLE_LOG_WARN,
        "[iwl9000] %02x:%02x.%u phase=%u error=%d state=%u image=%u fatal=%d\n",
        device->pci.bus, device->pci.slot, device->pci.function, device->radio.phase,
        error, transport->state, transport->image_type,
        __atomic_load_n(&transport->fatal_error, __ATOMIC_ACQUIRE));
    api->console_log(CONSOLE_LOG_WARN,
        "[iwl9000] transport alive=%u dma=%u commands=%u hw-rev=%x irq-mask=%x pending=%x\n",
        transport->alive_received, transport->dma_started, transport->commands_ready,
        transport->hardware_revision, transport->interrupt_mask,
        __atomic_load_n(&transport->pending_interrupts, __ATOMIC_ACQUIRE));
    api->console_log(CONSOLE_LOG_WARN,
        "[iwl9000] command cmd=%02x group=%02x queue=%u index=%u active=%u done=%u error=%d bytes=%u capacity=%u\n",
        transport->command.opcode, transport->command.group, transport->command_queue,
        transport->command.index, transport->command.active, transport->command.done,
        transport->command.error, transport->command.length, transport->command.capacity);
    api->console_log(CONSOLE_LOG_WARN,
        "[iwl9000] rx next=%u write=%u published=%u\n",
        transport->rx_next, transport->rx_write, transport->rx_published);
    const struct iwl9000_context *context = &device->station.context;
    api->console_log(CONSOLE_LOG_WARN,
        "[iwl9000] context phy=%u channel-format=%u mac=%u station=%u binding=%u quota=%u ready=%u\n",
        context->phy_version, context->channel_version,
        context->mac_version, context->station_version, context->binding_version,
        context->quota_version, context->ready);
    if (!transport->alive_received && transport->boot_trace.cpu)
        api->console_log(CONSOLE_LOG_WARN,
            "[iwl9000] upload cpu=%u section=%u offset=%u bytes=%u completed=%u\n",
            transport->boot_trace.cpu, transport->boot_trace.section, transport->boot_trace.offset,
            transport->boot_trace.length, transport->boot_trace.completed);
    if (transport->boot_trace.timeout)
        api->console_log(CONSOLE_LOG_WARN,
            "[iwl9000] boot-timeout csr=%x fh=%x gp=%x reset=%x\n",
            transport->boot_trace.csr, transport->boot_trace.fh,
            transport->boot_trace.gp, transport->boot_trace.reset);
    if (device->radio.phase == IWL9000_RADIO_NVM) {
        api->console_log(CONSOLE_LOG_WARN,
            "[iwl9000] nvm-read section=%u offset=%u bytes=%u parsing=%u state=%u\n",
            transport->nvm_trace.section, transport->nvm_trace.offset,
            transport->nvm_trace.response_size, transport->nvm_trace.parsing, transport->state);
        if (transport->nvm_trace.response_valid)
            api->console_log(CONSOLE_LOG_WARN,
                "[iwl9000] nvm-reply type=%u offset=%u length=%u status=%u\n",
                transport->nvm_trace.response_type, transport->nvm_trace.response_offset,
                transport->nvm_trace.response_length, transport->nvm_trace.response_status);
        if (transport->nvm_trace.parsing) {
            const uint32_t *sizes = transport->nvm_trace.section_sizes;
            api->console_log(CONSOLE_LOG_WARN,
                "[iwl9000] nvm-sections sw=%u phy=%u reg=%u mac=%u hw=%u\n",
                sizes[IWM_NVM_SECTION_TYPE_SW], sizes[IWM_NVM_SECTION_TYPE_PHY_SKU],
                sizes[IWM_NVM_SECTION_TYPE_REGULATORY], sizes[IWM_NVM_SECTION_TYPE_MAC_OVERRIDE],
                sizes[IWM_NVM_SECTION_TYPE_HW_8000]);
            api->console_log(CONSOLE_LOG_WARN,
                "[iwl9000] nvm-fields version=%x radio=%x sku=%x phy-config=%x addresses=%x\n",
                transport->nvm_trace.version, transport->nvm_trace.radio, transport->nvm_trace.sku,
                transport->nvm_trace.phy_config, transport->nvm_trace.address_count);
        }
    }
    if (device->radio.phase == IWL9000_RADIO_CALIBRATION)
        api->console_log(CONSOLE_LOG_WARN,
            "[iwl9000] calibration sections=%05x init-complete=%u\n",
            device->radio.database.present, device->radio.database.init_complete);
    if (transport->last_rx.valid)
        api->console_log(CONSOLE_LOG_WARN,
            "[iwl9000] last-rx cmd=%02x group=%02x queue=%u index=%u bytes=%u\n",
            transport->last_rx.opcode, transport->last_rx.group,
            transport->last_rx.queue, transport->last_rx.index, transport->last_rx.size);
    if (transport->station_trace.valid)
        api->console_log(CONSOLE_LOG_WARN,
            "[iwl9000] station-cmd opcode=%02x group=%02x version=%u station-version=%u queue=%u "
            "sta-id=%u type=%u mac-id-color=%08x tfd-queue-msk=%08x raw-status=%08x "
            "status-mask=%08x expected=%08x\n",
            transport->station_trace.opcode, transport->station_trace.group,
            transport->station_trace.version, transport->station_trace.station_version,
            transport->station_trace.queue, transport->station_trace.sta_id,
            transport->station_trace.station_type, transport->station_trace.mac_id_n_color,
            transport->station_trace.tfd_queue_msk, transport->station_trace.raw_status,
            transport->station_trace.status_mask, transport->station_trace.expected_status);
    platform_time_event_diagnose(device, CONSOLE_LOG_WARN);
}

/** @brief Read one aligned UC register from the retained device mapping.
 * @param context Device. @param offset Checked transport register offset.
 * @return Ordered raw register value.
 */
static uint32_t platform_read32(void *context, uint32_t offset)
{
    const struct iwl9000_device *device = context;
    uint32_t value = *(const volatile uint32_t *)(device->registers + offset);
    __asm__ volatile("" ::: "memory");
    return value;
}

/** @brief Write one aligned UC register in the retained device mapping.
 * @param context Device. @param offset Checked register offset. @param value Word.
 */
static void platform_write32(void *context, uint32_t offset, uint32_t value)
{
    const struct iwl9000_device *device = context;
    __asm__ volatile("" ::: "memory");
    *(volatile uint32_t *)(device->registers + offset) = value;
    __asm__ volatile("" ::: "memory");
}

/** @brief Write the byte-wide interrupt-coalescing register without adjacent I/O.
 * @param context Device. @param offset Checked byte offset. @param value Byte.
 */
static void platform_write8(void *context, uint32_t offset, uint8_t value)
{
    const struct iwl9000_device *device = context;
    __asm__ volatile("" ::: "memory");
    device->registers[offset] = value;
    __asm__ volatile("" ::: "memory");
}

/** @brief Read a monotonic clock for bounded transport deadlines.
 * @param context Device, unused. @return Boot microseconds.
 */
static uint64_t platform_now_us(void *context)
{
    (void)context;
    return time_uptime_us();
}

/** @brief Suspend depth-one execution ownership while waiting for hardware.
 * @param context Retained device. @param microseconds Bounded requested delay.
 * @return Zero or suspension/thread-wait errno. Short delays spin with IRQs
 * enabled. Longer delays sleep on a retained kernel-thread stack or use the
 * boot timer before threads exist. Resumption consumes the original token.
 */
static int platform_wait_us(void *context, uint32_t microseconds)
{
    struct iwl9000_device *device = context;
    struct kernel_execution_suspend_token token = {0};
    int rc = kernel_execution_suspend_irqrestore(&token);
    if (rc) return rc;
    if (microseconds < 1000) {
        uint64_t start = time_uptime_us();
        while (time_uptime_us() - start < microseconds) __asm__ volatile("pause");
    } else if (kthread_current()) {
        uint64_t ticks = ((uint64_t)microseconds * RELIEFNT_TICK_HZ + 999999u) / 1000000u;
        rc = kthread_sleep_until(time_ticks() + ticks);
    } else {
        device->api->sleep_ms((microseconds + 999u) / 1000u);
    }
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
    const struct reliefos_driver_pci_device *pci = &device->pci;
    uint16_t command = device->api->pci_read16(pci->bus, pci->slot, pci->function, 4);
    if (command == UINT16_MAX) return -ENODEV;
    command = (command & ~4u) | (enable ? 4u : 0);
    device->api->pci_write16(pci->bus, pci->slot, pci->function, 4, command);
    uint16_t actual = device->api->pci_read16(pci->bus, pci->slot, pci->function, 4);
    if (actual == UINT16_MAX) return -ENODEV;
    return !!(actual & 4u) == enable ? 0 : -EIO;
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
    uint32_t pages = (size + IWL9000_PAGE_SIZE - 1) / IWL9000_PAGE_SIZE;
    uint64_t address = device->api->alloc_dma(pages, mask);
    if (!address) return -ENOMEM;
    uint8_t *data = device->api->phys_to_virt(address);
    if (!data) {
        device->api->free_dma(address, pages);
        return -ERANGE;
    }
    *out_data = data;
    *out_address = address;
    return 0;
}

/** @brief Retire exactly the original init-owned DMA run after a confirmed STOP.
 * @param context Device. @param data Original CPU alias, unused.
 * @param address Original bus base. @param size Original byte request.
 */
static void platform_dma_free(void *context, uint8_t *data, uint64_t address, uint32_t size)
{
    (void)data;
    const struct iwl9000_device *device = context;
    device->api->free_dma(address, (size + IWL9000_PAGE_SIZE - 1) / IWL9000_PAGE_SIZE);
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
static void platform_interrupt(void *context)
{
    struct iwl9000_device *device = context;
    if (iwl9000_transport_interrupt(&device->transport)) iwl9000_netdev_notify(device);
}

/** @brief Parse the bounded PCI capability chain and bring the device to D0.
 * @param device Exclusive function with bus mastering disabled.
 * @return Zero or a malformed-capability, wait or refused-D0 errno.
 */
static int platform_power_on(struct iwl9000_device *device)
{
    const struct reliefos_driver_pci_device *pci = &device->pci;
    const struct reliefos_driver_kernel_api *api = device->api;
    if (!(api->pci_read16(pci->bus, pci->slot, pci->function, 6) & (1u << 4))) return 0;
    uint8_t offset = api->pci_read32(pci->bus, pci->slot, pci->function, 0x34) & 0xffu;
    uint64_t visited = 0;
    while (offset) {
        if (offset < 0x40 || offset > 0xfc || (offset & 3u)) return -EBADMSG;
        uint64_t bit = UINT64_C(1) << (offset / 4);
        if (visited & bit) return -EBADMSG;
        visited |= bit;
        uint16_t capability = api->pci_read16(pci->bus, pci->slot, pci->function, offset);
        if ((capability & 0xffu) == 1) {
            if (offset > 0xf8) return -EBADMSG;
            uint16_t power = api->pci_read16(pci->bus, pci->slot, pci->function, offset + 4);
            /* PME status is W1C, so preserve pending wake events by writing zero. */
            api->pci_write16(pci->bus, pci->slot, pci->function, offset + 4,
                              power & ~((1u << 15) | 3u));
            if (power & 3u) {
                int rc = platform_wait_us(device, 10000);
                if (rc) return rc;
            }
            if (api->pci_read16(pci->bus, pci->slot, pci->function, offset + 4) & 3u) return -EIO;
        } else if ((capability & 0xffu) == 0x10) {
            if (offset > 0xec) return -EBADMSG;
            uint16_t link = api->pci_read16(pci->bus, pci->slot, pci->function, offset + 0x10);
            device->aspm_l1 = (link & 2u) != 0;
        }
        offset = capability >> 8;
    }
    return 0;
}

/** @brief Validate BAR0 against its exact PCI function before mapping UC pages.
 * @param device Quiesced device under exclusive init/execution admission.
 * @return Zero, EINVAL for an invalid aperture, or ENOMEM for map failure.
 */
static int platform_map(struct iwl9000_device *device)
{
    const struct reliefos_driver_pci_device *pci = &device->pci;
    uint32_t low = device->api->pci_read32(pci->bus, pci->slot, pci->function, 0x10);
    if (!low || low == UINT32_MAX || (low & 1u) || (low & 6u) == 2 || (low & 6u) == 6)
        return -EINVAL;
    uint64_t base = low & ~15u;
    if ((low & 6u) == 4)
        base |= (uint64_t)device->api->pci_read32(pci->bus, pci->slot, pci->function, 0x14) << 32;
    if (!base || (base & (IWL9000_PAGE_SIZE - 1))) return -EINVAL;
    const struct pci_device identity = {
        .bus = pci->bus, .slot = pci->slot, .function = pci->function,
        .vendor_id = pci->vendor_id, .device_id = pci->device_id,
        .class_code = pci->class_code, .subclass = pci->subclass,
    };
    if (!pci_device_bar_contains(&identity, 0, base, IWL9000_MMIO_BYTES)) return -EINVAL;
    device->registers = device->api->map_mmio(base, IWL9000_MMIO_BYTES);
    return device->registers ? 0 : -ENOMEM;
}

/** @copydoc iwl9000_platform_open */
int iwl9000_platform_open(struct iwl9000_device *device)
{
    if (!device || !device->api || !kernel_execution_is_outermost()) return -EINVAL;
    device->api->console_log(CONSOLE_LOG_INFO,
        "[iwl9000] %02x:%02x.%u probe vendor=%04x device=%04x diagnostics=3\n",
        device->pci.bus, device->pci.slot, device->pci.function,
        device->pci.vendor_id, device->pci.device_id);
    platform_trace(device, "firmware-request", -EINPROGRESS);
    struct vfs_namespace *namespace = vfs_system_namespace();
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
    device->api->console_log(CONSOLE_LOG_INFO,
        "[iwl9000] firmware name=%s bytes=%u version=%u.%u.%u init-sections=%u runtime-sections=%u phy-config=%x paging=%u\n",
        IWL9000_FIRMWARE_NAME, (uint32_t)device->firmware_file.size,
        device->firmware.version[0], device->firmware.version[1], device->firmware.version[2],
        device->firmware.images[IWL9000_IMAGE_INIT].count,
        device->firmware.images[IWL9000_IMAGE_RUNTIME].count,
        device->firmware.phy_config, device->firmware.paging_size);
    const struct reliefos_driver_pci_device *pci = &device->pci;
    device->original_command = device->api->pci_read16(pci->bus, pci->slot, pci->function, 4);
    if (device->original_command == UINT16_MAX) return -ENODEV;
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
    device->api->pci_write16(pci->bus, pci->slot, pci->function, 4,
                              (device->original_command & ~7u) | 2u | (1u << 10));
    uint16_t command = device->api->pci_read16(pci->bus, pci->slot, pci->function, 4);
    if (command == UINT16_MAX) return -ENODEV;
    if ((command & (7u | (1u << 10))) != (2u | (1u << 10))) return -EIO;
    platform_write32(device, IWM_CSR_INT_MASK, 0);
    platform_write32(device, IWM_CSR_INT, UINT32_MAX);
    platform_write32(device, IWM_CSR_FH_INT_STATUS, UINT32_MAX);
    (void)platform_read32(device, IWM_CSR_INT_MASK);
    rc = iwl9000_transport_allocate(&device->transport, &platform_ops, device);
    platform_trace(device, "dma-allocate", rc);
    if (!rc) {
        rc = device->api->request_pci_irq(pci, platform_interrupt, device, &device->irq_handle);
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
    if (!device || !device->api || !kernel_execution_is_outermost()) return -EINVAL;
    iwl9000_transport_cancel(&device->transport);
    if (device->irq_handle) {
        if (device->registers) {
            platform_write32(device, IWM_CSR_INT_MASK, 0);
            (void)platform_read32(device, IWM_CSR_INT_MASK);
        }
        /* The ISR takes only irq_lock, so the PCI provider can drain it under
         * execution ownership without waiting on this transaction.
         */
        device->api->free_pci_irq(device->irq_handle);
        device->irq_handle = 0;
    }
    int rc = iwl9000_netdev_close(device);
    if (rc) return rc;
    rc = iwl9000_transport_stop(&device->transport);
    if (rc) return rc;
    iwl9000_station_detach(&device->station);
    iwl9000_scan_detach(&device->radio.scan, &device->transport);
    rc = iwl9000_transport_release(&device->transport);
    if (rc) return rc;
    if (device->registers) {
        device->api->unmap_mmio((void *)device->registers, IWL9000_MMIO_BYTES);
        device->registers = NULL;
    }
    if (device->command_saved) {
        const struct reliefos_driver_pci_device *pci = &device->pci;
        device->api->pci_write16(pci->bus, pci->slot, pci->function, 4, device->original_command & ~4u);
        device->command_saved = false;
    }
    kernel_firmware_release(&device->firmware_file);
    return 0;
}
