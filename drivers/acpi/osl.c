/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/acpi_platform.h>
#include <reliefnt/console.h>
#include <reliefnt/heap.h>
#include <reliefnt/kthread.h>
#include <reliefnt/lock.h>
#include <reliefnt/memory_topology.h>
#include <reliefnt/paging.h>
#include <reliefnt/pci.h>
#include <reliefnt/power.h>
#include <reliefnt/time.h>
#include <uacpi/acpi.h>
#include <uacpi/kernel_api.h>
#include "../../arch/x86_64/port.h"
#include "internal.h"

/* AML and deferred callbacks are serialized by the BSP power thread. The SCI
 * can signal a semaphore or enqueue work while that thread is asleep. */
struct acpi_semaphore {
    uint32_t units;
    struct kthread *waiter;
};

struct acpi_work {
    struct acpi_work *next;
    uacpi_work_handler function;
    uacpi_handle context;
};
static struct acpi_work *work_head, **work_tail = &work_head;
static struct acpi_rsdp rsdp;
static struct {
    uacpi_interrupt_handler function;
    uacpi_handle context;
    uacpi_u32 irq;
} sci;

uacpi_status uacpi_kernel_get_rsdp(uacpi_phys_addr *address)
{
    *address = power_acpi_rsdp_address();
    return *address && power_acpi_copy_rsdp(&rsdp, sizeof(rsdp)) ? UACPI_STATUS_OK :
                                                                 UACPI_STATUS_NOT_FOUND;
}

static bool acpi_reserved_range(uint64_t base, uint64_t length)
{
    for (uint32_t i = 0; i < power_acpi_resource_count(); ++i) {
        uint64_t address, bytes;
        if (power_acpi_resource(i, &address, &bytes) &&
            base >= address && base - address <= bytes && length <= bytes - (base - address))
            return true;
    }
    const struct mm_topology *topology = mm_bootstrap_topology();
    if (!topology)
        return false;
    const uint64_t end = base + length;
    for (size_t i = 0; i < topology->range_count && base < end; ++i) {
        const struct mm_topology_range *range = &topology->ranges[i];
        if (base >= range->end)
            continue;
        if (base < range->start ||
            (range->flags & (MM_TOPOLOGY_RESERVED | MM_TOPOLOGY_BOOTSTRAP)) != MM_TOPOLOGY_RESERVED)
            return false;
        base = range->end;
    }
    return base >= end;
}

void *uacpi_kernel_map(uacpi_phys_addr address, uacpi_size length)
{
    /* uACPI asks for the extended descriptor even for ACPI 1.0. The boot
     * loader may have copied only the first 20 bytes of that descriptor. */
    if (address && address == power_acpi_rsdp_address() && length == sizeof(rsdp))
        return &rsdp;
    if (!address || !length || length > 16u * 1024u * 1024u ||
        !paging_phys_addressable(address, length))
        return UACPI_MAP_FAILED;
    if (paging_kernel_direct_map_range(address, length)) {
        if (!acpi_reserved_range(address, length))
            return UACPI_MAP_FAILED;
        return paging_kernel_direct_map(address);
    }
    const uint64_t offset = address & 4095u;
    uint64_t mapped = (length + offset + 4095u) & ~4095ull;
    uint8_t *memory = paging_ioremap_uc(address - offset, mapped);
    return memory ? memory + offset : UACPI_MAP_FAILED;
}

void uacpi_kernel_unmap(void *address, uacpi_size length)
{
    uintptr_t base = (uintptr_t)address;
    if (address == &rsdp ||
        base - RELIEFNT_KERNEL_DIRECT_MAP_BASE < RELIEFNT_KERNEL_DIRECT_MAP_SIZE)
        return;
    uint64_t offset = base & 4095u;
    (void)paging_iounmap((void *)(base - offset), (length + offset + 4095u) & ~4095ull);
}

void uacpi_kernel_log(uacpi_log_level level, const uacpi_char *message)
{
    if (level == UACPI_LOG_ERROR)
        console_error("[acpi] %s", message);
    else if (level == UACPI_LOG_WARN)
        console_warn("[acpi] %s", message);
    else
        console_debug("[acpi] %s", message);
}

