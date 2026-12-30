/* SPDX-License-Identifier: Apache-2.0 */
#include <drm/drm_atomic_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_fb_helper.h>
#include <drm/drm_fbdev_ttm.h>
#include <drm/drm_gem_ttm_helper.h>
#include <drm/drm_prime.h>
#include <linux/export.h>
#include <linux/fb.h>
#include <linux/module.h>
#include <linux/printk.h>
#include <linux/slab.h>
#include <linux/sprintf.h>

static int fbdev_ttm_mmap(struct fb_info *info, struct vm_area_struct *vma)
{
    struct drm_fb_helper *helper = info->par;
    if (drm_dev_is_unplugged(helper->dev)) return -ENODEV;
    vma->vm_file->f_mapping = helper->dev->anon_inode->i_mapping;
    return drm_gem_prime_mmap(helper->buffer->gem, vma);
}

static int fbdev_ttm_check_var(struct fb_var_screeninfo *var, struct fb_info *info)
{
    if (var->bits_per_pixel != info->var.bits_per_pixel || var->xres != info->var.xres ||
        var->yres != info->var.yres || var->xoffset || var->yoffset ||
        var->xres_virtual > info->var.xres_virtual || var->yres_virtual > info->var.yres_virtual ||
        var->nonstd || var->rotate) return -EINVAL;
    u32 activate = var->activate;
    *var = info->var;
    var->activate = activate;
    return 0;
}

static int fbdev_ttm_set_par(struct fb_info *info)
{
    struct drm_fb_helper *helper = info->par;
    return drm_client_modeset_commit(&helper->client);
}

static int fbdev_ttm_setcolreg(unsigned int reg, unsigned int red, unsigned int green,
                               unsigned int blue, unsigned int transp, struct fb_info *info)
{
    (void)transp;
    if (reg >= 16) return -EINVAL;
    u32 *pal = info->pseudo_palette;
    pal[reg] = ((red >> 8) << 16) | ((green >> 8) << 8) | (blue >> 8);
    return 0;
}

static void fbdev_ttm_free_buffer(struct drm_fb_helper *helper)
{
    struct drm_client_buffer *buf = helper->buffer;
    if (!buf) return;
    struct ttm_buffer_object *bo = drm_gem_ttm_of_gem(buf->gem);
    drm_client_buffer_vunmap(buf);
    if (!ttm_bo_reserve(bo, false, false, NULL)) {
        ttm_bo_unpin(bo);
        ttm_bo_unreserve(bo);
    }
    drm_client_framebuffer_delete(buf);
    helper->buffer = NULL;
    helper->fb = NULL;
}

/* An open fb file holds the client and its scanout allocation past unbind. */
static void fbdev_ttm_destroy(struct fb_info *info)
{
    struct drm_fb_helper *helper = info->par;
    fb_dealloc_cmap(&info->cmap);
    framebuffer_release(info);
    fbdev_ttm_free_buffer(helper);
    drm_client_release(&helper->client);
    kfree(helper);
}

static const struct fb_ops fbdev_ttm_ops = {
    .owner = THIS_MODULE,
    __FB_DEFAULT_IOMEM_OPS_RDWR,
    .fb_mmap = fbdev_ttm_mmap,
    .fb_check_var = fbdev_ttm_check_var,
    .fb_set_par = fbdev_ttm_set_par,
    .fb_setcolreg = fbdev_ttm_setcolreg,
    .fb_destroy = fbdev_ttm_destroy,
};

static int fbdev_ttm_restore(struct drm_client_dev *client)
{
    struct drm_fb_helper *helper = container_of(client, struct drm_fb_helper, client);
    if (!helper->info || drm_dev_is_unplugged(client->dev)) return -ENODEV;
    return drm_client_modeset_commit_locked(client);
}

