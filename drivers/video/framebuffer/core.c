#include <linux/irqflags.h>
#include <reliefnt/export.h>
#include "internal.h"
#include <reliefnt/mm.h>
#include <reliefnt/paging.h>

static void framebuffer_set_boot_limits(void);

static void framebuffer_capture_gop_impl(uint64_t system_table_addr);

struct framebuffer fb;
static struct framebuffer gop_framebuffer;

uint64_t framebuffer_current_bytes(void)
{
    return (uint64_t)fb.pitch * fb.height;
}

/** @brief Record the selected boot display's physical reservation and limits.
 * Called before sparse map construction; the future pixel alias is not touched.
 */
static void framebuffer_set_boot_limits(void)
{
    uint64_t bytes = framebuffer_current_bytes();

    uint64_t address = (uintptr_t)fb.pixels;
    fb.reservation_start = fb.available && address >= RELIEFNT_KERNEL_DIRECT_MAP_BASE &&
        address - RELIEFNT_KERNEL_DIRECT_MAP_BASE < RELIEFNT_KERNEL_DIRECT_MAP_SIZE ?
        address - RELIEFNT_KERNEL_DIRECT_MAP_BASE : 0;
    fb.reservation_bytes = fb.reservation_start && bytes <= UINT32_MAX ? (u32)bytes : 0;
}

/** @brief Copy the active GOP mode while firmware virtual mappings still work.
 * @param system_table_addr Firmware EFI system table address.
 * @return None. Uses boot services only during early boot and keeps no firmware pointers.
 */
