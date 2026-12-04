#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/mman.h>
#include "../../drivers/net/e1000/e1000_main.c"
#define g_e1000 (*devices)
void *kernel_malloc(size_t size) { return calloc(1, size); }
void kernel_free(void *p) { free(p); }

static unsigned allocations, allocation_limit = 1024;
static uint64_t next_physical = 0x100000ULL;
#define TEST_E1000_BAR_PHYS 0xfebc0000ULL
#define TEST_E1000_REGISTER_BYTES 0x5408ULL
static uint64_t fixture_bar = TEST_E1000_BAR_PHYS;
static struct { uint64_t phys; uint32_t pages; void *host; } allocation_map[1024];
static int registration_error;
static int stuck_reset, teardown_error;
static int multi_mode, stuck_second;
static const struct reliefnt_netdev_ops *networks[2];
static void *contexts[2];
static unsigned network_count;
static uint64_t fixture_tick;
static int fail_mmio_map;
static unsigned mmio_map_calls, mmio_maps, mmio_unmaps;
static uint16_t command_bits;
static uint8_t *registers;
static uint16_t command_bits_second;
static uint8_t *registers_second;
static uint64_t ticks(void) { return fixture_tick; }
void kernel_spin_lock_irqsave(struct kernel_spinlock *lock, uint64_t *flags)
{ assert(!lock->state); lock->state = 1; *flags = 0; }
void kernel_spin_unlock_irqrestore(struct kernel_spinlock *lock, uint64_t flags)
{ assert(lock->state == 1 && !flags); lock->state = 0; }
static uint64_t allocate(uint32_t count)
{
    if (allocations == allocation_limit) return 0;
    void *p = mmap(NULL, count * 4096u, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(p != MAP_FAILED);
    uint32_t slot;
    for (slot = 0; slot < 1024; ++slot) if (!allocation_map[slot].phys) break;
    assert(slot < 1024 && next_physical <= UINT64_MAX - (uint64_t)count * 4096U);
    allocation_map[slot].phys = next_physical;
    allocation_map[slot].pages = count;
    allocation_map[slot].host = p;
    next_physical += (uint64_t)count * 4096U;
    ++allocations;
    return allocation_map[slot].phys;
}
static void *physical_alias(uint64_t address)
{
    for (uint32_t slot = 0; slot < 1024; ++slot) {
        uint64_t bytes = (uint64_t)allocation_map[slot].pages * 4096U;
        if (allocation_map[slot].phys && address >= allocation_map[slot].phys &&
            address - allocation_map[slot].phys < bytes)
            return (uint8_t *)allocation_map[slot].host +
                   (address - allocation_map[slot].phys);
    }
    return NULL;
}
static void release(uint64_t p, uint32_t count)
{
    assert(allocations);
    for (uint32_t slot = 0; slot < 1024; ++slot) if (allocation_map[slot].phys == p) {
        assert(allocation_map[slot].pages == count);
        assert(munmap(allocation_map[slot].host, count * 4096u) == 0);
        memset(&allocation_map[slot], 0, sizeof(allocation_map[slot]));
        --allocations;
        return;
    }
    assert(!"unknown or duplicate physical free");
}
static int find(uint16_t vendor, uint16_t device, struct reliefos_driver_pci_device *out)
{
    if (vendor != 0x8086 || device != 0x100f) return -1;
    *out = (struct reliefos_driver_pci_device){.vendor_id = vendor, .device_id = device, .class_code = 2};
    return 0;
}
static int enumerate(uint32_t index, struct reliefos_driver_pci_device *out)
{
    if (index > (unsigned)multi_mode) return -19;
    int rc=find(0x8086, 0x100f, out);
    if (!rc) out->slot=(uint8_t)index;
    return rc;
}
/** @brief Return the configured low or 64-bit fixture BAR configuration word.
 * @param b Bus. @param s Slot. @param f Function. @param offset Config byte offset.
 * @return Selected BAR register value, or zero for other offsets.
 */
static uint32_t read32(uint8_t b, uint8_t s, uint8_t f, uint8_t offset)
{
    (void)b; (void)f;
    uint64_t device_bar=fixture_bar+(s ? 0x100000u : 0);
    if (offset == 0x10) return (uint32_t)device_bar | (device_bar > UINT32_MAX ? 4u : 0);
    return offset == 0x14 ? (uint32_t)(device_bar >> 32) : 0;
}
static uint16_t read16(uint8_t b, uint8_t s, uint8_t f, uint8_t offset)
{ (void)b; (void)f; (void)offset; return s ? command_bits_second : command_bits; }
static void write16(uint8_t b, uint8_t s, uint8_t f, uint8_t offset, uint16_t value)
{ (void)b; (void)f; (void)offset; if (s) command_bits_second=value; else command_bits=value; }
/** @brief Lease the configured fixture BAR through the driver API.
 * @param phys Exact BAR physical address. @param bytes Register aperture bytes.
 * @return Borrowed emulated register alias or NULL on injected failure.
 */
static void *map_mmio(uint64_t phys, uint64_t bytes)
{
    assert(phys == fixture_bar || (multi_mode && phys == fixture_bar+0x100000u));
    assert(bytes == TEST_E1000_REGISTER_BYTES);
    uint16_t command=phys==fixture_bar ? command_bits : command_bits_second;
    assert(!(command & (PCI_COMMAND_IO | PCI_COMMAND_MEMORY |
                             PCI_COMMAND_BUS_MASTER)));
    ++mmio_map_calls;
    if (fail_mmio_map) return NULL;
    ++mmio_maps;
    return phys==fixture_bar ? registers : registers_second;
}
static void unmap_mmio(void *pointer, uint64_t bytes)
{
    assert((pointer == registers || pointer == registers_second) && bytes == TEST_E1000_REGISTER_BYTES);
    uint16_t command=pointer==registers ? command_bits : command_bits_second;
    assert(!(command & PCI_COMMAND_BUS_MASTER));
    assert(mmio_maps > mmio_unmaps);
    ++mmio_unmaps;
}
static void pause_ms(uint64_t ms)
{
    (void)ms;
    if(!stuck_reset) *(uint32_t *)(registers + E1000_REG_CTRL) &= ~(1u << 26);
    if(registers_second && !stuck_reset && !stuck_second)
        *(uint32_t *)(registers_second + E1000_REG_CTRL) &= ~(1u << 26);
}
static void report_teardown(int error) { teardown_error=error; }
static void log_text(const char *text) { (void)text; }
static void log_record(enum console_log_level level, const char *format, ...)
{ (void)level; (void)format; }
int driver_register_netdev(const struct reliefnt_netdev_ops *ops, void *context, uint32_t *id)
{
    assert(ops->is_ready(context));
    if (registration_error) return registration_error;
    if (multi_mode) { assert(network_count<2); networks[network_count]=ops; contexts[network_count++]=context; }
    *id=2; return 0;
}

/** @brief Exercise complete e1000 lifecycle, high BAR and high DMA descriptors.
 * @return Zero after all fixture assertions succeed.
 */
int main(void)
{
    registers = mmap(NULL, 0x20000, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    assert(registers != MAP_FAILED);
    *(uint32_t *)(registers + E1000_REG_STATUS) = 1u << 1;
    *(uint32_t *)(registers + E1000_REG_RAL) = 0x06290c00;
    *(uint32_t *)(registers + E1000_REG_RAH) = E1000_RAH_AV | 0x9729;
    const struct reliefos_driver_kernel_api api = {
        .abi_version = RELIEFOS_DRIVER_ABI_VERSION, .struct_size = sizeof(api),
        .alloc_pages = allocate, .free_pages = release, .console_write = log_text,
        .console_log = log_record, .phys_to_virt = physical_alias,
        .map_mmio = map_mmio, .unmap_mmio = unmap_mmio,
        .pci_find = find, .pci_enumerate = enumerate, .pci_read16 = read16, .pci_write16 = write16,
        .pci_read32 = read32, .sleep_ms = pause_ms,
        .report_teardown_failure = report_teardown,
    };
    struct reliefos_driver_kernel_api old_api = api;
    old_api.abi_version = 1U;
    assert(e1000_driver_init(&old_api) < 0);
    assert(allocations == 0);
    struct reliefos_driver_kernel_api missing_alias_api = api;
    missing_alias_api.phys_to_virt = NULL;
    assert(e1000_driver_init(&missing_alias_api) < 0);
    assert(allocations == 0);
    struct reliefos_driver_kernel_api missing_mmio_api = api;
    missing_mmio_api.map_mmio = NULL;
    assert(e1000_driver_init(&missing_mmio_api) < 0);
    assert(allocations == 0 && mmio_map_calls == 0);
    struct reliefos_driver_kernel_api missing_unmap_api = api;
    missing_unmap_api.unmap_mmio = NULL;
    assert(e1000_driver_init(&missing_unmap_api) < 0);
    assert(allocations == 0 && mmio_map_calls == 0);
    fail_mmio_map = 1;
    command_bits = PCI_COMMAND_IO | PCI_COMMAND_MEMORY | PCI_COMMAND_BUS_MASTER;
    assert(e1000_driver_init(&api) < 0);
    assert(allocations == 0 && mmio_map_calls == 1 && mmio_maps == 0 && mmio_unmaps == 0);
    assert(command_bits == (PCI_COMMAND_IO | PCI_COMMAND_MEMORY | PCI_COMMAND_BUS_MASTER));
    fail_mmio_map = 0;
    allocation_limit = 1;
    assert(e1000_driver_init(&api) < 0);
    assert(allocations == 0 && mmio_maps == mmio_unmaps);
    allocation_limit = 100;
    if (E1000_RX_COUNT > allocation_limit) {
        assert(e1000_driver_init(&api) < 0);
        assert(allocations == 0);
    }
    allocation_limit = 1024;
    registration_error = -16;
    assert(e1000_driver_init(&api) == -16);
    assert(allocations == 0 && !devices && mmio_maps == mmio_unmaps);
    registration_error = 0;
    assert(e1000_driver_init(&api) == 0);
    assert(g_e1000.mmio_base == (uintptr_t)registers);
    assert(g_e1000.mmio_base != TEST_E1000_BAR_PHYS);
    assert(mmio_maps == mmio_unmaps + 1);
    assert(command_bits & PCI_COMMAND_BUS_MASTER);
    assert(*(uint32_t *)(registers + E1000_REG_RDBAL) == (uint32_t)g_e1000.rx_phys);
    assert(g_e1000.rx[0].addr == g_e1000.rx_buf_phys[0]);
    assert(*(uint32_t *)(registers + E1000_REG_CTRL) & (1u << 6));
    assert(!memcmp(g_e1000.mac, "\x00\x0c\x29\x06\x29\x97", 6));
    *(uint32_t *)(registers + E1000_REG_STATUS) = 0;
    struct module_e1000_info info;
    e1000_device_get_info(devices, &info);
    assert(info.present && !info.active && !e1000_device_is_ready(devices));
    *(uint32_t *)(registers + E1000_REG_STATUS) = 1u << 1;
    assert(e1000_device_is_ready(devices));
    unsigned char frame[2048];
    uint32_t length;
    memset(frame,0x5a,sizeof(frame));
    /* The simulated device does not complete DMA until the fixture asks it to. */
    assert(e1000_device_send(devices, frame, 64)==0);
    assert(*(uint32_t *)(registers+E1000_REG_TDT)==1 &&
           g_e1000.tx[0].status==0 && !memcmp(g_e1000.tx_buf[0],frame,64));
    for (unsigned packet=1; packet<E1000_TX_COUNT-1; ++packet)
        assert(e1000_device_send(devices, frame, 64)==0);
    assert(e1000_device_send(devices, frame, 64)<0);
    assert(*(uint32_t *)(registers+E1000_REG_TDT)==E1000_TX_COUNT-1);
    g_e1000.tx[0].status=E1000_TX_STATUS_DD;
    assert(e1000_device_send(devices, frame, 64)==0);
    g_e1000.rx[0].length = 65535;
    g_e1000.rx[0].status = E1000_RX_STATUS_DD | E1000_RX_STATUS_EOP;
    assert(e1000_device_poll(devices, frame, sizeof(frame), &length) == -90 && length == 0);
    /* A full TCP window arrives before the next poll, including ring wrap. */
    for (unsigned burst = 0; burst < 5; ++burst) {
        unsigned previous_tail = *(uint32_t *)(registers + E1000_REG_RDT);
        unsigned queued = 0;
        for (unsigned packet = 0; packet < 64; ++packet) {
            unsigned index = (g_e1000.rx_index + packet) % E1000_RX_COUNT;
            if (g_e1000.rx[index].status & E1000_RX_STATUS_DD) break;
            memset(g_e1000.rx_buf[index], packet, 1460);
            g_e1000.rx[index].length = 1460;
            g_e1000.rx[index].status = E1000_RX_STATUS_DD | E1000_RX_STATUS_EOP;
            ++queued;
        }
        assert(queued == 64);
        for (unsigned packet = 0; packet < queued; ++packet) {
            assert(e1000_device_poll(devices, frame, sizeof(frame), &length) == 1 && length == 1460);
            if (!packet) assert(*(uint32_t *)(registers + E1000_REG_RDT) == previous_tail);
            for (unsigned byte = 0; byte < length; ++byte) assert(frame[byte] == packet);
        }
        assert(e1000_device_poll(devices, frame, sizeof(frame), &length) == 0 && length == 0);
    }
    stuck_reset=1;
    e1000_driver_fini();
    assert(teardown_error==-110 && allocations && mmio_maps==mmio_unmaps+1);
    assert(!(command_bits&PCI_COMMAND_BUS_MASTER));
    stuck_reset=0; teardown_error=0;
    e1000_driver_fini();
    assert(!teardown_error);
    assert(!allocations && !devices && mmio_maps == mmio_unmaps);
    assert(command_bits == (PCI_COMMAND_IO | PCI_COMMAND_MEMORY | PCI_COMMAND_BUS_MASTER));
    fixture_bar = 0xc000000000ULL;
    next_physical = 5ULL << 30;
    assert(!e1000_driver_init(&api));
    assert(*(uint32_t *)(registers + E1000_REG_RDBAH) == (uint32_t)(g_e1000.rx_phys >> 32));
    assert(g_e1000.rx_phys > UINT32_MAX && g_e1000.rx[0].addr > UINT32_MAX);
    e1000_driver_fini();
    assert(!allocations && mmio_maps == mmio_unmaps);
    /* Two identical PCI IDs have separate BARs, rings and RX callbacks. */
    registers_second=mmap(NULL, 0x20000, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(registers_second != MAP_FAILED);
    *(uint32_t *)(registers_second+E1000_REG_STATUS)=1u<<1;
    *(uint32_t *)(registers_second+E1000_REG_RAL)=0x12345602;
    *(uint32_t *)(registers_second+E1000_REG_RAH)=E1000_RAH_AV|0x9876;
    command_bits_second=7; multi_mode=1;
    struct reliefos_driver_kernel_api sampled_api = api;
    sampled_api.ticks = ticks;
    assert(!e1000_driver_init(&sampled_api) && network_count==2 && contexts[0]!=contexts[1]);
    struct e1000_state *first=contexts[0], *second=contexts[1];
    assert(first->pci.slot==0 && second->pci.slot==1 && first->rx_phys!=second->rx_phys);
    *(uint32_t *)(registers_second + E1000_REG_STATUS) = 0;
    assert(networks[1]->is_ready(second));
    ++fixture_tick;
    assert(!networks[1]->is_ready(second) && networks[0]->is_ready(first));
    *(uint32_t *)(registers_second + E1000_REG_STATUS) = E1000_STATUS_LINK;
    assert(!networks[1]->is_ready(second));
    ++fixture_tick;
    assert(networks[1]->is_ready(second));
    first->rx_buf[0][0]=0xa1; first->rx[0].length=1; first->rx[0].status=3;
    second->rx_buf[0][0]=0xb2; second->rx[0].length=1; second->rx[0].status=3;
    assert(networks[1]->poll(contexts[1],frame,sizeof(frame),&length)==1 && frame[0]==0xb2);
    assert(networks[0]->poll(contexts[0],frame,sizeof(frame),&length)==1 && frame[0]==0xa1);
    stuck_second=1; e1000_driver_fini();
    assert(teardown_error==-110 && devices==second && !second->next && allocations);
    assert(!(command_bits_second&PCI_COMMAND_BUS_MASTER));
    stuck_second=0; teardown_error=0; e1000_driver_fini();
    assert(!devices && !allocations && mmio_maps==mmio_unmaps);
    assert(munmap(registers_second,0x20000)==0);
    assert(munmap(registers, 0x20000) == 0);
    puts("PASS e1000 initialization, VMware MAC, link setup, RX bounds and failure cleanup");
}
