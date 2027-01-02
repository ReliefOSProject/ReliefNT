/* SPDX-License-Identifier: Apache-2.0 */
#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <asm/irqflags.h>
#include <reliefnt/memory_topology.h>
#include "../../arch/x86_64/mm/internal.h"
#include "../../drivers/video/framebuffer/core.c"

#define ARENA 0x30000000ULL
#define ARENA_BYTES (128ULL * 4096)
_Thread_local unsigned long test_irq_flags = 1UL << 9;
static uint64_t (*published_branches)[512];
static struct efi_graphics_output_protocol fixture_gop;
static efi_handle_t fixture_handle = (void *)1;
/** @brief Locate the fixture GOP handle. @param search Search type. @param protocol GUID.
 * @param key Optional key. @param count Handle-count output. @param handles Handle-list output.
 * @return EFI success with one borrowed fixture handle.
 */
static efi_status_t __attribute__((ms_abi)) fixture_locate(uint64_t search, struct efi_guid *protocol,
                                                           void *key, uint64_t *count, efi_handle_t **handles)
{
    (void)protocol; (void)key;
    assert(irqs_disabled() && search == 2);
    *count = 1;
    *handles = &fixture_handle;
    return 0;
}
/** @brief Resolve the fixture GOP protocol. @param handle Fixture handle. @param protocol GUID.
 * @param interface Protocol output. @return EFI success.
 */
static efi_status_t __attribute__((ms_abi)) fixture_protocol(efi_handle_t handle, struct efi_guid *protocol,
                                                             void **interface)
{ (void)protocol; assert(irqs_disabled() && handle == fixture_handle); *interface = &fixture_gop; return 0; }
/** @brief Ignore fixture logs. @param level Severity. @param format Format string. */
void console_log(enum console_log_level level, const char *format, ...) { (void)level; (void)format; }
/** @brief Check fixture arena coverage. @param p First byte. @param n Length. @return Coverage. */
bool paging_kernel_direct_map_range(uint64_t p, uint64_t n)
{ return p >= ARENA && p - ARENA < ARENA_BYTES && n <= ARENA_BYTES - (p - ARENA); }
/** @brief Resolve arena physical storage. @param p Physical byte. @return Borrowed alias or NULL. */
void *paging_kernel_direct_map(uint64_t p)
{ return paging_kernel_direct_map_range(p, 1) ? (void *)(uintptr_t)p : NULL; }
/** @brief Find the fixture's mapped overlap. @param start First page. @param end End.
 * @param first Writable first output. @param last Writable end output. @return True on overlap. */
bool paging_kernel_direct_map_next(uint64_t start, uint64_t end, uint64_t *first, uint64_t *last)
{ *first = start > ARENA ? start : ARENA; *last = end < ARENA + ARENA_BYTES ? end : ARENA + ARENA_BYTES; return *first < *last; }
/** @brief Resolve an arena page-table page directly for this host fixture.
 * @param physical Bootstrap-owned page. @return Borrowed writable host alias.
 */
uint64_t *paging_trusted_table_alias(uint64_t physical)
{ assert(paging_kernel_direct_map_range(physical, 4096)); return (void *)(uintptr_t)physical; }
/** @brief Report executable-disable support for the staged root. @return True. */
bool paging_nx_ready(void) { return true; }
/** @brief Validate a range against the fixture CPU's 46-bit physical limit.
 * @param p Physical start. @param n Byte count. @return Whether the range fits.
 */
bool paging_phys_addressable(uint64_t p, uint64_t n)
{ return n && p < (1ULL << 46) && n <= (1ULL << 46) - p; }
/* The firmware surface is mapped through its framebuffer reservation. */
bool paging_boot_mmio_run(uint32_t index, uint64_t *start, uint64_t *end, uint64_t *cache_flags)
{ (void)index; (void)start; (void)end; (void)cache_flags; return false; }
/** @brief Retain the staged root for inspection without changing the host CR3.
 * @param branches Image-owned page-directory pointer tables.
 */
void paging_publish_direct_map(uint64_t branches[128][512]) { published_branches=branches; }
/** @brief Inspect a staged 4 KiB or 2 MiB leaf after the simulated publication.
 * @param p Physical byte to resolve. @return Raw leaf with attributes and PPN.
 */
static uint64_t staged_leaf(uint64_t p)
{
    assert(published_branches);
    uint64_t e = published_branches[p >> 39][(p >> 30) & 511];
    assert(e & RELIEFNT_PAGE_PRESENT);
    uint64_t *pd = paging_trusted_table_alias(e & RELIEFNT_PHYS_ADDR_MASK);
    e = pd[(p >> 21) & 511];
    assert(e & RELIEFNT_PAGE_PRESENT);
    if (e & 0x80) return e;
    uint64_t *pt = paging_trusted_table_alias(e & RELIEFNT_PHYS_ADDR_MASK);
    e = pt[(p >> 12) & 511];
    assert(e & RELIEFNT_PAGE_PRESENT);
    return e;
}
/** @brief Report no fixture ACPI resources. @return Zero. */
uint32_t x86_acpi_reservation_count(void) { return 0; }
/** @brief Reject absent fixture ACPI resources. @param i Index. @param p Base output.
 * @param n Length output. @return False. */
