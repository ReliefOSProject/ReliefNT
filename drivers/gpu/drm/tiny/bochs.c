/* SPDX-License-Identifier: Apache-2.0 */
#include <drm/drm_aperture.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_atomic_state_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_edid.h>
#include <drm/drm_fbdev_ttm.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_gem_vram_helper.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_simple_kms_helper.h>
#include <linux/array_size.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <reliefnt/vga_text.h>

#define VBE_DISPI_IOPORT_INDEX 0x1ce
#define VBE_DISPI_IOPORT_DATA  0x1cf
#define VBE_DISPI_ENABLED      0x01
#define VBE_DISPI_LFB_ENABLED  0x40
#define BOCHS_MMIO_VGA         0x400
#define BOCHS_MMIO_DISPI       0x500
#define BOCHS_MMIO_QEXT        0x600

enum {
    VBE_DISPI_INDEX_ID, VBE_DISPI_INDEX_XRES, VBE_DISPI_INDEX_YRES, VBE_DISPI_INDEX_BPP,
    VBE_DISPI_INDEX_ENABLE, VBE_DISPI_INDEX_BANK, VBE_DISPI_INDEX_VIRT_WIDTH,
    VBE_DISPI_INDEX_VIRT_HEIGHT, VBE_DISPI_INDEX_X_OFFSET, VBE_DISPI_INDEX_Y_OFFSET,
    VBE_DISPI_INDEX_VIDEO_MEMORY_64K,
};

struct bochs_device {
    struct drm_device dev;
    struct drm_simple_display_pipe pipe;
    struct drm_connector connector;
    u8 __iomem *mmio;
    size_t fb_size;
    bool endian_select;
};

static u16 bochs_read(struct bochs_device *bochs, unsigned int index)
{
    if (bochs->mmio) return readw(bochs->mmio + BOCHS_MMIO_DISPI + index * 2);
    outw(index, VBE_DISPI_IOPORT_INDEX);
    return inw(VBE_DISPI_IOPORT_DATA);
}

static void bochs_write(struct bochs_device *bochs, unsigned int index, u16 value)
{
    if (bochs->mmio) writew(value, bochs->mmio + BOCHS_MMIO_DISPI + index * 2);
    else {
        outw(index, VBE_DISPI_IOPORT_INDEX);
        outw(value, VBE_DISPI_IOPORT_DATA);
    }
}

static void bochs_blank(struct bochs_device *bochs, bool blank)
{
    /* Select colour CRTC and reset the attribute controller's index latch. */
    if (bochs->mmio) {
        u8 __iomem *vga = bochs->mmio + BOCHS_MMIO_VGA;
        writeb(1, vga + 2);
        (void)readb(vga + 0x1a);
        writeb(blank ? 0 : 0x20, vga);
    } else {
        outb(1, 0x3c2);
        (void)inb(0x3da);
        outb(blank ? 0 : 0x20, 0x3c0);
    }
}

static void bochs_restore_text_owner(struct bochs_device *bochs, bool blank)
{
    struct pci_dev *pdev = to_pci_dev(bochs->dev.dev);
    vga_text_reclaim_bochs(pci_domain_nr(pdev->bus), pdev->bus->number, pdev->devfn, blank);
}

static int bochs_read_edid(void *context, u8 *buf, unsigned int block, size_t len)
{
    struct bochs_device *bochs = context;
    if (block >= BOCHS_MMIO_VGA / EDID_LENGTH ||
        len > BOCHS_MMIO_VGA - block * EDID_LENGTH) return -EINVAL;
    for (size_t i = 0; i < len; ++i) buf[i] = readb(bochs->mmio + block * EDID_LENGTH + i);
    return 0;
}

static int bochs_get_modes(struct drm_connector *connector)
{
    int count = drm_edid_connector_add_modes(connector);
    if (count > 0) return count;
    count = drm_add_modes_noedid(connector, 8192, 8192);
    drm_set_preferred_mode(connector, 1024, 768);
    return count;
}

