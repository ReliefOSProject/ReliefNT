/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../drivers/net/iwl9000/platform.h"
#include "../../drivers/net/iwl9000/protocol.h"
#include <linux/errno.h>
#include <reliefnt/kthread.h>
#include <reliefnt/pci.h>
#include <reliefnt/time.h>
#include <reliefnt/net_device.h>
#include <reliefnt/workqueue.h>

/** @brief PCI/platform fixture with independent firmware/transport test doubles. */
static struct {
    struct iwl9000_device device;
    uint32_t config[64], registers[IWL9000_MMIO_BYTES / 4];
    uint8_t *dma;
    uint64_t clock;
    unsigned files, maps, irqs, allocations, initializations, waits, stops;
    int request_error, parse_error, irq_error, radio_error, stop_error;
    int suspend_error, sleep_error;
    int station_error, work_error, register_error, destroy_error, service_error, restart_error;
    unsigned services, restarts, notifications, enqueues, delayed, destroys;
    const struct reliefnt_netdev_ops *netdev;
    const struct reliefnt_wlan_ops *wlan;
    struct kernel_work work;
    void (*handler)(void *);
    bool owned, namespace_missing, bar_rejected, map_failed, allocation_failed;
    bool alias_failed, refuse_disable, refuse_decode, refuse_d0, threaded;
    bool owner_live;
    uint8_t key_version;
    char logs[32768];
    size_t log_size;
} fixture;

/** @brief Validate every fixture PCI transaction's exact function.
 * @param bus Bus. @param slot Slot. @param function Function.
 */
static void check_pci(uint8_t bus, uint8_t slot, uint8_t function)
{
    assert(bus == 0 && slot == 20 && function == 3);
}

/** @brief Read a fake PCI word. @param bus Bus. @param slot Slot.
 * @param function Function. @param offset Even byte offset. @return Word.
 */
static uint16_t read16(uint8_t bus, uint8_t slot, uint8_t function, uint8_t offset)
{
    check_pci(bus, slot, function);
    assert(!(offset & 1u));
    return fixture.config[offset / 4] >> ((offset & 2u) * 8);
}

/** @brief Apply PCI command and PMCSR writes, retaining W1C wake events.
 * @param bus Bus. @param slot Slot. @param function Function.
 * @param offset Even byte offset. @param value Requested bits.
 */
static void write16(uint8_t bus, uint8_t slot, uint8_t function, uint8_t offset, uint16_t value)
{
    check_pci(bus, slot, function);
    assert(!(offset & 1u));
    if (offset == 4) {
        if (fixture.refuse_disable) value |= 4u;
        if (fixture.refuse_decode) value &= ~2u;
    } else if (offset == 0x44) {
        uint16_t old = read16(bus, slot, function, offset);
        assert(!(value & (1u << 15)));
        value |= old & (1u << 15);
        if (fixture.refuse_d0) value |= old & 3u;
    }
    unsigned shift = (offset & 2u) * 8;
    uint32_t mask = UINT32_C(0xffff) << shift;
    fixture.config[offset / 4] = (fixture.config[offset / 4] & ~mask) | (uint32_t)value << shift;
}

/** @brief Read a fake PCI dword. @param bus Bus. @param slot Slot.
 * @param function Function. @param offset Aligned offset. @return Dword.
 */
static uint32_t read32(uint8_t bus, uint8_t slot, uint8_t function, uint8_t offset)
{
    check_pci(bus, slot, function);
    assert(!(offset & 3u));
    return fixture.config[offset / 4];
}

/** @copydoc pci_device_bar_contains */
bool pci_device_bar_contains(const struct pci_device *device, uint8_t bar,
                              uint64_t physical, uint64_t bytes)
{
    check_pci(device->bus, device->slot, device->function);
    assert(device->vendor_id == 0x8086 && device->device_id == 0xa370 && bar == 0);
    uint64_t expected = fixture.config[4] & ~15u;
    if ((fixture.config[4] & 6u) == 4) expected |= (uint64_t)fixture.config[5] << 32;
    assert(physical == expected && bytes == IWL9000_MMIO_BYTES);
    return !fixture.bar_rejected;
}

/** @brief Lease the fake MMIO aperture. @param physical BAR base.
 * @param bytes Exact extent. @return Mapping or injected failure.
 */
static void *map_mmio(uint64_t physical, uint64_t bytes)
{
    (void)physical;
    assert(fixture.owned && !fixture.maps && bytes == IWL9000_MMIO_BYTES);
    assert(!(fixture.config[1] & 4u));
    if (fixture.map_failed) return NULL;
    ++fixture.maps;
    return fixture.registers;
}

/** @brief Retire the aperture after transport STOP and IRQ drain.
 * @param pointer Exact mapping. @param bytes Original extent.
 */
static void unmap_mmio(void *pointer, uint64_t bytes)
{
    assert(fixture.owned && fixture.maps == 1 && !fixture.irqs && !fixture.dma);
    assert(pointer == fixture.registers && bytes == IWL9000_MMIO_BYTES);
    --fixture.maps;
}

/** @brief Lease one fixture DMA run. @param pages Page count.
 * @param mask Inclusive address limit. @return Fake bus address or zero.
 */
