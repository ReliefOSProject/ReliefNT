/* SPDX-License-Identifier: Apache-2.0 */
/* Exercise the production controller entry and teardown at the PCI boundary. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../drivers/usb/ehci/controller.c"

static struct pci_device device = {
    .vendor_id=0x8086, .device_id=0x293a,
    .class_code=0x0c, .subclass=3, .prog_if=0x20,
};
static const struct reliefos_driver_module *registered;
static uint8_t aperture[8192] __attribute__((aligned(4096)));
static volatile uint32_t *registers;
static uint64_t bar_base, bar_bytes, bootstrap_bytes;
static uint32_t pci_command, legacy, pm_count;
static unsigned firmware_refs, resource_refs, allocations, dma_allocations;
static unsigned schedules, hosts, resource_queries;
static bool map_failure, dma_failure, stop_stuck, timer_available;
static int teardown_error;
static void *dma_memory;

int driver_module_register(const struct reliefos_driver_module *descriptor,
                           struct module *owner)
{
    assert(!owner && !strcmp(descriptor->name,"ehci"));
    registered = descriptor;
    return 0;
}

uint32_t pci_config_read32(uint8_t bus, uint8_t slot, uint8_t function, uint8_t offset)
{
    assert(!bus && !slot && !function);
    if (offset == 0x10) return (uint32_t)bar_base | (bar_base > UINT32_MAX ? 4u : 0u);
    if (offset == 0x14) return bar_base >> 32;
    assert(offset == 0x40);
    return legacy;
}

uint16_t pci_config_read16(uint8_t bus, uint8_t slot, uint8_t function, uint8_t offset)
{
    assert(!bus && !slot && !function && offset == 4);
    return pci_command;
}

void pci_config_write16(uint8_t bus, uint8_t slot, uint8_t function,
                        uint8_t offset, uint16_t value)
{
    assert(!bus && !slot && !function && offset == 4);
    pci_command = value;
}

void pci_config_write32(uint8_t bus, uint8_t slot, uint8_t function,
                        uint8_t offset, uint32_t value)
{
    assert(!bus && !slot && !function);
    if (offset == 0x40) {
        assert(value & (1u << 24));
        legacy = value & ~(1u << 16);
    } else {
        assert(offset == 0x44 && value == 0xe0000000u);
    }
}

int pci_read_device(uint8_t bus, uint8_t slot, uint8_t function, struct pci_device *out)
{
    assert(!bus && !slot && !function);
    *out = device;
    return 0;
}

static int enumerate(uint32_t index, struct reliefos_driver_pci_device *out)
{
    if (index) return -ENODEV;
    *out = (struct reliefos_driver_pci_device){
        .class_code=0x0c, .subclass=3, .prog_if=0x20,
    };
    return 0;
}

void *pci_map_firmware_bar0(const struct pci_device *pci, uint64_t physical)
{
    assert(pci->device_id == device.device_id && physical == bar_base);
    assert(legacy & (1u << 16));
    ++firmware_refs;
    return aperture + (physical & 4095u);
}

bool pci_device_memory_bar(const struct pci_device *pci, uint8_t bar,
                           uint64_t *address, uint64_t *bytes)
{
    assert(pci->device_id == device.device_id && !bar);
    assert(!(legacy & (1u << 16)) && !(pci_command & 4u));
    assert(registers[EHCI_STATUS/4] & EHCI_HALTED);
    ++resource_queries;
    *address = bar_base;
    *bytes = bar_bytes;
    return true;
}

void *pci_map_device_bar(const struct pci_device *pci, uint8_t bar,
                         uint64_t physical, uint64_t bytes)
{
    assert(pci->device_id == device.device_id && !bar);
    assert(resource_queries && physical == bar_base && bytes == bar_bytes);
    assert(!(pci_command & 4u));
    if (map_failure) return NULL;
    ++resource_refs;
    return aperture + (physical & 4095u);
}

void pci_unmap_mmio(void *pointer, uint64_t bytes)
{
    assert(pointer == aperture + (bar_base & 4095u));
    if (bytes == bootstrap_bytes && firmware_refs) {
        --firmware_refs;
    } else {
        assert(bytes == bar_bytes && resource_refs);
        --resource_refs;
    }
}

bool power_acpi_pm_timer_read(uint32_t *count, uint32_t *mask)
{
    if (!timer_available) return false;
    registers[EHCI_CMD/4] &= ~EHCI_RESET;
    if (registers[EHCI_CMD/4] & EHCI_RUN) registers[EHCI_STATUS/4] &= ~EHCI_HALTED;
    else if (!stop_stuck) registers[EHCI_STATUS/4] |= EHCI_HALTED;
    *mask = 0xffffffu;
    *count = pm_count = (pm_count + 100000u) & *mask;
    return true;
}

void *kernel_malloc(size_t bytes)
{
    void *pointer = calloc(1,bytes);
    if (pointer) ++allocations;
    return pointer;
}

void kernel_free(void *pointer)
{
    assert(pointer && allocations);
    --allocations;
    free(pointer);
}

uint64_t mm_alloc_pages_below(uint32_t pages, uint64_t mask)
{
    assert(mask == UINT32_MAX && !dma_memory);
    assert(resource_queries && resource_refs);
    if (dma_failure) return 0;
    dma_memory = aligned_alloc(4096,(size_t)pages*4096);
    assert(dma_memory);
    ++dma_allocations;
    return 0x100000;
}

void *mm_phys_to_virt(uint64_t physical)
{
    assert(physical == 0x100000);
    return dma_memory;
}

void mm_free_pages(uint64_t physical, uint32_t pages)
{
    assert(physical == 0x100000 && pages && dma_memory && dma_allocations);
    assert(!(pci_command & 4u) && (registers[EHCI_STATUS/4] & EHCI_HALTED));
    free(dma_memory);
    dma_memory = NULL;
    --dma_allocations;
}

void ehci_schedule_init(struct ehci_controller *controller)
{
    assert(controller->mapping_bytes == bar_bytes && controller->dma);
    ++schedules;
}
void ehci_service(void *context) { assert(context); }
void ehci_poll(void *context) { assert(context); }
void ehci_devices_release(struct ehci_controller *controller) { assert(controller->stopped); }

int usb_host_register_service(void (*poll)(void *), void (*service)(void *),
                               void *context, struct module *owner, struct usb_host **out)
{
    assert(poll == ehci_poll && service == ehci_service && context && !owner && !hosts);
    ++hosts;
    *out = (struct usb_host *)context;
    return 0;
}

int usb_host_unregister(struct usb_host *host)
{
    assert(host && hosts);
    --hosts;
    return 0;
}

void console_log(enum console_log_level level, const char *format, ...)
{ (void)level; (void)format; }
static void report_teardown(int error) { teardown_error = error; }
static const struct reliefos_driver_kernel_api api = {
    .pci_enumerate=enumerate, .report_teardown_failure=report_teardown,
};

/** @brief Initialize firmware-owned register state for one resource scenario. */
static void reset(uint64_t physical, uint64_t bytes)
{
    assert(!controllers && !firmware_refs && !resource_refs && !allocations);
    assert(!dma_allocations && !dma_memory && !hosts);
    memset(aperture,0,sizeof(aperture));
    bar_base = physical;
    bar_bytes = bytes;
    bootstrap_bytes = 4096u - (physical & 4095u);
    uint8_t *header = aperture + (physical & 4095u);
    header[0] = 0x20;
    *(uint16_t *)(header+2) = 0x100;
    *(uint32_t *)(header+4) = 15;
    *(uint32_t *)(header+8) = 0x4000;
    registers = (volatile uint32_t *)(header+0x20);
    registers[EHCI_CMD/4] = EHCI_RUN;
    pci_command = 6;
    legacy = (1u << 16) | 1;
    pm_count = resource_queries = schedules = 0;
    map_failure = dma_failure = stop_stuck = false;
    timer_available = true;
    teardown_error = 0;
}