void *uacpi_kernel_alloc(uacpi_size size)
{
    return kernel_malloc(size);
}

void uacpi_kernel_free(void *address)
{
    if (address)
        kernel_free(address);
}

struct acpi_io_range { uint32_t base, length; };

uacpi_status uacpi_kernel_io_map(uacpi_io_addr base, uacpi_size length, uacpi_handle *out)
{
    if (base > UINT16_MAX || !length || length > 0x10000u - base)
        return UACPI_STATUS_INVALID_ARGUMENT;
    struct acpi_io_range *range = kernel_malloc(sizeof(*range));
    if (!range)
        return UACPI_STATUS_OUT_OF_MEMORY;
    *range = (struct acpi_io_range){base, length};
    *out = range;
    return UACPI_STATUS_OK;
}

void uacpi_kernel_io_unmap(uacpi_handle handle)
{
    uacpi_kernel_free(handle);
}

#define ACPI_IO_ACCESS(bits, suffix) \
uacpi_status uacpi_kernel_io_read##bits(uacpi_handle handle, uacpi_size offset, \
                                       uacpi_u##bits *value) \
{ \
    const struct acpi_io_range *range = handle; \
    if (offset >= range->length || sizeof(*value) > range->length - offset) \
        return UACPI_STATUS_INVALID_ARGUMENT; \
    *value = x86_64_in##suffix(range->base + offset); \
    return UACPI_STATUS_OK; \
} \
uacpi_status uacpi_kernel_io_write##bits(uacpi_handle handle, uacpi_size offset, \
                                        uacpi_u##bits value) \
{ \
    const struct acpi_io_range *range = handle; \
    if (offset >= range->length || sizeof(value) > range->length - offset) \
        return UACPI_STATUS_INVALID_ARGUMENT; \
    x86_64_out##suffix(value, range->base + offset); \
    return UACPI_STATUS_OK; \
}
ACPI_IO_ACCESS(8, b)
ACPI_IO_ACCESS(16, w)
ACPI_IO_ACCESS(32, l)

uacpi_status uacpi_kernel_pci_device_open(uacpi_pci_address address, uacpi_handle *out)
{
    if (address.segment || address.device > 31 || address.function > 7)
        return UACPI_STATUS_INVALID_ARGUMENT;
    if (pci_read_device(address.bus, address.device, address.function, NULL))
        return UACPI_STATUS_NOT_FOUND;
    uacpi_pci_address *identity = kernel_malloc(sizeof(*identity));
    if (!identity)
        return UACPI_STATUS_OUT_OF_MEMORY;
    *identity = address;
    *out = identity;
    return UACPI_STATUS_OK;
}

void uacpi_kernel_pci_device_close(uacpi_handle handle)
{
    uacpi_kernel_free(handle);
}

uacpi_status uacpi_kernel_pci_read8(uacpi_handle handle, uacpi_size offset, uacpi_u8 *value)
{
    const uacpi_pci_address *pci = handle;
    if (offset > UINT8_MAX)
        return UACPI_STATUS_INVALID_ARGUMENT;
    uint32_t dword = pci_config_read32(pci->bus, pci->device, pci->function, offset & ~3u);
    *value = dword >> ((offset & 3u) * 8);
    return UACPI_STATUS_OK;
}

#define ACPI_PCI_ACCESS(bits) \
uacpi_status uacpi_kernel_pci_read##bits(uacpi_handle handle, uacpi_size offset, \
                                        uacpi_u##bits *value) \
{ \
    const uacpi_pci_address *pci = handle; \
    if (offset > UINT8_MAX || (offset & (sizeof(*value) - 1))) \
        return UACPI_STATUS_INVALID_ARGUMENT; \
    *value = pci_config_read##bits(pci->bus, pci->device, pci->function, offset); \
    return UACPI_STATUS_OK; \
}
ACPI_PCI_ACCESS(16)
ACPI_PCI_ACCESS(32)