static const struct drm_connector_helper_funcs bochs_connector_helpers = {
    .get_modes = bochs_get_modes,
};

static const struct drm_connector_funcs bochs_connector_funcs = {
    .reset = drm_atomic_helper_connector_reset,
    .atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
    .atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
    .fill_modes = drm_helper_probe_single_connector_modes,
    .destroy = drm_connector_cleanup,
};

static void bochs_set_base(struct bochs_device *bochs, struct drm_plane_state *state)
{
    struct drm_framebuffer *fb = state->fb;
    if (!fb) return;
    s64 start = drm_gem_vram_offset(drm_gem_vram_of_gem(fb->obj[0]));
    if (start < 0) return;
    u32 pitch = fb->pitches[0];
    u64 offset = start + fb->offsets[0] + (u64)(state->src_y >> 16) * pitch +
                 (state->src_x >> 16) * 4;
    if (bochs->endian_select)
        writel(fb->format->format == DRM_FORMAT_BGRX8888 ? 0xbebebebe : 0x1e1e1e1e,
               bochs->mmio + BOCHS_MMIO_QEXT + 4);
    bochs_write(bochs, VBE_DISPI_INDEX_VIRT_WIDTH, pitch / 4);
    bochs_write(bochs, VBE_DISPI_INDEX_X_OFFSET, (offset % pitch) / 4);
    bochs_write(bochs, VBE_DISPI_INDEX_Y_OFFSET, offset / pitch);
}

static void bochs_pipe_enable(struct drm_simple_display_pipe *pipe, struct drm_crtc_state *crtc,
                              struct drm_plane_state *plane)
{
    struct bochs_device *bochs = container_of(pipe, struct bochs_device, pipe);
    int idx;
    if (!drm_dev_enter(&bochs->dev, &idx)) return;
    unsigned int width = crtc->mode.hdisplay;
    unsigned int height = crtc->mode.vdisplay;
    unsigned long flags;
    spin_lock_irqsave(&vga_scanout_lock, flags);
    bochs_blank(bochs, false);
    bochs_write(bochs, VBE_DISPI_INDEX_ENABLE, 0);
    bochs_write(bochs, VBE_DISPI_INDEX_BPP, 32);
    bochs_write(bochs, VBE_DISPI_INDEX_XRES, width);
    bochs_write(bochs, VBE_DISPI_INDEX_YRES, height);
    bochs_write(bochs, VBE_DISPI_INDEX_BANK, 0);
    bochs_write(bochs, VBE_DISPI_INDEX_VIRT_WIDTH, width);
    bochs_write(bochs, VBE_DISPI_INDEX_VIRT_HEIGHT, bochs->fb_size / (width * 4));
    bochs_write(bochs, VBE_DISPI_INDEX_X_OFFSET, 0);
    bochs_write(bochs, VBE_DISPI_INDEX_Y_OFFSET, 0);
    bochs_write(bochs, VBE_DISPI_INDEX_ENABLE, VBE_DISPI_ENABLED | VBE_DISPI_LFB_ENABLED);
    bochs_set_base(bochs, plane);
    bochs_restore_text_owner(bochs, false);
    spin_unlock_irqrestore(&vga_scanout_lock, flags);
    drm_dev_exit(idx);
}

static void bochs_pipe_disable(struct drm_simple_display_pipe *pipe)
{
    struct bochs_device *bochs = container_of(pipe, struct bochs_device, pipe);
    int idx;
    if (!drm_dev_enter(&bochs->dev, &idx)) return;
    unsigned long flags;
    spin_lock_irqsave(&vga_scanout_lock, flags);
    bochs_blank(bochs, true);
    bochs_restore_text_owner(bochs, true);
    spin_unlock_irqrestore(&vga_scanout_lock, flags);
    drm_dev_exit(idx);
}

