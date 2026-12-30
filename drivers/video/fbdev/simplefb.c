/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/init.h>
#include <linux/aperture.h>
#include <linux/platform_device.h>
#include <linux/pci.h>
#include <linux/string.h>
#include <linux/errno.h>
#include <linux/fb.h>
#include <reliefnt/framebuffer.h>
#include <reliefnt/mm.h>
#include <reliefnt/multiboot2.h>

/**
 * @brief Fill fbdev fixed information using the framebuffer's physical range.
 * @param fb Active framebuffer whose pixels pointer is a kernel CPU alias.
 * @param info Caller-owned fixed-screen-info output.
 * @return True when the alias translates to a supported physical address;
 *         false when the framebuffer or output is invalid.
 * `smem_start` is an ABI physical address, never a CPU direct-map pointer.
 */
static bool simplefb_fix_info(const struct framebuffer *fb,
                                    struct fb_fix_screeninfo *info)
{
    uint64_t physical;
    uint64_t bytes;
    if (!fb || !fb->pixels || !info) return false;
    physical = mm_virt_to_phys(fb->pixels);
    if (!physical) return false;
    bytes = (uint64_t)fb->pitch * fb->height;
    if (bytes > UINT32_MAX) return false;
    *info = (struct fb_fix_screeninfo){
        .smem_start = physical,
        .smem_len = (uint32_t)bytes,
        .type = FB_TYPE_PACKED_PIXELS,
        .visual = fb->type == MULTIBOOT2_FRAMEBUFFER_TYPE_RGB
                      ? FB_VISUAL_TRUECOLOR : FB_VISUAL_PSEUDOCOLOR,
        .line_length = fb->pitch,
    };
    memcpy(info->id, "simplefb", sizeof("simplefb"));
    return true;
}

static bool fbdev_bitfield_matches(const struct fb_bitfield *field,
                                   uint32_t offset, uint32_t length)
{
    return field->offset == offset && field->length == length &&
           field->msb_right == 0;
}

static bool fbdev_format_matches(const struct fb_var_screeninfo *var,
                                 uint32_t red_offset, uint32_t red_length,
                                 uint32_t green_offset, uint32_t green_length,
                                 uint32_t blue_offset, uint32_t blue_length)
{
    return fbdev_bitfield_matches(&var->red, red_offset, red_length) &&
           fbdev_bitfield_matches(&var->green, green_offset, green_length) &&
           fbdev_bitfield_matches(&var->blue, blue_offset, blue_length) &&
           fbdev_bitfield_matches(&var->transp, 0, 0);
}

static bool fbdev_matches_current_format(const struct fb_var_screeninfo *var,
                                         const struct framebuffer *fb)
{
    return fbdev_format_matches(var,
                                fb->red_field_position, fb->red_mask_size,
                                fb->green_field_position, fb->green_mask_size,
                                fb->blue_field_position, fb->blue_mask_size);
}

static void fbdev_copy_current_format(struct fb_var_screeninfo *var,
                                      const struct framebuffer *fb)
{
    var->bits_per_pixel = fb->bpp;
    var->red = (struct fb_bitfield){fb->red_field_position,
                                    fb->red_mask_size, 0};
    var->green = (struct fb_bitfield){fb->green_field_position,
                                      fb->green_mask_size, 0};
    var->blue = (struct fb_bitfield){fb->blue_field_position,
                                     fb->blue_mask_size, 0};
    var->transp = (struct fb_bitfield){0};
}

static bool fbdev_has_only_supported_fields(const struct fb_var_screeninfo *var)
{
    return var->grayscale == 0 && var->nonstd == 0 && var->accel_flags == 0 &&
           var->rotate == 0 && var->colorspace == 0 &&
           var->reserved[0] == 0 && var->reserved[1] == 0 &&
           var->reserved[2] == 0 && var->reserved[3] == 0;
}

static bool fbdev_geometry_valid(const struct fb_var_screeninfo *var)
{
    if (!var->xres || !var->yres || var->xres_virtual != var->xres ||
        var->yres_virtual != var->yres || var->xoffset || var->yoffset)
        return false;
    return true;
}

static void fbdev_normalize_geometry(struct fb_var_screeninfo *var,
                                     uint32_t width, uint32_t height)
{
    var->xres = width;
    var->yres = height;
    var->xres_virtual = width;
    var->yres_virtual = height;
    var->xoffset = 0;
    var->yoffset = 0;
}

/** @brief Normalize geometry and format without changing scanout. */
static int simplefb_check_var(struct fb_var_screeninfo *var, struct fb_info *info)
{
    (void)info;
    struct fb_var_screeninfo normalized;
    const struct framebuffer *fb = framebuffer_get();
    uint32_t activation;
    bool current_layout;

    if (!var) return -EINVAL;
    if (!fb || !fb->available) return -ENODEV;

    normalized = *var;
    activation = normalized.activate & ~FB_ACTIVATE_KD_TEXT;
    if (activation & FB_ACTIVATE_INV_MODE) return -EINVAL;
    /* Linux treats FORCE as a modifier; the activation mask still decides
     * whether this request is applied or validation-only. */
    if (activation & ~(FB_ACTIVATE_MASK | FB_ACTIVATE_FORCE))
        return -EINVAL;
    switch (activation & FB_ACTIVATE_MASK) {
    case FB_ACTIVATE_NOW:
    case FB_ACTIVATE_NXTOPEN:
    case FB_ACTIVATE_TEST:
        break;
    default:
        return -EINVAL;
    }
    if (!fbdev_has_only_supported_fields(&normalized) ||
        !fbdev_geometry_valid(&normalized))
        return -EINVAL;

    current_layout = normalized.xres == fb->width &&
                     normalized.yres == fb->height &&
                     normalized.bits_per_pixel == fb->bpp &&
                     fbdev_matches_current_format(&normalized, fb) &&
                     ((fb->bpp == 24 && fb->bytes_per_pixel == 3) ||
                      (fb->bpp == 32 && fb->bytes_per_pixel == 4));

    if (!current_layout || fb->type != MULTIBOOT2_FRAMEBUFFER_TYPE_RGB) return -EINVAL;
    fbdev_copy_current_format(&normalized, fb);
    fbdev_normalize_geometry(&normalized, fb->width, fb->height);
    normalized.activate = activation;
    *var = normalized;
    return 0;
}