static uint64_t alloc_dma(uint32_t pages, uint64_t mask)
{
    assert(fixture.owned && !fixture.dma && pages == 1 && mask == IWL9000_DMA_MASK);
    if (fixture.allocation_failed) return 0;
    fixture.dma = aligned_alloc(IWL9000_PAGE_SIZE, IWL9000_PAGE_SIZE);
    assert(fixture.dma);
    ++fixture.allocations;
    return 0x100000;
}

/** @brief Release the original DMA lease. @param address Bus base. @param pages Count. */
static void free_dma(uint64_t address, uint32_t pages)
{
    assert(fixture.owned && !fixture.irqs && fixture.dma && address == 0x100000 && pages == 1);
    free(fixture.dma);
    fixture.dma = NULL;
    --fixture.allocations;
}

/** @brief Resolve the allocated bus address. @param address Bus base.
 * @return CPU alias or injected resolution failure.
 */
static void *physical_alias(uint64_t address)
{
    assert(address == 0x100000 && fixture.dma);
    return fixture.alias_failed ? NULL : fixture.dma;
}

/** @brief Lease a fake MSI handler after DMA allocation.
 * @param pci Exact function. @param handler Real platform callback.
 * @param context Retained device. @param out Receives handle. @return Error or zero.
 */
static int request_irq(const struct reliefos_driver_pci_device *pci,
                         void (*handler)(void *), void *context, uint32_t *out)
{
    assert(pci == &fixture.device.pci && handler && context == &fixture.device);
    assert(fixture.owned && fixture.allocations && !fixture.irqs);
    if (fixture.irq_error) return fixture.irq_error;
    *out = 101;
    fixture.handler = handler;
    ++fixture.irqs;
    return 0;
}

/** @brief Drain the fake IRQ while all callback memory is retained. @param handle Lease. */
static void free_irq(uint32_t handle)
{
    assert(fixture.owned && fixture.irqs == 1 && handle == 101 && fixture.maps && fixture.dma);
    assert(!fixture.registers[IWM_CSR_INT_MASK / 4]);
    --fixture.irqs;
}

/** @copydoc kernel_execution_is_outermost */
bool kernel_execution_is_outermost(void)
{
    return fixture.owned;
}

/** @copydoc kernel_execution_suspend_irqrestore */
int kernel_execution_suspend_irqrestore(struct kernel_execution_suspend_token *token)
{
    assert(fixture.owned && !token->active);
    if (fixture.suspend_error) return fixture.suspend_error;
    fixture.owned = false;
    token->active = 1;
    ++fixture.waits;
    return 0;
}

/** @copydoc kernel_execution_resume_irqsave */
int kernel_execution_resume_irqsave(struct kernel_execution_suspend_token *token)
{
    assert(!fixture.owned && token->active);
    fixture.owned = true;
    token->active = 0;
    return 0;
}

/** @copydoc time_uptime_us */
uint64_t time_uptime_us(void)
{
    fixture.clock += 10;
    return fixture.clock;
}

/** @copydoc time_ticks */
uint64_t time_ticks(void)
{
    return fixture.clock / 10000;
}

/** @copydoc kthread_current */
struct kthread *kthread_current(void)
{
    assert(!fixture.owned);
    return fixture.threaded ? (struct kthread *)&fixture : NULL;
}

/** @copydoc kthread_sleep_until */
int kthread_sleep_until(uint64_t deadline)
{
    assert(!fixture.owned && fixture.threaded && deadline > time_ticks());
    fixture.clock = deadline * 10000;
    return fixture.sleep_error;
}

/** @brief Emulate boot-time sleep with execution ownership suspended. @param milliseconds Delay. */
static void sleep_ms(uint64_t milliseconds)
{
    assert(!fixture.owned && !fixture.threaded);
    fixture.clock += milliseconds * 1000;
}

/** @brief Return an opaque initial namespace or injected absence. @return Namespace. */
struct vfs_namespace *vfs_system_namespace(void)
{
    return fixture.namespace_missing ? NULL : (struct vfs_namespace *)&fixture;
}

/** @copydoc kernel_firmware_request */
int kernel_firmware_request(struct vfs_namespace *namespace, const char *name,
                              size_t maximum, struct kernel_firmware *out)
{
    assert(fixture.owned && namespace == (struct vfs_namespace *)&fixture && !fixture.files);
    assert(!strcmp(name, IWL9000_FIRMWARE_NAME) && maximum == IWL9000_FIRMWARE_LIMIT);
    if (fixture.request_error) return fixture.request_error;
    uint8_t *bytes = malloc(16);
    assert(bytes);
    *out = (struct kernel_firmware){bytes, 16, 16};
    ++fixture.files;
    return 0;
}

/** @copydoc kernel_firmware_release */
void kernel_firmware_release(struct kernel_firmware *file)
{
    if (!file->data) return;
    assert(fixture.owned && fixture.files == 1 && !fixture.maps && !fixture.dma && !fixture.irqs);
    free((void *)file->data);
    *file = (struct kernel_firmware){0};
    --fixture.files;
}