static void bochs_pipe_update(struct drm_simple_display_pipe *pipe, struct drm_plane_state *old)
{
    (void)old;
    struct bochs_device *bochs = container_of(pipe, struct bochs_device, pipe);
    int idx;
    if (!drm_dev_enter(&bochs->dev, &idx)) return;
    unsigned long flags;
    spin_lock_irqsave(&vga_scanout_lock, flags);
    bochs_set_base(bochs, pipe->plane.state);
    spin_unlock_irqrestore(&vga_scanout_lock, flags);
    drm_dev_exit(idx);
}

static const struct drm_simple_display_pipe_funcs bochs_pipe_funcs = {
    .enable = bochs_pipe_enable,
    .disable = bochs_pipe_disable,
    .update = bochs_pipe_update,
    .prepare_fb = drm_gem_vram_simple_display_pipe_prepare_fb,
    .cleanup_fb = drm_gem_vram_simple_display_pipe_cleanup_fb,
};

static struct drm_framebuffer *bochs_fb_create(struct drm_device *dev, struct drm_file *file,
                                               const struct drm_mode_fb_cmd2 *cmd)
{
    if (cmd->pixel_format != DRM_FORMAT_XRGB8888 && cmd->pixel_format != DRM_FORMAT_BGRX8888)
        return ERR_PTR(-EINVAL);
    if ((cmd->pitches[0] | cmd->offsets[0]) & 3 || cmd->pitches[0] / 4 > UINT16_MAX)
        return ERR_PTR(-EINVAL);
    return drm_gem_fb_create(dev, file, cmd);
}

static const struct drm_mode_config_funcs bochs_mode_funcs = {
    .fb_create = bochs_fb_create,
    .mode_valid = drm_vram_helper_mode_valid,
    .atomic_check = drm_atomic_helper_check,
    .atomic_commit = drm_atomic_helper_commit,
};

static int bochs_kms_init(struct bochs_device *bochs)
{
    struct drm_device *dev = &bochs->dev;
    int rc = drmm_mode_config_init(dev);
    if (rc) return rc;
    dev->mode_config.max_width = dev->mode_config.max_height = 8192;
    dev->mode_config.preferred_depth = 24;
    dev->mode_config.quirk_addfb_prefer_host_byte_order = true;
    dev->mode_config.funcs = &bochs_mode_funcs;
    struct drm_connector *connector = &bochs->connector;
    rc = drm_connector_init(dev, connector, &bochs_connector_funcs, DRM_MODE_CONNECTOR_VIRTUAL);
    if (rc) return rc;
    drm_connector_helper_add(connector, &bochs_connector_helpers);
    if (bochs->mmio) {
        const struct drm_edid *edid = drm_edid_read_custom(connector, bochs_read_edid, bochs);
        if (edid) {
            drm_connector_attach_edid_property(connector);
            rc = drm_edid_connector_update(connector, edid);
            drm_edid_free(edid);
            if (rc) return rc;
        }
    }
    static const u32 formats[] = { DRM_FORMAT_XRGB8888, DRM_FORMAT_BGRX8888 };
    rc = drm_simple_display_pipe_init(dev, &bochs->pipe, &bochs_pipe_funcs,
                                      formats, ARRAY_SIZE(formats), NULL, connector);
    if (!rc) drm_mode_config_reset(dev);
    return rc;
}

DEFINE_DRM_GEM_FOPS(bochs_fops);
static const struct drm_driver bochs_driver = {
    .name = "bochs-drm", .desc = "bochs dispi vga interface (qemu stdvga)",
    .date = "20130925", .major = 1, .minor = 0,
    .driver_features = DRIVER_GEM | DRIVER_MODESET | DRIVER_ATOMIC,
    .fops = &bochs_fops,
    DRM_GEM_VRAM_DRIVER,
};