bool x86_acpi_reservation(uint32_t i, uint64_t *p, uint64_t *n) { (void)i; (void)p; (void)n; return false; }

/** @brief Exercise firmware capture, bootstrap and sparse-map staging.
 * @param argc Argument count. @param argv Optional high, packed or fallback scenario.
 * @return Zero when the active firmware surface retains its native mode and UC/NX mapping.
 */
int main(int argc, char **argv)
{
    uint8_t *arena = mmap((void *)ARENA, ARENA_BYTES, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    assert(arena != MAP_FAILED);
    bool high = argc > 1 && !strcmp(argv[1], "high");
    bool packed = argc > 1 && !strcmp(argv[1], "packed");
    bool fallback = argc > 1 && !strcmp(argv[1], "fallback");
    uint64_t gop = high ? (32ULL << 30) : ARENA + 4096;
    assert(paging_kernel_direct_map_range(gop, 4096) == !high);
    struct efi_gop_mode_info info = {.horizontal_resolution=1024, .vertical_resolution=1,
        .pixel_format=EFI_GOP_PIXEL_BLUE_GREEN_RED, .pixels_per_scan_line=1024};
    struct efi_gop_mode mode = {.info=&info, .framebuffer_base=gop, .framebuffer_size=4096};
    fixture_gop.mode = &mode;
    struct efi_boot_services services = {.locate_handle_buffer=fixture_locate, .handle_protocol=fixture_protocol};
    struct efi_system_table system = {.boot_services=&services};
    framebuffer_capture_gop((uintptr_t)&system);
    assert(!irqs_disabled());
    assert(gop_framebuffer.available && gop_framebuffer.reservation_start == gop &&
           gop_framebuffer.reservation_bytes == 4096);
    if (high) assert(!paging_kernel_direct_map(gop));
    struct boot_info boot_display = {0};
    if (packed || fallback) {
        boot_display.framebuffer_addr = fallback ? RELIEFNT_KERNEL_DIRECT_MAP_SIZE : gop;
        boot_display.framebuffer_width = 1024;
        boot_display.framebuffer_height = 1;
        boot_display.framebuffer_pitch = 3072;
        boot_display.framebuffer_bpp = 24;
        boot_display.framebuffer_type = MULTIBOOT2_FRAMEBUFFER_TYPE_RGB;
        boot_display.framebuffer_red_field_position = 16;
        boot_display.framebuffer_red_mask_size = 8;
        boot_display.framebuffer_green_field_position = 8;
        boot_display.framebuffer_green_mask_size = 8;
        boot_display.framebuffer_blue_mask_size = 8;
    }
    framebuffer_init(&boot_display);
    assert(fb.available && (uintptr_t)fb.pixels == RELIEFNT_KERNEL_DIRECT_MAP_BASE + gop);
    assert(fb.bpp == (packed ? 24 : 32) && fb.bytes_per_pixel == (packed ? 3 : 4));
    assert(fb.pitch == (packed ? 3072u : 4096u));
    assert(fb.reservation_start == gop && fb.reservation_bytes == fb.pitch);
    struct multiboot2_mmap_entry *map = (void *)(arena + 0x8000);
    *map = (struct multiboot2_mmap_entry){ARENA, ARENA_BYTES, 1, 0};
    struct boot_info boot = {.mmap_addr=(uintptr_t)map, .mmap_entry_count=1, .mmap_entry_size=sizeof(*map)};
    assert(mm_bootstrap_prepare(&boot, 46) == 0);
    const struct mm_topology *topology = mm_bootstrap_topology();
    bool reserved = false;
    for (size_t i = 0; i < topology->range_count; ++i)
        if (topology->ranges[i].start <= gop && topology->ranges[i].end > gop)
            reserved = (topology->ranges[i].flags & MM_TOPOLOGY_RESERVED) != 0;
    assert(reserved && mm_bootstrap_alloc(1, UINT64_MAX) != gop);
    assert(paging_direct_map_init(topology) == 0);
    const uint64_t uc_nx = RELIEFNT_PAGE_PRESENT | RELIEFNT_PAGE_WRITABLE |
        RELIEFNT_PAGE_PWT | RELIEFNT_PAGE_PCD | RELIEFNT_PAGE_NOEXEC;
    uint64_t gop_leaf = staged_leaf(gop);
    assert((gop_leaf & uc_nx) == uc_nx);
    assert((gop_leaf & RELIEFNT_PHYS_ADDR_MASK) == gop);
    puts(packed ? "PASS packed Multiboot framebuffer retains its pitch and UC/NX mapping" :
         high ? "PASS high GOP surface is mapped UC/NX outside the RAM arena" :
         fallback ? "PASS invalid Multiboot aperture falls back to the captured GOP surface" :
                    "PASS GOP framebuffer stays reserved through bootstrap and UC/NX staging");
    return 0;
}

/* These non-PAT fixtures retain the original UC-only aperture. */
bool paging_mmio_writecombined(uint64_t physical,uint64_t bytes)
{ (void)physical;(void)bytes;return false; }