/** @copydoc iwl9000_firmware_parse */
int iwl9000_firmware_parse(const void *data, size_t size, struct iwl9000_firmware *out)
{
    assert(data == fixture.device.firmware_file.data && size == 16 && out == &fixture.device.firmware);
    return fixture.parse_error;
}

/** @copydoc iwl9000_transport_allocate */
int iwl9000_transport_allocate(struct iwl9000_transport *transport,
                                 const struct iwl9000_bus_ops *ops, void *context)
{
    assert(fixture.maps && (fixture.config[1] & 0x407u) == 0x402u);
    transport->ops = ops;
    transport->context = context;
    transport->state = IWL9000_TRANSPORT_ALLOCATED;
    int rc = ops->dma_alloc(context, IWL9000_PAGE_SIZE, IWL9000_DMA_MASK,
                              &transport->upload.data, &transport->upload.address);
    if (rc) {
        *transport = (struct iwl9000_transport){0};
        return rc;
    }
    transport->upload.size = IWL9000_PAGE_SIZE;
    return 0;
}

/** @copydoc iwl9000_radio_initialize */
int iwl9000_radio_initialize(struct iwl9000_radio *radio,
                               struct iwl9000_transport *transport,
                               const struct iwl9000_firmware *firmware,
                               void *scratch, uint32_t capacity, bool aspm_l1)
{
    assert(radio == &fixture.device.radio && firmware == &fixture.device.firmware);
    assert(scratch == fixture.device.nvm_scratch && capacity == IWL9000_NVM_SECTION_MAX);
    assert(fixture.irqs && fixture.owned && aspm_l1);
    ++fixture.initializations;
    int rc = transport->ops->wait_us(transport->context, 20);
    if (!rc) rc = transport->ops->wait_us(transport->context, 2000);
    if (rc) return rc;
    rc = transport->ops->busmaster(transport->context, true);
    if (rc) return rc;
    transport->dma_started = true;
    transport->ops->write32(transport->context, 0x100, 0x12345678);
    assert(transport->ops->read32(transport->context, 0x100) == 0x12345678);
    transport->ops->write8(transport->context, 0x101, 0xa5);
    assert(transport->ops->read32(transport->context, 0x100) == 0x1234a578);
    assert(transport->ops->now_us(transport->context));
    return fixture.radio_error;
}

/** @copydoc kernel_spin_init */
void kernel_spin_init(struct kernel_spinlock *lock) { lock->state = 0; }
/** @copydoc kernel_spin_lock_irqsave */
void kernel_spin_lock_irqsave(struct kernel_spinlock *lock, uint64_t *flags)
{ assert(!lock->state); lock->state = 1; *flags = 0; }
/** @copydoc kernel_spin_unlock_irqrestore */
void kernel_spin_unlock_irqrestore(struct kernel_spinlock *lock, uint64_t flags)
{ (void)flags; assert(lock->state); lock->state = 0; }

/** @copydoc kernel_work_create */
int kernel_work_create(kernel_work_fn function, void *context, struct module *owner, struct kernel_work **out)
{
    assert(fixture.owned && !owner && context == &fixture.device);
    if (fixture.work_error) return fixture.work_error;
    fixture.work.function = function;
    fixture.work.context = context;
    *out = &fixture.work;
    return 0;
}
/** @copydoc kernel_queue_work */
bool kernel_queue_work(struct kernel_work *work)
{
    assert(work == &fixture.work);
    if (!fixture.owner_live) return false;
    ++fixture.enqueues;
    return true;
}
/** @copydoc kernel_queue_delayed_work */
bool kernel_queue_delayed_work(struct kernel_work *work, uint64_t ticks)
{
    assert(work == &fixture.work && ticks && fixture.owner_live);
    ++fixture.delayed;
    return true;
}
/** @copydoc kernel_work_destroy */
int kernel_work_destroy(struct kernel_work *work)
{
    assert(work == &fixture.work && !fixture.irqs && fixture.owned);
    assert(!fixture.device.worker_live && fixture.device.station.closing);
    if (fixture.destroy_error) return fixture.destroy_error;
    ++fixture.destroys;
    return 0;
}
/** @copydoc driver_register_wlan_netdev */
int driver_register_wlan_netdev(const struct reliefnt_netdev_ops *data,
                                 const struct reliefnt_wlan_ops *wlan, void *context, uint32_t *out)
{
    assert(context == &fixture.device && data->version == RELIEFNT_NETDEV_OPS_VERSION);
    assert(data->struct_size == sizeof(*data) && fixture.device.work);
    if (fixture.register_error) return fixture.register_error;
    fixture.netdev = data;
    fixture.wlan = wlan;
    *out = 27;
    return 0;
}
/** @copydoc netdev_rx_notify */
void netdev_rx_notify(uint32_t index) { assert(index == 27); ++fixture.notifications; }

