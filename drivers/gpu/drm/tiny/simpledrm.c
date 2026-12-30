/* SPDX-License-Identifier: Apache-2.0 */
#include <drm/drm_aperture.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_atomic_state_helper.h>
#include <drm/drm_damage_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_fbdev_shmem.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_panic.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_simple_kms_helper.h>
#include <linux/array_size.h>
#include <linux/dma-buf.h>
#include <linux/init.h>
#include <linux/ioport.h>
#include <linux/platform_data/simplefb.h>
#include <linux/platform_device.h>
#include <linux/string.h>

struct simpledrm_device {
    struct drm_device dev;
    struct drm_display_mode mode;
    const struct drm_format_info *format;
    struct iosys_map screen_base;
    unsigned int pitch;
    u32 formats[2];
    struct drm_plane primary_plane;
    struct drm_crtc crtc;
    struct drm_encoder encoder;
    struct drm_connector connector;
};

static struct simpledrm_device *simpledrm_device_of(struct drm_device *dev)
{
    return container_of(dev, struct simpledrm_device, dev);
}

static int simpledrm_plane_check(struct drm_plane *plane, struct drm_atomic_state *state)
{
    struct drm_plane_state *ps = drm_atomic_get_new_plane_state(state, plane);
    if (!ps->crtc) return 0;
    struct drm_crtc_state *cs = drm_atomic_get_new_crtc_state(state, ps->crtc);
    int rc = drm_atomic_helper_check_plane_state(ps, cs, DRM_PLANE_NO_SCALING,
                                                DRM_PLANE_NO_SCALING, false, false);
    if (rc || !ps->visible) return rc;
    struct drm_shadow_plane_state *shadow = to_drm_shadow_plane_state(ps);
    size_t bytes = (size_t)drm_rect_width(&ps->dst) * ps->fb->format->cpp[0];
    return drm_format_conv_state_reserve(&shadow->fmtcnv_state, bytes, GFP_KERNEL) ? 0 : -ENOMEM;
}

static void simpledrm_plane_update(struct drm_plane *plane, struct drm_atomic_state *state)
{
    struct simpledrm_device *sdev = simpledrm_device_of(plane->dev);
    struct drm_plane_state *ps = drm_atomic_get_new_plane_state(state, plane);
    struct drm_plane_state *old = drm_atomic_get_old_plane_state(state, plane);
    struct drm_shadow_plane_state *shadow = to_drm_shadow_plane_state(ps);
    int idx;
    if (!ps->visible || !drm_dev_enter(plane->dev, &idx)) return;
    struct drm_gem_object *obj = drm_gem_fb_get_obj(ps->fb, 0);
    struct dma_buf *buf = obj->import_attach ? obj->import_attach->dmabuf : NULL;
    if (buf && dma_buf_begin_cpu_access(buf, DMA_FROM_DEVICE)) goto out;
    struct drm_atomic_helper_damage_iter iter;
    struct drm_rect damage;
    drm_atomic_helper_damage_iter_init(&iter, old, ps);
    drm_atomic_for_each_plane_damage(&iter, &damage) {
        struct drm_rect dest = damage;
        drm_rect_translate(&dest, ps->dst.x1 - (ps->src.x1 >> 16), ps->dst.y1 - (ps->src.y1 >> 16));
        struct iosys_map map = sdev->screen_base;
        iosys_map_incr(&map, drm_fb_clip_offset(sdev->pitch, sdev->format, &dest));
        drm_fb_blit(&map, &sdev->pitch, sdev->format->format, shadow->data,
                    ps->fb, &damage, &shadow->fmtcnv_state);
    }
    if (buf) dma_buf_end_cpu_access(buf, DMA_FROM_DEVICE);
out:
    drm_dev_exit(idx);
}

static void simpledrm_plane_disable(struct drm_plane *plane, struct drm_atomic_state *state)
{
    (void)state;
    int idx;
    if (!drm_dev_enter(plane->dev, &idx)) return;
    struct simpledrm_device *sdev = simpledrm_device_of(plane->dev);
    memset_io(sdev->screen_base.vaddr_iomem, 0, (size_t)sdev->pitch * sdev->mode.vdisplay);
    drm_dev_exit(idx);
}

static int simpledrm_get_scanout_buffer(struct drm_plane *plane, struct drm_scanout_buffer *sb)
{
    struct simpledrm_device *sdev = simpledrm_device_of(plane->dev);
    if (drm_dev_is_unplugged(plane->dev)) return -ENODEV;
    *sb = (struct drm_scanout_buffer) {
        .format = sdev->format, .map = {sdev->screen_base}, .pitch = {sdev->pitch},
        .width = sdev->mode.hdisplay, .height = sdev->mode.vdisplay,
    };
    return 0;
}

