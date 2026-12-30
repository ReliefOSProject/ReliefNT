/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/array_size.h>
#include <linux/init.h>
#include <linux/pci.h>
#include <linux/platform_device.h>
#include <linux/platform_data/simplefb.h>
#include <reliefnt/framebuffer.h>

static const struct simplefb_format formats[] = SIMPLEFB_FORMATS;

static const char *sysfb_format(const struct framebuffer *fb)
{
    for (unsigned int i = 0; i < ARRAY_SIZE(formats); ++i) {
        const struct simplefb_format *fmt = &formats[i];
        if (fmt->bits_per_pixel == fb->bpp &&
            fmt->red.offset == fb->red_field_position && fmt->red.length == fb->red_mask_size &&
            fmt->green.offset == fb->green_field_position && fmt->green.length == fb->green_mask_size &&
            fmt->blue.offset == fb->blue_field_position && fmt->blue.length == fb->blue_mask_size)
            return fmt->name;
    }
    return NULL;
}

/* Retain the PCI parent while the platform bus takes its own reference. */
static struct pci_dev *sysfb_parent(struct resource *mem)
{
    struct pci_dev *pdev = NULL;
    while ((pdev = pci_get_device(PCI_ANY_ID, PCI_ANY_ID, pdev))) {
        if ((pdev->class >> 16) != 0x03) continue;
        for (int i = 0; i < PCI_STD_NUM_BARS; ++i) {
            struct resource *bar = pci_resource_n(pdev, i);
            if ((bar->flags & IORESOURCE_MEM) && bar->start <= mem->start &&
                bar->end >= mem->end) {
                mem->parent = bar;
                return pdev;
            }
            if (bar->flags & IORESOURCE_MEM_64) ++i;
        }
    }
    return NULL;
}

static int __init sysfb_init(void)
{
    const struct framebuffer *fb = framebuffer_get();
    if (!fb->available || !fb->reservation_start || !fb->width || !fb->height) return 0;
    struct simplefb_platform_data data = {
        .width = fb->width, .height = fb->height, .stride = fb->pitch,
        .format = sysfb_format(fb),
    };
    u64 size = (u64)data.height * data.stride;
    if (!data.format || !size || size > fb->reservation_bytes ||
        (u64)fb->width * fb->bytes_per_pixel > data.stride ||
        size - 1 > (u64)-1 - fb->reservation_start) return 0;
    struct resource mem = {
        .start = fb->reservation_start, .end = fb->reservation_start + size - 1,
        .flags = IORESOURCE_MEM,
    };
    struct pci_dev *pci = sysfb_parent(&mem);
    struct platform_device *pdev = platform_device_register_resndata(
        pci ? &pci->dev : NULL, "simple-framebuffer", PLATFORM_DEVID_AUTO,
        &mem, 1, &data, sizeof(data));
    pci_dev_put(pci);
    return PTR_ERR_OR_ZERO(pdev);
}
fs_initcall(sysfb_init);