/** @copydoc iwl9000_station_initialize */
int iwl9000_station_initialize(struct iwl9000_station *station, struct iwl9000_radio *radio,
                                 struct iwl9000_transport *transport, const struct iwl9000_firmware *firmware)
{
    assert(station == &fixture.device.station && radio == &fixture.device.radio);
    assert(transport == &fixture.device.transport && firmware == &fixture.device.firmware);
    if (fixture.station_error) return fixture.station_error;
    station->attached = true;
    return 0;
}
/** @copydoc iwl9000_station_service */
int iwl9000_station_service(struct iwl9000_station *station)
{
    assert(station == &fixture.device.station && fixture.owned && fixture.owner_live);
    ++fixture.services;
    return fixture.service_error;
}
/** @copydoc iwl9000_station_restart */
int iwl9000_station_restart(struct iwl9000_station *station, void *scratch, uint32_t capacity, bool aspm)
{
    assert(station == &fixture.device.station && scratch == fixture.device.nvm_scratch);
    assert(capacity == IWL9000_NVM_SECTION_MAX && aspm && fixture.files && fixture.maps && fixture.dma);
    ++fixture.restarts;
    return fixture.restart_error;
}
/** @copydoc iwl9000_station_ready */
bool iwl9000_station_ready(struct iwl9000_station *station)
{ return station->association && !station->closing; }
/** @copydoc iwl9000_station_send */
int iwl9000_station_send(struct iwl9000_station *station, const void *frame, uint32_t size)
{ assert(station == &fixture.device.station && frame && size == 64); return 0; }
/** @copydoc iwl9000_station_receive */
int iwl9000_station_receive(struct iwl9000_station *station, void *frame, uint32_t capacity, uint32_t *out)
{ assert(station == &fixture.device.station && frame && capacity == 64); *out = 0; return 0; }
/** @copydoc iwl9000_station_submit */
int iwl9000_station_submit(struct iwl9000_station *station, const struct net_wlan_request *request)
{ assert(station == &fixture.device.station && request->token == 9); return 0; }
/** @copydoc iwl9000_station_key */
int iwl9000_station_key(struct iwl9000_station *station, const struct net_wlan_key_request *request)
{ assert(station == &fixture.device.station && request->token == 10); return 0; }
/** @copydoc iwl9000_station_auth */
int iwl9000_station_auth(struct iwl9000_station *station, const struct net_wlan_auth_request *request)
{ assert(station == &fixture.device.station && request->token == 11); return 0; }
/** @copydoc iwl9000_station_poll */
int iwl9000_station_poll(struct iwl9000_station *station, struct net_wlan_event *out)
{ assert(station == &fixture.device.station && out); return 0; }
/** @copydoc iwl9000_station_poll_info */
int iwl9000_station_poll_info(struct iwl9000_station *station, struct net_wlan_event *out,
                               struct net_wlan_ies *ies)
{ assert(ies); ies->length = 0; return iwl9000_station_poll(station, out); }
/** @copydoc iwl9000_station_cancel */
void iwl9000_station_cancel(struct iwl9000_station *station) { station->closing = true; }
/** @copydoc iwl9000_station_detach */
void iwl9000_station_detach(struct iwl9000_station *station)
{ assert(!fixture.irqs && !fixture.device.work); station->attached = false; }
/** @copydoc iwl9000_scan_detach */
void iwl9000_scan_detach(struct iwl9000_scan *scan, struct iwl9000_transport *transport)
{ (void)scan; (void)transport; assert(!fixture.irqs && !fixture.device.work); }

/** @brief Accept fixed driver diagnostics without expanding firmware/request data.
 * @param level Console level. @param format Literal format string.
 */
static void console_log(uint32_t level, const char *format, ...)
{
    (void)level;
    assert(format && strstr(format, "[iwl9000]"));
    va_list arguments;
    va_start(arguments, format);
    size_t available = sizeof(fixture.logs) - fixture.log_size;
    int count = vsnprintf(fixture.logs + fixture.log_size, available, format, arguments);
    va_end(arguments);
    assert(count >= 0 && (size_t)count < available);
    fixture.log_size += (size_t)count;
}

/** @copydoc iwl9000_transport_interrupt */
bool iwl9000_transport_interrupt(struct iwl9000_transport *transport)
{
    assert(transport == &fixture.device.transport);
    return true;
}

/** @copydoc iwl9000_transport_cancel */
void iwl9000_transport_cancel(struct iwl9000_transport *transport)
{
    transport->cancelled = true;
}

/** @copydoc iwl9000_transport_stop */
int iwl9000_transport_stop(struct iwl9000_transport *transport)
{
    assert(!fixture.irqs);
    if (!transport->ops) return 0;
    ++fixture.stops;
    if (fixture.stop_error) return fixture.stop_error;
    int rc = transport->ops->busmaster(transport->context, false);
    if (rc) return rc;
    transport->dma_started = false;
    return 0;
}

/** @copydoc iwl9000_transport_release */
int iwl9000_transport_release(struct iwl9000_transport *transport)
{
    assert(!fixture.irqs && !transport->dma_started);
    if (transport->upload.data)
        transport->ops->dma_free(transport->context, transport->upload.data,
                                   transport->upload.address, transport->upload.size);
    *transport = (struct iwl9000_transport){0};
    return 0;
}