static const struct drm_plane_helper_funcs simpledrm_plane_helpers = {
    DRM_GEM_SHADOW_PLANE_HELPER_FUNCS,
    .atomic_check = simpledrm_plane_check,
    .atomic_update = simpledrm_plane_update,
    .atomic_disable = simpledrm_plane_disable,
    .get_scanout_buffer = simpledrm_get_scanout_buffer,
};
static const struct drm_plane_funcs simpledrm_plane_funcs = {
    DRM_GEM_SHADOW_PLANE_FUNCS,
    .update_plane = drm_atomic_helper_update_plane,
    .disable_plane = drm_atomic_helper_disable_plane,
    .destroy = drm_plane_cleanup,
};

static enum drm_mode_status simpledrm_mode_valid(struct drm_crtc *crtc,
                                                 const struct drm_display_mode *mode)
{
    const struct drm_display_mode *fixed = &simpledrm_device_of(crtc->dev)->mode;
    if (mode->hdisplay != fixed->hdisplay) return MODE_ONE_WIDTH;
    if (mode->vdisplay != fixed->vdisplay) return MODE_ONE_HEIGHT;
    return MODE_OK;
}

static int simpledrm_crtc_check(struct drm_crtc *crtc, struct drm_atomic_state *state)
{
    struct drm_crtc_state *cs = drm_atomic_get_new_crtc_state(state, crtc);
    cs->no_vblank = true;
    if (cs->enable) {
        int rc = drm_atomic_helper_check_crtc_primary_plane(cs);
        if (rc) return rc;
    }
    return drm_atomic_add_affected_planes(state, crtc);
}

static const struct drm_crtc_helper_funcs simpledrm_crtc_helpers = {
    .mode_valid = simpledrm_mode_valid, .atomic_check = simpledrm_crtc_check,
};
static const struct drm_crtc_funcs simpledrm_crtc_funcs = {
    .reset = drm_atomic_helper_crtc_reset,
    .set_config = drm_atomic_helper_set_config,
    .page_flip = drm_atomic_helper_page_flip,
    .atomic_duplicate_state = drm_atomic_helper_crtc_duplicate_state,
    .atomic_destroy_state = drm_atomic_helper_crtc_destroy_state,
    .destroy = drm_crtc_cleanup,
};

static int simpledrm_get_modes(struct drm_connector *connector)
{
    struct simpledrm_device *sdev = simpledrm_device_of(connector->dev);
    struct drm_display_mode *mode = drm_mode_duplicate(connector->dev, &sdev->mode);
    if (!mode) return 0;
    connector->display_info.width_mm = mode->width_mm;
    connector->display_info.height_mm = mode->height_mm;
    drm_mode_probed_add(connector, mode);
    return 1;
}

static const struct drm_connector_helper_funcs simpledrm_connector_helpers = {
    .get_modes = simpledrm_get_modes,
};
static const struct drm_connector_funcs simpledrm_connector_funcs = {
    .reset = drm_atomic_helper_connector_reset,
    .atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
    .atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
    .fill_modes = drm_helper_probe_single_connector_modes,
    .destroy = drm_connector_cleanup,
};
static const struct drm_mode_config_funcs simpledrm_mode_funcs = {
    .fb_create = drm_gem_fb_create_with_dirty,
    .atomic_check = drm_atomic_helper_check,
    .atomic_commit = drm_atomic_helper_commit,
};

static int simpledrm_modeset_init(struct simpledrm_device *sdev)
{
    struct drm_device *dev = &sdev->dev;
    int rc = drmm_mode_config_init(dev);
    if (rc) return rc;
    dev->mode_config.funcs = &simpledrm_mode_funcs;
    dev->mode_config.min_width = sdev->mode.hdisplay;
    dev->mode_config.min_height = sdev->mode.vdisplay;
    dev->mode_config.max_width = sdev->mode.hdisplay > 4096 ? sdev->mode.hdisplay : 4096;
    dev->mode_config.max_height = sdev->mode.vdisplay > 4096 ? sdev->mode.vdisplay : 4096;
    dev->mode_config.preferred_depth = sdev->format->depth;
    static const u64 modifiers[] = { DRM_FORMAT_MOD_LINEAR, DRM_FORMAT_MOD_INVALID };
    sdev->formats[0] = sdev->format->format;
    sdev->formats[1] = DRM_FORMAT_XRGB8888;
    unsigned int count = sdev->formats[0] == sdev->formats[1] ? 1 : 2;
    struct drm_plane *plane = &sdev->primary_plane;
    rc = drm_universal_plane_init(dev, plane, 0, &simpledrm_plane_funcs, sdev->formats,
                                  count, modifiers, DRM_PLANE_TYPE_PRIMARY, NULL);
    if (rc) return rc;
    drm_plane_helper_add(plane, &simpledrm_plane_helpers);
    drm_plane_enable_fb_damage_clips(plane);
    rc = drm_crtc_init_with_planes(dev, &sdev->crtc, plane, NULL, &simpledrm_crtc_funcs, NULL);
    if (rc) return rc;
    drm_crtc_helper_add(&sdev->crtc, &simpledrm_crtc_helpers);
    sdev->encoder.possible_crtcs = drm_crtc_mask(&sdev->crtc);
    rc = drm_simple_encoder_init(dev, &sdev->encoder, DRM_MODE_ENCODER_NONE);
    if (rc) return rc;
    rc = drm_connector_init(dev, &sdev->connector, &simpledrm_connector_funcs,
                            DRM_MODE_CONNECTOR_Unknown);
    if (rc) return rc;
    drm_connector_helper_add(&sdev->connector, &simpledrm_connector_helpers);
    rc = drm_connector_attach_encoder(&sdev->connector, &sdev->encoder);
    if (!rc) drm_mode_config_reset(dev);
    return rc;
}