static int fbdev_ttm_register(struct drm_fb_helper *helper)
{
    struct drm_client_buffer *buf = helper->buffer;
    struct drm_framebuffer *fb = buf->fb;
    struct ttm_buffer_object *bo = drm_gem_ttm_of_gem(buf->gem);
    struct iosys_map map;
    int rc = drm_client_buffer_vmap(buf, &map);
    if (rc) return rc;
    struct fb_info *info = framebuffer_alloc(0, helper->dev->dev);
    if (!info) return -ENOMEM;
    info->par = helper;
    info->fbops = &fbdev_ttm_ops;
    info->pseudo_palette = helper->pseudo_palette;
    info->screen_size = (size_t)fb->height * buf->pitch;
    info->screen_base = map.is_iomem ? map.vaddr_iomem : map.vaddr;
    if (!map.is_iomem) info->flags |= FBINFO_VIRTFB;
    info->fix = (struct fb_fix_screeninfo) {
        .type = FB_TYPE_PACKED_PIXELS, .visual = FB_VISUAL_TRUECOLOR,
        .line_length = buf->pitch, .smem_len = info->screen_size,
        .smem_start = bo->resource->bus.offset,
    };
    snprintf(info->fix.id, sizeof(info->fix.id), "%sdrmfb", helper->dev->driver->name);
    info->var = (struct fb_var_screeninfo) {
        .xres = fb->width, .xres_virtual = fb->width,
        .yres = fb->height, .yres_virtual = fb->height,
        .bits_per_pixel = 32, .red = {16, 8, 0}, .green = {8, 8, 0}, .blue = {0, 8, 0},
        .width = (u32)-1, .height = (u32)-1,
    };
    rc = fb_alloc_cmap(&info->cmap, 256, 0);
    if (!rc) rc = register_framebuffer(info);
    if (rc) {
        fb_dealloc_cmap(&info->cmap);
        framebuffer_release(info);
        return rc;
    }
    helper->info = info;
    return 0;
}

static int fbdev_ttm_hotplug(struct drm_client_dev *client)
{
    struct drm_fb_helper *helper = container_of(client, struct drm_fb_helper, client);
    if (helper->info) return 0;
    int rc = drm_client_modeset_probe(client, 0, 0);
    if (rc) return rc;
    unsigned int width = 0, height = 0;
    struct drm_mode_set *set;
    for (set = client->modesets; set->crtc; ++set) {
        if (!set->mode) continue;
        if (set->mode->hdisplay > width) width = set->mode->hdisplay;
        if (set->mode->vdisplay > height) height = set->mode->vdisplay;
    }
    if (!width || !height) {
        pr_info("[drm] No active connector for %s fbdev\n", client->dev->driver->name);
        return 0;
    }
    struct drm_client_buffer *buf =
        drm_client_framebuffer_create(client, width, height, DRM_FORMAT_XRGB8888);
    if (IS_ERR(buf)) {
        pr_err("[drm] Client framebuffer creation failed (%ld)\n", PTR_ERR(buf));
        return PTR_ERR(buf);
    }
    for (set = client->modesets; set->crtc; ++set)
        if (set->mode) set->fb = buf->fb;
    rc = drm_client_modeset_commit(client);
    if (rc) {
        pr_err("[drm] Initial fbdev modeset failed (%d)\n", rc);
        goto discard;
    }

    /* Plane preparation selected the visible memory domain. Keep this exact
     * placement stable while a userspace master scans out another buffer. */
    struct ttm_buffer_object *bo = drm_gem_ttm_of_gem(buf->gem);
    rc = ttm_bo_reserve(bo, false, false, NULL);
    if (rc) {
        drm_atomic_helper_shutdown(client->dev);
        goto discard;
    }
    ttm_bo_pin(bo);
    ttm_bo_unreserve(bo);
    helper->buffer = buf;
    helper->fb = buf->fb;
    rc = fbdev_ttm_register(helper);
    if (!rc) return 0;
    pr_err("[drm] Failed to register TTM framebuffer (%d)\n", rc);
    drm_atomic_helper_shutdown(client->dev);
    fbdev_ttm_free_buffer(helper);
    buf = NULL;
discard:
    for (set = client->modesets; set->crtc; ++set) set->fb = NULL;
    drm_client_framebuffer_delete(buf);
    return rc;
}

static void fbdev_ttm_unregister(struct drm_client_dev *client)
{
    struct drm_fb_helper *helper = container_of(client, struct drm_fb_helper, client);
    client->dev->fb_helper = NULL;
    if (helper->info) unregister_framebuffer(helper->info);
    else {
        drm_client_release(client);
        kfree(helper);
    }
}

static const struct drm_client_funcs fbdev_ttm_funcs = {
    .owner = THIS_MODULE,
    .hotplug = fbdev_ttm_hotplug,
    .restore = fbdev_ttm_restore,
    .unregister = fbdev_ttm_unregister,
};

void drm_fbdev_ttm_setup(struct drm_device *dev, unsigned int preferred_bpp)
{
    if (!dev->registered || dev->fb_helper) return;
    struct drm_fb_helper *helper = kzalloc(sizeof(*helper), GFP_KERNEL);
    if (!helper) return;
    helper->dev = dev;
    helper->preferred_bpp = preferred_bpp;
    int rc = drm_client_init(dev, &helper->client, "fbdev", &fbdev_ttm_funcs);
    if (rc) {
        pr_err("[drm] Cannot initialize fbdev client (%d)\n", rc);
        kfree(helper);
        return;
    }
    dev->fb_helper = helper;
    drm_client_register(&helper->client);
}
EXPORT_SYMBOL(drm_fbdev_ttm_setup);