static void framebuffer_capture_gop_impl(uint64_t system_table_addr)
{
    if (gop_framebuffer.available || system_table_addr == 0) {
        return;
    }

    static struct efi_guid gop_guid = {
        0x9042a9de,
        0x23dc,
        0x4a38,
        {0x96, 0xfb, 0x7a, 0xde, 0xd0, 0x80, 0x51, 0x6a},
    };

    struct efi_system_table *st = (struct efi_system_table *)(uintptr_t)system_table_addr;
    if (!st || !st->boot_services || !st->boot_services->locate_handle_buffer || !st->boot_services->handle_protocol) {
        return;
    }

    uint64_t handle_count = 0;
    efi_handle_t *handles = 0;
    efi_status_t status = st->boot_services->locate_handle_buffer(2, &gop_guid, 0, &handle_count, &handles);
    if (status || handle_count == 0 || !handles) {
        console_error("[reliefnt] GOP locate failed status=0x%llx handles=%llu\n",
                       (unsigned long long)status,
                       (unsigned long long)handle_count);
        if (handles && st->boot_services->free_pool)
            st->boot_services->free_pool(handles);
        return;
    }

    bool found = false;
    for (uint64_t i = 0; i < handle_count; ++i) {
        void *interface = 0;
        status = st->boot_services->handle_protocol(handles[i], &gop_guid, &interface);
        if (status || !interface) {
            continue;
        }
        struct efi_graphics_output_protocol *gop = (struct efi_graphics_output_protocol *)interface;
        if (!gop->mode || !gop->mode->info || gop->mode->framebuffer_base == 0) {
            continue;
        }
        if (gop->mode->info->pixel_format == EFI_GOP_PIXEL_BLT_ONLY) {
            continue;
        }
        uint64_t framebuffer_bytes =
            (uint64_t)gop->mode->info->pixels_per_scan_line *
            gop->mode->info->vertical_resolution * 4u;
        if (!framebuffer_bytes || framebuffer_bytes > UINT32_MAX ||
            !paging_phys_addressable(gop->mode->framebuffer_base, framebuffer_bytes) ||
            gop->mode->framebuffer_base >= RELIEFNT_KERNEL_DIRECT_MAP_SIZE ||
            framebuffer_bytes > RELIEFNT_KERNEL_DIRECT_MAP_SIZE - gop->mode->framebuffer_base) {
            continue;
        }
        /* Capture physical metadata before the kernel root exists. No pixels
         * are accessed until sparse direct-map construction has completed. */
        gop_framebuffer.pixels = (uint32_t *)(uintptr_t)(RELIEFNT_KERNEL_DIRECT_MAP_BASE +
                                                        gop->mode->framebuffer_base);
        gop_framebuffer.reservation_start = gop->mode->framebuffer_base;
        gop_framebuffer.reservation_bytes = (uint32_t)framebuffer_bytes;
        gop_framebuffer.width = gop->mode->info->horizontal_resolution;
        gop_framebuffer.height = gop->mode->info->vertical_resolution;
        gop_framebuffer.pitch = gop->mode->info->pixels_per_scan_line * 4;
        gop_framebuffer.bpp = 32;
        gop_framebuffer.bytes_per_pixel = 4u;
        gop_framebuffer.type = MULTIBOOT2_FRAMEBUFFER_TYPE_RGB;
        if (gop->mode->info->pixel_format == EFI_GOP_PIXEL_RED_GREEN_BLUE) {
            gop_framebuffer.red_field_position = 0u;
            gop_framebuffer.red_mask_size = 8u;
            gop_framebuffer.green_field_position = 8u;
            gop_framebuffer.green_mask_size = 8u;
            gop_framebuffer.blue_field_position = 16u;
            gop_framebuffer.blue_mask_size = 8u;
        } else if (gop->mode->info->pixel_format == EFI_GOP_PIXEL_BLUE_GREEN_RED) {
            gop_framebuffer.red_field_position = 16u;
            gop_framebuffer.red_mask_size = 8u;
            gop_framebuffer.green_field_position = 8u;
            gop_framebuffer.green_mask_size = 8u;
            gop_framebuffer.blue_field_position = 0u;
            gop_framebuffer.blue_mask_size = 8u;
        } else if (gop->mode->info->pixel_format == EFI_GOP_PIXEL_BIT_MASK &&
                   framebuffer_gop_mask(gop->mode->info->pixel_information[0],
                                        &gop_framebuffer.red_field_position, &gop_framebuffer.red_mask_size) &&
                   framebuffer_gop_mask(gop->mode->info->pixel_information[1],
                                        &gop_framebuffer.green_field_position, &gop_framebuffer.green_mask_size) &&
                   framebuffer_gop_mask(gop->mode->info->pixel_information[2],
                                        &gop_framebuffer.blue_field_position, &gop_framebuffer.blue_mask_size)) {
            /* The masks above describe the native pixel layout directly. */
        } else {
            gop_framebuffer.red_field_position = 16u;
            gop_framebuffer.red_mask_size = 8u;
            gop_framebuffer.green_field_position = 8u;
            gop_framebuffer.green_mask_size = 8u;
            gop_framebuffer.blue_field_position = 0u;
            gop_framebuffer.blue_mask_size = 8u;
        }
        gop_framebuffer.available = framebuffer_color_format_valid(&gop_framebuffer);
        console_info("[reliefnt] GOP framebuffer base=0x%llx size=%llu format=%u "
                       "R=%u/%u G=%u/%u B=%u/%u\n",
                       (unsigned long long)gop->mode->framebuffer_base,
                       (unsigned long long)gop->mode->framebuffer_size,
                       gop->mode->info->pixel_format,
                       gop_framebuffer.red_field_position, gop_framebuffer.red_mask_size,
                       gop_framebuffer.green_field_position, gop_framebuffer.green_mask_size,
                       gop_framebuffer.blue_field_position, gop_framebuffer.blue_mask_size);
        found = gop_framebuffer.available;
        if (found) break;
    }

    if (handles && st->boot_services->free_pool)
        st->boot_services->free_pool(handles);
    if (!found)
        console_info("[reliefnt] GOP protocol present but no usable mode\n");
}

/** @brief Snapshot UEFI GOP mode data before replacing firmware mappings.
 * @param system_table_addr Firmware-owned EFI system table address.
 * @return None. Restores the caller's interrupt state around firmware calls.
 */
