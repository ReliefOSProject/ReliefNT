/* SPDX-License-Identifier: Apache-2.0 */
#include <asm/processor.h>
#include <reliefnt/console.h>
#include <linux/semaphore.h>
#include <linux/suspend.h>
#include <linux/delay.h>
#include <linux/ktime.h>
#include <linux/jiffies.h>
#include <linux/irqflags.h>
#include <asm/pci_x86.h>
#include <linux/workqueue.h>
#include <linux/mutex.h>
#include <linux/hardirq.h>
#include <reliefnt/sched.h>
#include <reliefnt/memory_topology.h>
#include <reliefnt/paging.h>
#include <linux/pci.h>
#include <linux/acpi.h>
#include <acpi/uacpi.h>
#include <linux/slab.h>
#include <asm/io_apic.h>
#include <asm/acpi.h>
#include <reliefnt/time.h>
#include <uacpi/kernel_api.h>
#include <linux/io.h>
#include "internal.h"

struct acpi_work {
    struct work_struct work;
    uacpi_work_handler function;
    uacpi_handle context;
};
static struct workqueue_struct *kacpid_wq, *kacpi_notify_wq;
static atomic_t acpi_active_work = ATOMIC_INIT(0);
static LIST_HEAD(acpi_irqs);
static DEFINE_MUTEX(acpi_irq_lock);
static struct acpi_rsdp rsdp;
struct acpi_irq {
    struct list_head node;
    uacpi_interrupt_handler function;
    uacpi_handle context;
    u32 gsi;
    int irq;
};

uacpi_status uacpi_kernel_get_rsdp(uacpi_phys_addr *address)
{
    *address = acpi_os_get_root_pointer();
    return *address && x86_acpi_copy_rsdp(&rsdp, sizeof(rsdp)) ? UACPI_STATUS_OK :
                                                                 UACPI_STATUS_NOT_FOUND;
}