static int bochs_pci_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    (void)id;
    resource_size_t size = pci_resource_len(pdev, 0);
    if (!(pci_resource_flags(pdev, 0) & IORESOURCE_MEM) || !pci_resource_start(pdev, 0))
        return -ENODEV;
    if (size < 4 * 1024 * 1024) return -ENOMEM;
    int rc = pcim_enable_device(pdev);
    if (rc) return rc;
    rc = drm_aperture_remove_conflicting_pci_framebuffers(pdev, &bochs_driver);
    if (rc) return rc;
    struct bochs_device *bochs = devm_drm_dev_alloc(&pdev->dev, &bochs_driver,
                                                    struct bochs_device, dev);
    if (IS_ERR(bochs)) return PTR_ERR(bochs);
    if (pci_resource_flags(pdev, 2) & IORESOURCE_MEM) {
        resource_size_t len = pci_resource_len(pdev, 2);
        if (len < BOCHS_MMIO_DISPI + 22) return -ENODEV;
        bochs->mmio = pcim_iomap_region(pdev, 2, bochs_driver.name);
        if (IS_ERR(bochs->mmio)) return PTR_ERR(bochs->mmio);
        if (pdev->revision >= 2 && len >= BOCHS_MMIO_QEXT + 8) {
            u32 qext = readl(bochs->mmio + BOCHS_MMIO_QEXT);
            bochs->endian_select = qext >= 8 && qext <= len - BOCHS_MMIO_QEXT;
        }
    } else if (!devm_request_region(&pdev->dev, VBE_DISPI_IOPORT_INDEX, 2, bochs_driver.name)) {
        return -EBUSY;
    }

    unsigned long flags;
    spin_lock_irqsave(&vga_scanout_lock, flags);
    u16 dispi_id = bochs_read(bochs, VBE_DISPI_INDEX_ID);
    size_t reported = (size_t)bochs_read(bochs, VBE_DISPI_INDEX_VIDEO_MEMORY_64K) << 16;
    spin_unlock_irqrestore(&vga_scanout_lock, flags);
    if ((dispi_id & 0xfff0) != 0xb0c0) return -ENODEV;
    bochs->fb_size = reported < size ? reported : size;
    if (!bochs->fb_size) return -ENODEV;
    struct drm_device *dev = &bochs->dev;
    rc = drmm_vram_helper_init(dev, pci_resource_start(pdev, 0), bochs->fb_size);
    if (rc) return rc;
    rc = bochs_kms_init(bochs);
    if (rc) return rc;
    rc = pcim_request_region(pdev, 0, bochs_driver.name);
    if (rc) return rc;
    /* Keep the BAR's cache type stable across TTM moves and user faults. */
    if (!devm_ioremap_wc(&pdev->dev, pci_resource_start(pdev, 0), bochs->fb_size))
        return -ENOMEM;
    rc = drm_dev_register(dev, 0);
    if (rc) return rc;
    pci_set_drvdata(pdev, dev);
    drm_fbdev_ttm_setup(dev, 32);
    return 0;
}

static void bochs_pci_remove(struct pci_dev *pdev)
{
    struct drm_device *dev = pci_get_drvdata(pdev);
    drm_dev_unplug(dev);
    drm_atomic_helper_shutdown(dev);
    pci_set_drvdata(pdev, NULL);
}

static void bochs_pci_shutdown(struct pci_dev *pdev)
{
    drm_atomic_helper_shutdown(pci_get_drvdata(pdev));
}

static const struct pci_device_id bochs_pci_tbl[] = {
    { PCI_DEVICE_SUB(0x1234, 0x1111, 0x1af4, 0x1100) },
    { PCI_DEVICE(0x1234, 0x1111) },
    { PCI_DEVICE(0x4321, 0x1111) },
    { }
};
MODULE_DEVICE_TABLE(pci, bochs_pci_tbl);

static struct pci_driver bochs_pci_driver = {
    .name = "bochs-drm", .id_table = bochs_pci_tbl,
    .probe = bochs_pci_probe, .remove = bochs_pci_remove, .shutdown = bochs_pci_shutdown,
};
module_pci_driver(bochs_pci_driver);
MODULE_DESCRIPTION("Bochs DISPI PCI display driver");
MODULE_LICENSE("Apache-2.0");