static const struct reliefos_driver_kernel_api api = {
    .pci_read16 = read16, .pci_read32 = read32, .pci_write16 = write16,
    .map_mmio = map_mmio, .unmap_mmio = unmap_mmio, .alloc_dma = alloc_dma,
    .free_dma = free_dma, .phys_to_virt = physical_alias, .request_pci_irq = request_irq,
    .free_pci_irq = free_irq, .sleep_ms = sleep_ms,
    .console_log = console_log,
};

/** @brief Reset a completely retired fixture to a valid D0 AC 9462 PCI function. */
static void reset(void)
{
    assert(!fixture.files && !fixture.maps && !fixture.irqs && !fixture.allocations);
    memset(&fixture, 0, sizeof(fixture));
    fixture.owned = true;
    fixture.key_version = 2;
    fixture.device.api = &api;
    fixture.device.pci = (struct reliefos_driver_pci_device){
        .bus = 0, .slot = 20, .function = 3, .vendor_id = 0x8086, .device_id = 0xa370,
        .class_code = 2, .subclass = 0x80,
    };
    fixture.config[1] = 0x100000u | 7u;
    fixture.config[4] = 0x80000004u;
    fixture.config[5] = 1;
    fixture.config[0x34 / 4] = 0x40;
    fixture.config[0x40 / 4] = 0x5001;
    fixture.config[0x44 / 4] = 1u << 15;
    fixture.config[0x50 / 4] = 0x10;
    fixture.config[0x60 / 4] = 2;
}

/** @brief Close twice and assert every independently owned lease was retired. */
static void retired(void)
{
    assert(!iwl9000_platform_close(&fixture.device));
    assert(!iwl9000_platform_close(&fixture.device));
    assert(!fixture.files && !fixture.maps && !fixture.irqs && !fixture.allocations);
    assert(!fixture.device.registers && !fixture.device.firmware_file.data);
    assert(!fixture.device.transport.ops && !fixture.device.command_saved);
}

/** @brief Exercise successful boot waits, wake preservation and retryable STOP. */
static void lifecycle(void)
{
    for (unsigned threaded = 0; threaded < 2; ++threaded) {
        reset();
        fixture.threaded = threaded;
        fixture.config[0x44 / 4] |= 3;
        assert(!iwl9000_platform_open(&fixture.device));
        assert(fixture.initializations == 1 && fixture.waits == 3 && fixture.owned);
        assert(fixture.files == 1 && fixture.maps == 1 && fixture.irqs == 1 && fixture.allocations == 1);
        assert((fixture.config[0x44 / 4] & 0x8003u) == 0x8000u);
        fixture.stop_error = -ETIMEDOUT;
        assert(iwl9000_platform_close(&fixture.device) == -ETIMEDOUT);
        assert(!fixture.irqs && fixture.files && fixture.maps && fixture.allocations);
        assert(fixture.device.transport.dma_started && fixture.device.command_saved);
        assert(iwl9000_platform_close(&fixture.device) == -ETIMEDOUT);
        fixture.stop_error = 0;
        retired();
        assert((fixture.config[1] & 0xffffu) == 3);
    }
}

/** @brief Check staged failures, allocation unwind and invalid capability chains. */
static void failures(void)
{
    reset();
    fixture.owned = false;
    assert(iwl9000_platform_open(&fixture.device) == -EINVAL);
    fixture.owned = true;
    retired();
    reset(); fixture.namespace_missing = true;
    assert(iwl9000_platform_open(&fixture.device) == -ENOENT); retired();
    reset(); fixture.request_error = -EFBIG;
    assert(iwl9000_platform_open(&fixture.device) == -EFBIG); retired();
    reset(); fixture.parse_error = -ENOEXEC;
    assert(iwl9000_platform_open(&fixture.device) == -ENOEXEC); retired();
    reset(); fixture.config[1] = UINT32_MAX;
    assert(iwl9000_platform_open(&fixture.device) == -ENODEV); retired();
    reset(); fixture.refuse_disable = true;
    assert(iwl9000_platform_open(&fixture.device) == -EIO);
    fixture.refuse_disable = false; retired();
    reset(); fixture.refuse_decode = true;
    assert(iwl9000_platform_open(&fixture.device) == -EIO);
    assert(!fixture.initializations && !fixture.allocations); retired();
    const uint8_t bad_offsets[] = {0x3c, 0x41, 0xff};
    for (unsigned i = 0; i < sizeof(bad_offsets); ++i) {
        reset(); fixture.config[0x34 / 4] = bad_offsets[i];
        assert(iwl9000_platform_open(&fixture.device) == -EBADMSG); retired();
    }
    reset(); fixture.config[0x40 / 4] = 0x4001;
    assert(iwl9000_platform_open(&fixture.device) == -EBADMSG); retired();
    reset(); fixture.config[0x34 / 4] = 0xfc; fixture.config[0xfc / 4] = 1;
    assert(iwl9000_platform_open(&fixture.device) == -EBADMSG); retired();
    reset(); fixture.config[0x34 / 4] = 0xf0; fixture.config[0xf0 / 4] = 0x10;
    assert(iwl9000_platform_open(&fixture.device) == -EBADMSG); retired();
    reset(); fixture.config[0x44 / 4] = 3; fixture.refuse_d0 = true;
    assert(iwl9000_platform_open(&fixture.device) == -EIO); retired();
    const uint32_t bad_bars[] = {0, UINT32_MAX, 0x80000001, 0x80000002, 0x80000006, 0x80000010};
    for (unsigned i = 0; i < sizeof(bad_bars) / sizeof(bad_bars[0]); ++i) {
        reset(); fixture.config[4] = bad_bars[i];
        assert(iwl9000_platform_open(&fixture.device) == -EINVAL); retired();
    }
    reset(); fixture.bar_rejected = true;
    assert(iwl9000_platform_open(&fixture.device) == -EINVAL); retired();
    reset(); fixture.map_failed = true;
    assert(iwl9000_platform_open(&fixture.device) == -ENOMEM); retired();
    reset(); fixture.allocation_failed = true;
    assert(iwl9000_platform_open(&fixture.device) == -ENOMEM); retired();
    reset(); fixture.alias_failed = true;
    assert(iwl9000_platform_open(&fixture.device) == -ERANGE); retired();
    reset(); fixture.irq_error = -ENOSPC;
    assert(iwl9000_platform_open(&fixture.device) == -ENOSPC); retired();
    reset(); fixture.radio_error = -EIO;
    assert(iwl9000_platform_open(&fixture.device) == -EIO); retired();
    reset(); fixture.suspend_error = -EDEADLK;
    assert(iwl9000_platform_open(&fixture.device) == -EDEADLK); retired();
    reset(); fixture.threaded = true; fixture.sleep_error = -EINTR;
    assert(iwl9000_platform_open(&fixture.device) == -EINTR); retired();
}