void framebuffer_capture_gop(uint64_t system_table_addr)
{
    unsigned long irq_flags;
    local_irq_save(irq_flags);
    framebuffer_capture_gop_impl(system_table_addr);
    local_irq_restore(irq_flags);
}

/** @brief Select the boot display and its native userspace framebuffer format.
 * @param boot Borrowed boot description; construction of the shared map follows.
 * Captured physical display ranges are mapped before the pixels are accessed.
 * Leave hardware programming to the native DRM driver.
 * Fixed firmware surfaces retain their original packed pixel format.
 */
void framebuffer_init(const struct boot_info *boot)
{
    int direct_color;

    uint64_t boot_bytes = (uint64_t)boot->framebuffer_pitch * boot->framebuffer_height;
    bool representable = boot->framebuffer_addr && boot_bytes && boot_bytes <= UINT32_MAX &&
        paging_phys_addressable(boot->framebuffer_addr, boot_bytes) &&
        boot->framebuffer_addr < RELIEFNT_KERNEL_DIRECT_MAP_SIZE &&
        boot_bytes <= RELIEFNT_KERNEL_DIRECT_MAP_SIZE - boot->framebuffer_addr;
    fb.pixels = representable ? (uint32_t *)(uintptr_t)
        (RELIEFNT_KERNEL_DIRECT_MAP_BASE + boot->framebuffer_addr) : NULL;
    fb.width = boot->framebuffer_width;
    fb.height = boot->framebuffer_height;
    fb.pitch = boot->framebuffer_pitch;
    fb.bpp = boot->framebuffer_bpp;
    fb.bytes_per_pixel = framebuffer_bytes_per_pixel(fb.pitch, fb.width, fb.bpp);
    fb.type = boot->framebuffer_type;
    fb.red_field_position = boot->framebuffer_red_field_position;
    fb.red_mask_size = boot->framebuffer_red_mask_size;
    fb.green_field_position = boot->framebuffer_green_field_position;
    fb.green_mask_size = boot->framebuffer_green_mask_size;
    fb.blue_field_position = boot->framebuffer_blue_field_position;
    fb.blue_mask_size = boot->framebuffer_blue_mask_size;
    direct_color = fb.type == MULTIBOOT2_FRAMEBUFFER_TYPE_RGB;
    if (direct_color && !framebuffer_color_format_valid(&fb)) {
        framebuffer_set_default_format();
    }
    fb.available = boot->framebuffer_addr != 0 &&
                   (boot->framebuffer_bpp == 24u || boot->framebuffer_bpp == 32u) &&
                   fb.bytes_per_pixel != 0u && fb.pixels &&
                   representable &&
                   (direct_color || boot->framebuffer_type == 0u);
    if (!fb.available && gop_framebuffer.available) {
        fb = gop_framebuffer;
    }
    framebuffer_set_boot_limits();

    if (fb.available) {
        console_info("[reliefnt] framebuffer %ux%u pitch=%u bpp=%u bytespp=%u type=%u "
                       "R=%u/%u G=%u/%u B=%u/%u\n",
                       fb.width, fb.height, fb.pitch, fb.bpp, fb.bytes_per_pixel, fb.type,
                       fb.red_field_position, fb.red_mask_size,
                       fb.green_field_position, fb.green_mask_size,
                       fb.blue_field_position, fb.blue_mask_size);
    } else {
        console_warn("[reliefnt] framebuffer unavailable, VGA fallback active\n");
    }
}

/**
 * @brief Borrow the permanent framebuffer descriptor without allocating or probing hardware.
 * @return Stable core-owned descriptor, whose available flag describes actual binding.
 * Boot/task/IRQ snapshot context. No ownership is transferred; callers serialize mutable mode fields with the existing display/execution policy.
 */
const struct framebuffer *framebuffer_get(void)
{
    return &fb;
}

EXPORT_SYMBOL(framebuffer_get);