static int simplefb_pan_display(struct fb_var_screeninfo *var, struct fb_info *info)
{
    if (var->xoffset || var->yoffset || (var->vmode & FB_VMODE_YWRAP))
        return -EINVAL;
    framebuffer_present_region(0, 0, info->var.xres, info->var.yres);
    return 0;
}

static unsigned int chan_to_field(unsigned int value, const struct fb_bitfield *field)
{
    if (!field->length || field->length > 16 || field->offset >= 32)
        return 0;
    return (value >> (16 - field->length)) << field->offset;
}

static int simplefb_setcolreg(unsigned int reg, unsigned int r, unsigned int g, unsigned int b,
                               unsigned int a, struct fb_info *info)
{
    if (reg >= 16)
        return -EINVAL;
    ((u32 *)info->pseudo_palette)[reg] = chan_to_field(r, &info->var.red) |
        chan_to_field(g, &info->var.green) | chan_to_field(b, &info->var.blue) |
        chan_to_field(a, &info->var.transp);
    return 0;
}

static ssize_t simplefb_write(struct fb_info *info, const char __user *buf, size_t count,
                               loff_t *pos)
{
    ssize_t written = fb_io_write(info, buf, count, pos);
    if (written > 0)
        framebuffer_present_region(0, 0, info->var.xres, info->var.yres);
    return written;
}

static void simplefb_destroy(struct fb_info *info)
{
    fb_dealloc_cmap(&info->cmap);
    framebuffer_release(info);
}

static const struct fb_ops simplefb_ops = {
    .fb_read = fb_io_read,
    .fb_write = simplefb_write,
    .fb_mmap = fb_io_mmap,
    .fb_check_var = simplefb_check_var,
    .fb_pan_display = simplefb_pan_display,
    .fb_setcolreg = simplefb_setcolreg,
    .fb_destroy = simplefb_destroy,
};

/* Match the actual scanout aperture. Firmware may also hand us ordinary RAM
 * with no corresponding PCI function, or a secondary display adapter. */
static struct pci_dev *simplefb_pci_parent(const struct fb_fix_screeninfo *fix)
{
    struct pci_dev *pdev = NULL;
    while ((pdev = pci_get_device(PCI_ANY_ID, PCI_ANY_ID, pdev))) {
        if ((pdev->class >> 16) != 0x03)
            continue;
        for (int bar = 0; bar < PCI_STD_NUM_BARS; ++bar) {
            struct resource *res = pci_resource_n(pdev, bar);
            if ((res->flags & IORESOURCE_MEM) && res->start <= fix->smem_start &&
                res->end >= fix->smem_start && res->end - fix->smem_start >= fix->smem_len - 1)
                return pdev;
            if (res->flags & IORESOURCE_MEM_64)
                ++bar;
        }
    }
    return NULL;
}

static int simplefb_probe(struct platform_device *pdev)
{
    const struct framebuffer *fb = dev_get_platdata(&pdev->dev);
    struct fb_fix_screeninfo fix;
    if (!simplefb_fix_info(fb, &fix)) return -ENODEV;
    int ret = devm_aperture_acquire_for_platform_device(pdev, fix.smem_start, fix.smem_len);
    if (ret) return ret;
    struct fb_info *info = framebuffer_alloc(16 * sizeof(u32), &pdev->dev);
    if (!info) return -ENOMEM;
    info->fix = fix;
    info->fbops = &simplefb_ops;
    info->pseudo_palette = info->par;
    info->screen_base = (char __iomem *)fb->pixels;
    info->screen_size = fix.smem_len;
    fbdev_copy_current_format(&info->var, fb);
    fbdev_normalize_geometry(&info->var, fb->width, fb->height);
    ret = fb_alloc_cmap(&info->cmap, 256, 1);
    if (!ret)
        ret = register_framebuffer(info);
    if (ret)
        simplefb_destroy(info);
    if (!ret) platform_set_drvdata(pdev, info);
    return ret;
}

static void simplefb_remove(struct platform_device *pdev)
{
    unregister_framebuffer(platform_get_drvdata(pdev));
    platform_set_drvdata(pdev, NULL);
}

static struct platform_driver simplefb_driver = {
    .driver = { .name = "simple-framebuffer" },
    .probe = simplefb_probe,
    .remove = simplefb_remove,
};

/* Register the firmware display before PCI graphics drivers take ownership. */
static int __init simplefb_init(void)
{
    const struct framebuffer *fb = framebuffer_get();
    struct fb_fix_screeninfo fix;
    if (!fb->available || !simplefb_fix_info(fb, &fix)) return 0;
    int ret = platform_driver_register(&simplefb_driver);
    if (ret) return ret;
    struct pci_dev *parent = simplefb_pci_parent(&fix);
    struct platform_device *pdev = platform_device_register_data(
        parent ? &parent->dev : NULL, "simple-framebuffer", PLATFORM_DEVID_AUTO, fb, sizeof(*fb));
    pci_dev_put(parent);
    if (IS_ERR(pdev)) {
        platform_driver_unregister(&simplefb_driver);
        return PTR_ERR(pdev);
    }
    return 0;
}
fs_initcall(simplefb_init);