/** @brief Exercise actual provider callbacks, owner admission and bounded reset work. */
static void provider(void)
{
    for (unsigned variant = 0; variant < 7; ++variant) {
        reset();
        assert(!iwl9000_platform_open(&fixture.device));
        fixture.device.radio.nvm.channels[0] = (struct iwl9000_nvm_channel){1, 2412, 0, true};
        memcpy(fixture.device.radio.nvm.mac, "\x02\x01\x02\x03\x04\x05", 6);
        if (variant == 1) fixture.station_error = -EIO;
        if (variant == 2) fixture.work_error = -ENOMEM;
        if (variant == 3) fixture.register_error = -EOVERFLOW;
        int rc = iwl9000_netdev_open(&fixture.device, NULL);
        if (variant > 0 && variant < 4) {
            assert(rc == (variant == 1 ? -EIO : variant == 2 ? -ENOMEM : -EOVERFLOW));
            retired();
            continue;
        }
        assert(!rc && fixture.device.ifindex == 27 && !fixture.services);
        struct net_wlan_capabilities capabilities;
        assert(!fixture.wlan->capabilities(&fixture.device, &capabilities));
        assert(capabilities.count == 1 && capabilities.connect_timeout_ms == 30000);
        assert(capabilities.security == NET_WLAN_SECURITY_WPA2_PSK);
        assert(!fixture.enqueues && !fixture.services);
        fixture.owner_live = true;
        assert(!fixture.netdev->is_ready(&fixture.device));
        assert(fixture.enqueues == 1 && !fixture.services);
        assert(!memcmp(fixture.netdev->mac(&fixture.device), "\x02\x01\x02\x03\x04\x05", 6));
        /* Immutable provider identity survives runtime NVM replacement. */
        memset(fixture.device.radio.nvm.mac, 0, 6);
        memset(fixture.device.radio.nvm.channels, 0, sizeof(fixture.device.radio.nvm.channels));
        struct e1000_info info;
        fixture.netdev->get_info(&fixture.device, &info);
        assert(info.vendor_id == 0x8086 && info.device_id == 0xa370 && info.mac[0] == 2);
        assert(!fixture.wlan->capabilities(&fixture.device, &capabilities) && capabilities.count == 1);
        uint8_t frame[64] = {0};
        uint32_t size;
        assert(!fixture.netdev->send(&fixture.device, frame, sizeof(frame)));
        assert(!fixture.netdev->poll(&fixture.device, frame, sizeof(frame), &size));
        const struct net_wlan_request request = {.token = 9};
        struct net_wlan_event event;
        assert(!fixture.wlan->submit(&fixture.device, &request));
        const struct net_wlan_key_request key = {.token = 10};
        unsigned before_key = fixture.enqueues;
        assert(fixture.wlan->key && !fixture.wlan->key(&fixture.device, &key));
        assert(fixture.enqueues == before_key + 1);
        const struct net_wlan_auth_request auth = {.token = 11};
        assert(fixture.wlan->auth && !fixture.wlan->auth(&fixture.device, &auth));
        assert(fixture.enqueues == before_key + 2);
        assert(!fixture.wlan->poll(&fixture.device, &event));
        unsigned enqueues = fixture.enqueues;
        fixture.owned = false;
        fixture.handler(&fixture.device);
        assert(fixture.enqueues == enqueues + 1 && !fixture.services);
        fixture.owned = true;
        if (variant >= 4) fixture.service_error = -EIO;
        fixture.work.function(&fixture.work, fixture.work.context);
        assert(fixture.services == 1 && fixture.delayed == 1);
        if (variant >= 4) {
            fixture.restart_error = variant == 5 ? -ETIMEDOUT : 0;
            for (unsigned attempt = 0; attempt < 3; ++attempt) {
                fixture.clock += 1000000;
                fixture.work.function(&fixture.work, fixture.work.context);
                if (!fixture.restart_error) break;
            }
            assert(fixture.restarts == (variant == 5 ? 3u : 1u));
            if (variant == 5) {
                fixture.clock += 1000000;
                fixture.work.function(&fixture.work, fixture.work.context);
                assert(fixture.restarts == 3);
                /* Ordinary polling cannot renew an exhausted reset budget. */
                assert(!fixture.netdev->is_ready(&fixture.device));
                fixture.work.function(&fixture.work, fixture.work.context);
                assert(fixture.restarts == 3);
                /* Explicit administrative enable grants one more bounded cycle. */
                fixture.wlan->enable(&fixture.device);
                fixture.wlan->enable(&fixture.device);
                assert(fixture.device.recovery_requested && fixture.restarts == 3);
                for (unsigned attempt = 0; attempt < 3; ++attempt) {
                    fixture.clock += 1000000;
                    fixture.work.function(&fixture.work, fixture.work.context);
                }
                assert(fixture.restarts == 6 && fixture.device.recovery_attempts == 3);
                fixture.restart_error = 0;
                fixture.wlan->enable(&fixture.device);
                fixture.work.function(&fixture.work, fixture.work.context);
                assert(fixture.restarts == 7 && !fixture.device.recovering &&
                       !fixture.device.recovery_requested && !fixture.device.recovery_attempts);
            } else assert(!fixture.device.recovering);
        }
        if (variant == 6) {
            fixture.destroy_error = -EBUSY;
            assert(iwl9000_platform_close(&fixture.device) == -EBUSY);
            assert(!fixture.irqs && fixture.device.work && fixture.dma && fixture.maps && fixture.files);
            fixture.destroy_error = 0;
        }
        retired();
        assert(fixture.destroys == 1);
    }
}