DEFINE_DRM_GEM_FOPS(simpledrm_fops);
static const struct drm_driver simpledrm_driver = {
    .name = "simpledrm", .desc = "DRM driver for simple-framebuffer platform devices",
    .date = "20200625", .major = 1, .minor = 0,
    .driver_features = DRIVER_GEM | DRIVER_MODESET | DRIVER_ATOMIC,
    .fops = &simpledrm_fops,
    DRM_GEM_SHMEM_DRIVER_OPS,
};

static int simpledrm_probe(struct platform_device *pdev)
{
    const struct simplefb_platform_data *pd = dev_get_platdata(&pdev->dev);
    struct resource *mem = platform_get_resource(pdev, IORESOURCE_MEM, 0);
    if (!mem || !pd || !pd->format || !pd->width || !pd->height ||
        pd->width > 32767 || pd->height > 32767) return -EINVAL;
    static const struct simplefb_format formats[] = SIMPLEFB_FORMATS;
    const struct drm_format_info *format = NULL;
    for (unsigned int i = 0; i < ARRAY_SIZE(formats); ++i)
        if (!strcmp(pd->format, formats[i].name)) format = drm_format_info(formats[i].fourcc);
    if (!format) return -EINVAL;
    unsigned int row = pd->width * format->cpp[0];
    unsigned int pitch = pd->stride ? pd->stride : row;
    u64 size = (u64)pitch * pd->height;
    if (pitch < row || size > resource_size(mem) || size > UINT32_MAX) return -EINVAL;
    struct simpledrm_device *sdev = devm_drm_dev_alloc(&pdev->dev, &simpledrm_driver,
                                                       struct simpledrm_device, dev);
    if (IS_ERR(sdev)) return PTR_ERR(sdev);
    struct drm_device *dev = &sdev->dev;
    int rc = devm_aperture_acquire_from_firmware(dev, mem->start, resource_size(mem));
    if (rc) return rc;
    void __iomem *base = devm_ioremap_wc(&pdev->dev, mem->start, size);
    if (!base) return -ENOMEM;
    iosys_map_set_vaddr_iomem(&sdev->screen_base, base);
    sdev->format = format;
    sdev->pitch = pitch;
    sdev->mode = (struct drm_display_mode) {
        .clock = (u64)pd->width * pd->height * 60 / 1000,
        .hdisplay = pd->width, .hsync_start = pd->width,
        .hsync_end = pd->width, .htotal = pd->width,
        .vdisplay = pd->height, .vsync_start = pd->height,
        .vsync_end = pd->height, .vtotal = pd->height,
        .width_mm = (pd->width * 254 + 480) / 960, .height_mm = (pd->height * 254 + 480) / 960,
        .type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
    };
    drm_mode_set_name(&sdev->mode);
    rc = simpledrm_modeset_init(sdev);
    if (rc) return rc;
    rc = drm_dev_register(dev, 0);
    if (rc) return rc;
    platform_set_drvdata(pdev, dev);
    drm_fbdev_shmem_setup(dev, 32);
    return 0;
}

static void simpledrm_remove(struct platform_device *pdev)
{
    struct drm_device *dev = platform_get_drvdata(pdev);
    drm_dev_unplug(dev);
    drm_atomic_helper_shutdown(dev);
}

static struct platform_driver simpledrm_platform_driver = {
    .driver = { .name = "simple-framebuffer" },
    .probe = simpledrm_probe,
    .remove = simpledrm_remove,
};

static int __init simpledrm_init(void)
{
    return platform_driver_register(&simpledrm_platform_driver);
}
fs_initcall(simpledrm_init);