int main(void)
{
    assert(!ehci_register() && registered);
    const uint64_t bases[] = {0xc0000000,0xc0000400,0xc0000800,0xc0000c00,
                             0xc0001000,0x1234000c00ull};
    for (unsigned index=0; index<sizeof(bases)/sizeof(bases[0]); ++index) {
        reset(bases[index],index == 4 ? 4096 : 1024);
        assert(!registered->init(&api));
        assert(schedules == 1 && hosts == 1 && controllers->mapping_bytes == bar_bytes);
        registered->fini();
        assert(!teardown_error);
    }
    puts("PASS EHCI 1KiB aligned/subpage/64-bit and 4KiB BAR startup and exact cleanup");

    reset(0xc0000400,128);
    assert(registered->init(&api) == -EOPNOTSUPP && !schedules && !dma_allocations);
    registered->fini();
    reset(0xc0000400,1024);
    aperture[0x400] = 0x21;
    assert(registered->init(&api) == -EINVAL && !resource_queries);
    registered->fini();
    reset(0xc0000400,1024);
    map_failure = true;
    assert(registered->init(&api) == -ENOMEM && !schedules);
    registered->fini();
    reset(0xc0000400,1024);
    dma_failure = true;
    assert(registered->init(&api) == -ENOMEM && !schedules);
    registered->fini();
    puts("PASS EHCI undersized resource, unaligned capability and allocation failure rollback");

    reset(0xc0000c00,1024);
    assert(!registered->init(&api));
    stop_stuck = true;
    registered->fini();
    assert(teardown_error == -ETIMEDOUT && controllers && resource_refs && dma_memory);
    stop_stuck = false;
    registered->fini();
    reset(0xc0000c00,1024);
    timer_available = false;
    assert(registered->init(&api) == -EOPNOTSUPP && !firmware_refs && !resource_queries);
    registered->fini();
    assert(!controllers && !resource_refs && !allocations && !dma_allocations);
    puts("PASS EHCI failed STOP retains backing until retry and missing timer rejects before MMIO");
    return 0;
}