/** @copydoc iwl9000_firmware_key_version */
uint8_t iwl9000_firmware_key_version(const struct iwl9000_firmware *firmware)
{
    assert(firmware == &fixture.device.firmware);
    return fixture.key_version;
}

/** @brief Advertise WPA2/PMF only with compatible firmware flags and key layouts. */
static void key_capabilities(void)
{
    for (unsigned variant = 0; variant < 4; ++variant) {
        reset();
        assert(!iwl9000_platform_open(&fixture.device));
        fixture.device.radio.nvm.channels[0] = (struct iwl9000_nvm_channel){1, 2412, 0, true};
        fixture.key_version = variant & 1u;
        if (variant & 2u) fixture.device.firmware.flags |= IWM_UCODE_TLV_FLAGS_MFP;
        assert(!iwl9000_netdev_open(&fixture.device, NULL));
        struct net_wlan_capabilities capabilities;
        assert(!fixture.wlan->capabilities(&fixture.device, &capabilities));
        unsigned expected = variant & 1u ? NET_WLAN_SECURITY_WPA2_PSK : 0;
        if (variant == 3) expected |= NET_WLAN_SECURITY_PMF | NET_WLAN_SECURITY_SAE;
        assert(capabilities.security == expected);
        static const uint16_t rates[2][NET_WLAN_RATE_MAX] = {
            {10, 20, 55, 110, 60, 90, 120, 180, 240, 360, 480, 540},
            {60, 90, 120, 180, 240, 360, 480, 540},
        };
        assert(!memcmp(capabilities.bitrates, rates, sizeof(rates)));
        retired();
    }
}