static bool acpi_reserved_range(uint64_t base, uint64_t length)
{
    for (uint32_t i = 0; i < x86_acpi_reservation_count(); ++i) {
        uint64_t address, bytes;
        if (x86_acpi_reservation(i, &address, &bytes) &&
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
    if (address && address == acpi_os_get_root_pointer() && length == sizeof(rsdp))
        return &rsdp;
    if (!address || !length || length > 16u * 1024u * 1024u ||
        !paging_phys_addressable(address, length))
        return UACPI_MAP_FAILED;
    if (paging_kernel_direct_map_range(address, length)) {
        if (!acpi_reserved_range(address, length))
            return UACPI_MAP_FAILED;
        return paging_kernel_direct_map(address);
    }
    void *memory = ioremap(address, length);
    return memory ? memory : UACPI_MAP_FAILED;
}

void uacpi_kernel_unmap(void *address, uacpi_size length)
{
    uintptr_t base = (uintptr_t)address;
    if (address == &rsdp ||
        base - RELIEFNT_KERNEL_DIRECT_MAP_BASE < RELIEFNT_KERNEL_DIRECT_MAP_SIZE)
        return;
    (void)length;
    iounmap(address);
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
    return kmalloc(size, GFP_KERNEL);
}

void uacpi_kernel_free(void *address)
{
    if (address)
        kfree(address);
}

struct acpi_io_range { uint32_t base, length; };

uacpi_status uacpi_kernel_io_map(uacpi_io_addr base, uacpi_size length, uacpi_handle *out)
{
    if (base > UINT16_MAX || !length || length > 0x10000u - base)
        return UACPI_STATUS_INVALID_ARGUMENT;
    struct acpi_io_range *range = kmalloc(sizeof(*range), GFP_KERNEL);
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
    *value = in##suffix(range->base + offset); \
    return UACPI_STATUS_OK; \
} \
uacpi_status uacpi_kernel_io_write##bits(uacpi_handle handle, uacpi_size offset, \
                                        uacpi_u##bits value) \
{ \
    const struct acpi_io_range *range = handle; \
    if (offset >= range->length || sizeof(value) > range->length - offset) \
        return UACPI_STATUS_INVALID_ARGUMENT; \
    out##suffix(value, range->base + offset); \
    return UACPI_STATUS_OK; \
}
ACPI_IO_ACCESS(8, b)
ACPI_IO_ACCESS(16, w)
ACPI_IO_ACCESS(32, l)

uacpi_status uacpi_kernel_pci_device_open(uacpi_pci_address address, uacpi_handle *out)
{
    if (address.device > 31 || address.function > 7) return UACPI_STATUS_INVALID_ARGUMENT;
    uacpi_pci_address *id = kmalloc(sizeof(*id), GFP_KERNEL);
    if (!id) return UACPI_STATUS_OUT_OF_MEMORY;
    *id = address;
    *out = id;
    return UACPI_STATUS_OK;
}

void uacpi_kernel_pci_device_close(uacpi_handle handle)
{
    kfree(handle);
}

#define ACPI_PCI_ACCESS(bits) \
uacpi_status uacpi_kernel_pci_read##bits(uacpi_handle handle, uacpi_size offset, \
                                        uacpi_u##bits *value) \
{ \
    const uacpi_pci_address *id = handle; \
    u32 data = 0; \
    if (!id || offset > PCI_CFG_SPACE_EXP_SIZE - sizeof(*value) || \
        raw_pci_read(id->segment, id->bus, PCI_DEVFN(id->device, id->function), \
                     offset, sizeof(*value), &data)) return UACPI_STATUS_INVALID_ARGUMENT; \
    *value = data; \
    return UACPI_STATUS_OK; \
} \
uacpi_status uacpi_kernel_pci_write##bits(uacpi_handle handle, uacpi_size offset, \
                                         uacpi_u##bits value) \
{ \
    const uacpi_pci_address *id = handle; \
    if (!id || offset > PCI_CFG_SPACE_EXP_SIZE - sizeof(value) || \
        raw_pci_write(id->segment, id->bus, PCI_DEVFN(id->device, id->function), \
                      offset, sizeof(value), value)) return UACPI_STATUS_INVALID_ARGUMENT; \
    return UACPI_STATUS_OK; \
}
ACPI_PCI_ACCESS(8)
ACPI_PCI_ACCESS(16)
ACPI_PCI_ACCESS(32)

uacpi_u64 uacpi_kernel_get_nanoseconds_since_boot(void)
{
    return ktime_get_boottime_ns();
}

void uacpi_kernel_stall(uacpi_u8 usec)
{
    udelay(usec);
}

void uacpi_kernel_sleep(uacpi_u64 msec)
{
    while (msec) {
        unsigned int slice = msec > 1000 ? 1000 : msec;
        if (irqs_disabled() || !sched_current_task()) mdelay(slice);
        else msleep(slice);
        msec -= slice;
    }
}

uacpi_handle uacpi_kernel_create_semaphore(uacpi_u32 units)
{
    struct semaphore *sem = kmalloc(sizeof(*sem), GFP_KERNEL);
    if (sem) sema_init(sem, units);
    return sem;
}

void uacpi_kernel_free_semaphore(uacpi_handle handle)
{
    kfree(handle);
}

uacpi_thread_id uacpi_kernel_get_thread_id(void)
{
    static char boot_thread;
    struct task_struct *task = sched_current_task();
    return task ? (uacpi_thread_id)task : &boot_thread;
}

uacpi_status uacpi_kernel_wait_for_semaphore(uacpi_handle handle, uacpi_u16 timeout)
{
    if (!down_trylock(handle)) return UACPI_STATUS_OK;
    if (!timeout || irqs_disabled() || !sched_current_task()) return UACPI_STATUS_TIMEOUT;
    long ticks = timeout == UINT16_MAX ? MAX_SCHEDULE_TIMEOUT : msecs_to_jiffies(timeout);
    return down_timeout(handle, ticks) ? UACPI_STATUS_TIMEOUT : UACPI_STATUS_OK;
}

void uacpi_kernel_signal_semaphore(uacpi_handle handle) { up(handle); }

uacpi_interrupt_state uacpi_kernel_disable_interrupts(void)
{
    unsigned long flags;
    local_irq_save(flags);
    return flags;
}

void uacpi_kernel_restore_interrupts(uacpi_interrupt_state flags) { local_irq_restore(flags); }

uacpi_handle uacpi_kernel_create_spinlock(void)
{
    raw_spinlock_t *lock = kmalloc(sizeof(*lock), GFP_KERNEL);
    if (lock) raw_spin_lock_init(lock);
    return lock;
}

void uacpi_kernel_free_spinlock(uacpi_handle handle) { kfree(handle); }

uacpi_cpu_flags uacpi_kernel_lock_spinlock(uacpi_handle handle)
{
    unsigned long flags;
    raw_spin_lock_irqsave(handle, flags);
    return flags;
}

void uacpi_kernel_unlock_spinlock(uacpi_handle handle, uacpi_cpu_flags flags)
{
    raw_spin_unlock_irqrestore(handle, flags);
}

static irqreturn_t acpi_irq(int irq, void *data)
{
    (void)irq;
    struct acpi_irq *entry = data;
    if (entry->function(entry->context) != UACPI_INTERRUPT_HANDLED) return IRQ_NONE;
    pm_system_wakeup();
    return IRQ_HANDLED;
}

uacpi_status uacpi_kernel_install_interrupt_handler(uacpi_u32 irq, uacpi_interrupt_handler handler,
                                                   uacpi_handle context, uacpi_handle *out)
{
    if (!handler || !out) return UACPI_STATUS_INVALID_ARGUMENT;
    struct acpi_irq *entry = kzalloc(sizeof(*entry), GFP_KERNEL);
    if (!entry) return UACPI_STATUS_OUT_OF_MEMORY;
    entry->function = handler;
    entry->context = context;
    entry->gsi = irq;
    if (irq < 16 && acpi_isa_irq_to_gsi(irq, &entry->gsi)) goto fail;
    int level = 1, low = 1;
    acpi_get_override_irq(entry->gsi, &level, &low);
    entry->irq = acpi_register_gsi(NULL, entry->gsi,
                                  level ? ACPI_LEVEL_SENSITIVE : ACPI_EDGE_SENSITIVE,
                                  low ? ACPI_ACTIVE_LOW : ACPI_ACTIVE_HIGH);
    if (entry->irq < 0) goto fail;
    if (request_irq(entry->irq, acpi_irq, IRQF_SHARED | IRQF_NO_SUSPEND, "acpi", entry)) {
        acpi_unregister_gsi(entry->gsi);
        goto fail;
    }
    mutex_lock(&acpi_irq_lock);
    list_add_tail(&entry->node, &acpi_irqs);
    mutex_unlock(&acpi_irq_lock);
    *out = entry;
    return UACPI_STATUS_OK;
fail:
    kfree(entry);
    return UACPI_STATUS_NOT_FOUND;
}

uacpi_status uacpi_kernel_uninstall_interrupt_handler(uacpi_interrupt_handler handler,
                                                     uacpi_handle handle)
{
    struct acpi_irq *entry = handle;
    if (!entry || entry->function != handler) return UACPI_STATUS_INVALID_ARGUMENT;
    mutex_lock(&acpi_irq_lock);
    list_del(&entry->node);
    free_irq(entry->irq, entry);
    mutex_unlock(&acpi_irq_lock);
    acpi_unregister_gsi(entry->gsi);
    kfree(entry);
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

int acpi_os_initialize(void)
{
    kacpid_wq = alloc_workqueue("kacpid", WQ_MEM_RECLAIM, 1);
    if (!kacpid_wq) return -ENOMEM;
    kacpi_notify_wq = alloc_workqueue("kacpi_notify", WQ_UNBOUND | WQ_MEM_RECLAIM, 0);
    if (!kacpi_notify_wq) {
        destroy_workqueue(kacpid_wq);
        kacpid_wq = NULL;
        return -ENOMEM;
    }
    return 0;
}

static void acpi_os_execute(struct work_struct *item)
{
    struct acpi_work *work = container_of(item, struct acpi_work, work);
    uacpi_work_handler function = work->function;
    uacpi_handle context = work->context;
    /* The callback can requeue or free the work item. */
    function(context);
    atomic_dec(&acpi_active_work);
}

uacpi_handle uacpi_kernel_create_work_item(void)
{
    struct acpi_work *work = kmalloc(sizeof(*work), GFP_KERNEL);
    if (work) INIT_WORK(&work->work, acpi_os_execute);
    return work;
}

void uacpi_kernel_free_work_item(uacpi_handle handle)
{
    kfree(handle);
}

void uacpi_kernel_schedule_work(uacpi_work_type type, uacpi_handle handle,
                                uacpi_work_handler function, uacpi_handle context)
{
    struct acpi_work *work = handle;
    work->function = function;
    work->context = context;
    atomic_inc(&acpi_active_work);
    bool queued = type == UACPI_WORK_GPE_EXECUTION ?
                  queue_work_on(0, kacpid_wq, &work->work) :
                  queue_work(kacpi_notify_wq, &work->work);
    if (!queued) atomic_dec(&acpi_active_work);
}

uacpi_status uacpi_kernel_wait_for_work_completion(void)
{
    struct acpi_irq *entry;
    mutex_lock(&acpi_irq_lock);
    list_for_each_entry(entry, &acpi_irqs, node)
        synchronize_irq(entry->irq);
    mutex_unlock(&acpi_irq_lock);
    /* An event can invoke Notify, and a notification can in turn queue a GPE. */
    while (atomic_read(&acpi_active_work)) {
        flush_workqueue(kacpid_wq);
        flush_workqueue(kacpi_notify_wq);
    }
    return UACPI_STATUS_OK;
}