#define ACPI_PCI_WRITE(bits) \
uacpi_status uacpi_kernel_pci_write##bits(uacpi_handle handle, uacpi_size offset, \
                                         uacpi_u##bits value) \
{ \
    const uacpi_pci_address *pci = handle; \
    if (offset > UINT8_MAX || (offset & (sizeof(value) - 1))) \
        return UACPI_STATUS_INVALID_ARGUMENT; \
    pci_config_write##bits(pci->bus, pci->device, pci->function, offset, value); \
    return UACPI_STATUS_OK; \
}
ACPI_PCI_WRITE(8)
ACPI_PCI_WRITE(16)
ACPI_PCI_WRITE(32)

uacpi_u64 uacpi_kernel_get_nanoseconds_since_boot(void)
{
    static uint64_t last;
    uint64_t now = time_uptime_us() * 1000u;
    if (now > last)
        last = now;
    return last;
}

void acpi_delay_us(uint32_t usec)
{
    uint32_t start, mask, counter, unused;
    if (!usec)
        return;
    if (power_acpi_pm_timer_read(&start, &mask)) {
        uint32_t needed = ((uint64_t)usec * ACPI_PM_TIMER_HZ + 999999u) / 1000000u;
        for (uint32_t spin = 0; spin < usec * 4096u; ++spin) {
            if (!power_acpi_pm_timer_read(&counter, &unused) ||
                ((counter - start) & mask) >= needed)
                break;
            __asm__ volatile("pause");
        }
        return;
    }
    const uint64_t begin = time_work_counter_us();
    for (uint32_t spin = 0; spin < usec * 4096u; ++spin) {
        if (time_work_counter_us() - begin >= usec)
            break;
        __asm__ volatile("pause");
    }
}

void uacpi_kernel_stall(uacpi_u8 usec)
{
    acpi_delay_us(usec);
}

static uint64_t deadline_ms(uint64_t msec)
{
    return time_ticks() + msec / 10u + (msec % 10u != 0) + 1;
}

void uacpi_kernel_sleep(uacpi_u64 msec)
{
    if (!msec)
        return;
    uint64_t deadline = deadline_ms(msec);
    while (time_ticks() < deadline)
        if (kthread_sleep_until(deadline))
            break;
}

uacpi_handle uacpi_kernel_create_semaphore(uacpi_u32 units)
{
    struct acpi_semaphore *sem = kernel_malloc(sizeof(*sem));
    if (sem)
        *sem = (struct acpi_semaphore){.units = units};
    return sem;
}

void uacpi_kernel_free_semaphore(uacpi_handle handle)
{
    uacpi_kernel_free(handle);
}

uacpi_thread_id uacpi_kernel_get_thread_id(void)
{
    return (uacpi_thread_id)kthread_current();
}

uacpi_status uacpi_kernel_wait_for_semaphore(uacpi_handle handle, uacpi_u16 timeout)
{
    struct acpi_semaphore *sem = handle;
    const uint64_t deadline = timeout == UINT16_MAX ? UINT64_MAX : deadline_ms(timeout);
    uint64_t flags = kernel_irq_save();
    while (!sem->units) {
        if (!timeout || time_ticks() >= deadline) {
            kernel_irq_restore(flags);
            return UACPI_STATUS_TIMEOUT;
        }
        sem->waiter = kthread_current();
        kernel_irq_restore(flags);
        int rc = kthread_sleep_until(deadline);
        flags = kernel_irq_save();
        sem->waiter = NULL;
        if (rc) {
            kernel_irq_restore(flags);
            return UACPI_STATUS_INTERNAL_ERROR;
        }
    }
    --sem->units;
    kernel_irq_restore(flags);
    return UACPI_STATUS_OK;
}

void uacpi_kernel_signal_semaphore(uacpi_handle handle)
{
    struct acpi_semaphore *sem = handle;
    uint64_t flags = kernel_irq_save();
    if (sem->units != UINT32_MAX)
        ++sem->units;
    if (sem->waiter)
        kthread_wake(sem->waiter);
    kernel_irq_restore(flags);
}

