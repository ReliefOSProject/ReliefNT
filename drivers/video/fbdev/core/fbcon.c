/* SPDX-License-Identifier: Apache-2.0 */
#include "fb_internal.h"
#include "../../framebuffer/internal.h"
#include "../../../console/internal.h"

static struct fb_info *console_fb;
static struct framebuffer firmware_fb;

/* Only a virtual fbdev needs an explicit flush after console writes. */
void fbcon_update_screen(void)
{
    struct fb_info *info = console_fb;
    if (info && (info->flags & FBINFO_VIRTFB) && info->fbops->fb_sync)
        info->fbops->fb_sync(info);
}

/** @brief Adopt the primary fbdev surface without changing early memory reservations. */
int fbcon_fb_registered(struct fb_info *info)
{
    const struct fb_var_screeninfo *var = &info->var;
    if (info->node || !info->screen_base || info->fix.visual != FB_VISUAL_TRUECOLOR ||
        (var->bits_per_pixel != 32 && var->bits_per_pixel != 24) ||
        (u64)info->fix.line_length * var->yres > info->screen_size) return 0;
    firmware_fb = fb;
    console_fb = info;
    if (fb.available && (void *)fb.pixels == (void *)info->screen_base) return 0;
    console_disable_framebuffer();
    console_vga_text_mode = false;
    vga_console_enabled = false;
    fb.pixels = (u32 *)info->screen_base;
    fb.width = var->xres;
    fb.height = var->yres;
    fb.pitch = info->fix.line_length;
    fb.bpp = var->bits_per_pixel;
    fb.bytes_per_pixel = fb.bpp / 8;
    fb.type = MULTIBOOT2_FRAMEBUFFER_TYPE_RGB;
    fb.red_field_position = var->red.offset;
    fb.red_mask_size = var->red.length;
    fb.green_field_position = var->green.offset;
    fb.green_mask_size = var->green.length;
    fb.blue_field_position = var->blue.offset;
    fb.blue_mask_size = var->blue.length;
    fb.available = true;
    console_enable_framebuffer();
    return 0;
}

/** @brief Stop console access before the last mapping reference can disappear. */
void fbcon_fb_unregistered(struct fb_info *info)
{
    if (console_fb != info) return;
    console_disable_framebuffer();
    console_fb = NULL;
    if (info->flags & FBINFO_VIRTFB) {
        fb = firmware_fb;
    } else {
        fb.available = false;
        fb.pixels = NULL;
    }
}