/** @brief Check production boot, timeout and NVM metadata retained before teardown. */
static void diagnostics(void)
{
    reset();
    assert(!iwl9000_platform_open(&fixture.device));
    assert(strstr(fixture.logs, "diagnostics=3"));
    assert(strstr(fixture.logs, "stage=firmware-request"));
    assert(strstr(fixture.logs, "stage=firmware-parse"));
    assert(strstr(fixture.logs, "stage=pci-power"));
    assert(strstr(fixture.logs, "stage=dma-allocate"));
    assert(strstr(fixture.logs, "stage=irq-request"));
    struct iwl9000_transport *transport = &fixture.device.transport;
    assert(transport->ops->trace);
    transport->ops->trace(transport->context, "firmware-upload", -ETIMEDOUT);
    assert(strstr(fixture.logs, "stage=firmware-upload result=-110"));
    fixture.device.radio.scan.request_version = 8;
    fixture.device.radio.scan.extended_tail = true;
    fixture.device.radio.scan.done = true;
    fixture.device.radio.scan.count = 3;
    transport->ops->trace(transport->context, "scan-complete", 0);
    assert(strstr(fixture.logs, "stage=scan-complete result=0"));
    assert(strstr(fixture.logs,
        "scan request-version=8 channel-format=2 active=0 aborting=0 done=1 results=3 dropped=0 error=0"));
    fixture.device.radio.scan.error = -ETIMEDOUT;
    transport->ops->trace(transport->context, "scan-timeout", -ETIMEDOUT);
    assert(strstr(fixture.logs, "stage=scan-timeout result=-110"));
    assert(strstr(fixture.logs, "results=3 dropped=0 error=-110"));
    transport->boot_trace.cpu = 1;
    transport->boot_trace.offset = 16;
    transport->boot_trace.length = 0x18000;
    transport->boot_trace.completed = 1;
    transport->boot_trace.timeout = true;
    transport->boot_trace.gp = 5;
    iwl9000_platform_diagnose(&fixture.device, -ETIMEDOUT);
    assert(strstr(fixture.logs, "upload cpu=1 section=0 offset=16 bytes=98304 completed=1"));
    assert(strstr(fixture.logs, "boot-timeout csr=0 fh=0 gp=5 reset=0"));
    memset(&transport->boot_trace, 0, sizeof(transport->boot_trace));
    transport->ops->trace(transport->context, "nvm-read", -EINPROGRESS);
    assert(strstr(fixture.logs, "stage=nvm-read result=-115"));
    fixture.device.radio.phase = IWL9000_RADIO_NVM;
    transport->fatal_error = -EBADMSG;
    transport->nvm_trace.section = 1;
    transport->nvm_trace.offset = 2048;
    transport->nvm_trace.response_valid = true;
    transport->nvm_trace.response_size = 9;
    transport->nvm_trace.response_type = 1;
    transport->nvm_trace.response_offset = 2048;
    transport->nvm_trace.response_length = 1;
    transport->last_rx.valid = true;
    transport->last_rx.opcode = IWM_NVM_ACCESS_CMD;
    transport->last_rx.size = 9;
    iwl9000_platform_diagnose(&fixture.device, -EBADMSG);
    assert(strstr(fixture.logs, "phase=2 error=-74"));
    assert(strstr(fixture.logs, "nvm-read section=1 offset=2048 bytes=9"));
    assert(strstr(fixture.logs, "nvm-reply type=1 offset=2048 length=1 status=0"));
    assert(strstr(fixture.logs, "last-rx cmd=88"));
    transport->station_trace.valid = true;
    transport->station_trace.opcode = IWM_ADD_STA;
    transport->station_trace.group = IWM_LONG_GROUP;
    transport->station_trace.version = 10;
    transport->station_trace.station_version = 10;
    transport->station_trace.queue = 7;
    transport->station_trace.sta_id = 0;
    transport->station_trace.station_type = 3;
    transport->station_trace.mac_id_n_color = 0x00000100;
    transport->station_trace.tfd_queue_msk = 0x00000080;
    transport->station_trace.raw_status = 2;
    transport->station_trace.status_mask = IWM_ADD_STA_STATUS_MASK;
    transport->station_trace.expected_status = IWM_ADD_STA_SUCCESS;
    fixture.device.station.context.phy_version = 2;
    fixture.device.station.context.channel_version = 2;
    iwl9000_platform_diagnose(&fixture.device, -EIO);
    assert(strstr(fixture.logs, "context phy=2 channel-format=2"));
    assert(strstr(fixture.logs, "station-cmd opcode=18 group=01 version=10 station-version=10"));
    assert(strstr(fixture.logs, "sta-id=0 type=3 mac-id-color=00000100 tfd-queue-msk=00000080"));
    assert(strstr(fixture.logs, "raw-status=00000002 status-mask=000000ff expected=00000001"));
    struct iwl9000_context *context = &fixture.device.station.context;
    context->time_event_action = IWM_FW_CTXT_ACTION_ADD;
    context->time_event_response_received = true;
    context->time_event_response.unique_id = 42;
    context->time_event_response.id_and_color = 0x100;
    context->time_event_notification_received = true;
    context->time_event_notification.unique_id = 42;
    context->time_event_notification.id_and_color = 0x100;
    context->time_event_notification.action = IWM_TE_V2_NOTIF_HOST_EVENT_START;
    context->time_event_notification.status = 1;
    context->time_event_started = true;
    transport->ops->trace(transport->context, "time-event-response", 0);
    assert(strstr(fixture.logs, "time-event response action=1 status=00000000 type=0 uid=0000002a mac-id-color=00000100"));
    assert(strstr(fixture.logs, "time-event notification action=1 status=1 uid=0000002a mac-id-color=00000100"));
    context->time_event_notification.status = 0;
    context->time_event_started = false;
    context->time_event_error = -EBUSY;
    transport->ops->trace(transport->context, "time-event-notification", -EBUSY);
    assert(strstr(fixture.logs, "active=0 started=0 ended=0 error=-16"));
    iwl9000_platform_diagnose(&fixture.device, -EIO);
    retired();
    reset();
    fixture.request_error = -ENOENT;
    assert(iwl9000_platform_open(&fixture.device) == -ENOENT);
    assert(strstr(fixture.logs, "stage=firmware-request result=-2"));
    assert(!strstr(fixture.logs, "stage=firmware-parse"));
    retired();
}

/** @brief Run deterministic platform/ownership failure regressions. @return Zero on success. */
int main(void)
{
    lifecycle();
    failures();
    provider();
    key_capabilities();
    diagnostics();
    puts("iwl9000 PCI platform admission and teardown tests passed");
    return 0;
}