uacpi_interrupt_state uacpi_kernel_disable_interrupts(void)
{
    return kernel_irq_save();
}

void uacpi_kernel_restore_interrupts(uacpi_interrupt_state flags)
{
    kernel_irq_restore(flags);
}

uacpi_handle uacpi_kernel_create_spinlock(void)
{
    struct kernel_spinlock *lock = kernel_malloc(sizeof(*lock));
    if (lock)
        kernel_spin_init(lock);
    return lock;
}

void uacpi_kernel_free_spinlock(uacpi_handle handle)
{
    uacpi_kernel_free(handle);
}

uacpi_cpu_flags uacpi_kernel_lock_spinlock(uacpi_handle handle)
{
    uint64_t flags;
    kernel_spin_lock_irqsave(handle, &flags);
    return flags;
}

void uacpi_kernel_unlock_spinlock(uacpi_handle handle, uacpi_cpu_flags flags)
{
    kernel_spin_unlock_irqrestore(handle, flags);
}

static void sci_interrupt(void *unused)
{
    (void)unused;
    power_notify_wake();
    sci.function(sci.context);
}

uacpi_status uacpi_kernel_install_interrupt_handler(uacpi_u32 irq, uacpi_interrupt_handler handler,
                                                   uacpi_handle context, uacpi_handle *out)
{
    if (sci.function)
        return UACPI_STATUS_ALREADY_EXISTS;
    sci.irq = irq;
    sci.function = handler;
    sci.context = context;
    if (!irq_acpi_install(irq, sci_interrupt, NULL)) {
        sci.function = NULL;
        return UACPI_STATUS_NOT_FOUND;
    }
    *out = &sci;
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_uninstall_interrupt_handler(uacpi_interrupt_handler handler,
                                                     uacpi_handle handle)
{
    if (handle != &sci || sci.function != handler)
        return UACPI_STATUS_INVALID_ARGUMENT;
    irq_acpi_remove(sci.irq);
    sci.function = NULL;
    sci.context = NULL;
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_handle_firmware_request(uacpi_firmware_request *request)
{
    if (request->type != UACPI_FIRMWARE_REQUEST_TYPE_FATAL)
        return UACPI_STATUS_OK;
    console_warn("[acpi] firmware reported Fatal type=%u code=%u\n",
                 request->fatal.type, request->fatal.code);
    return UACPI_STATUS_INTERNAL_ERROR;
}

uacpi_handle uacpi_kernel_create_work_item(void)
{
    return kernel_malloc(sizeof(struct acpi_work));
}

void uacpi_kernel_free_work_item(uacpi_handle handle)
{
    uacpi_kernel_free(handle);
}

void uacpi_kernel_schedule_work(uacpi_work_type type, uacpi_handle handle,
                                uacpi_work_handler function, uacpi_handle context)
{
    (void)type;
    struct acpi_work *work = handle;
    uint64_t flags = kernel_irq_save();
    *work = (struct acpi_work){.function = function, .context = context};
    *work_tail = work;
    work_tail = &work->next;
    kernel_irq_restore(flags);
    acpi_power_wake();
}

static bool run_one_work(void)
{
    uint64_t flags = kernel_irq_save();
    struct acpi_work *work = work_head;
    if (!work) {
        kernel_irq_restore(flags);
        return false;
    }
    uacpi_work_handler function = work->function;
    uacpi_handle context = work->context;
    work_head = work->next;
    if (!work_head)
        work_tail = &work_head;
    kernel_irq_restore(flags);
    function(context);
    return true;
}

void acpi_run_deferred(void)
{
    for (unsigned i = 0; i < 32; ++i)
        if (!run_one_work())
            return;
    acpi_power_wake();
}

uacpi_status uacpi_kernel_wait_for_work_completion(void)
{
    /* SCI is bound to the current CPU, so any ISR has returned before this
     * thread runs. A callback may queue more work during the drain. */
    while (run_one_work()) {}
    return UACPI_STATUS_OK;
}
