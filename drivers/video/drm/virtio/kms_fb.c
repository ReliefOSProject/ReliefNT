/* SPDX-License-Identifier: Apache-2.0 */
#include "kms.h"

static void vg_fb_destroy(struct drm_framebuffer *fb)
{
    drm_gem_object_put(fb->obj[0]);
    drm_async_free(fb);
}

struct drm_framebuffer *vg_fb_create(struct drm_device *dev, struct drm_file *file,
                                     const struct drm_mode_fb_cmd2 *cmd)
{
    static const struct drm_framebuffer_funcs funcs = {.destroy = vg_fb_destroy};
    uint32_t pitch = cmd->pitches[0];
    if (cmd->offsets[0] || (pitch & 3))
        return ERR_PTR(-EINVAL);
    if (file->fb_count >= VG_MAX_RESOURCES)
        return ERR_PTR(-ENOSPC);
    struct drm_gem_object *bo = drm_gem_object_lookup(file, cmd->handles[0]);
    const struct vg_resource *r = drm_bo_virtio(bo);
    /* A PRIME attachment has pages but no host resource or implicit pixel
     * dimensions. ADDFB2 supplies the validated linear layout for scanout. */
    if (!r && bo && bo->import_attach && dev->driver->dumb_init &&
        (cmd->pixel_format == DRM_FORMAT_XRGB8888 || cmd->pixel_format == DRM_FORMAT_ARGB8888) &&
        pitch / 4 >= cmd->width && (u64)pitch * cmd->height <= bo->size) {
        int rc = dev->driver->dumb_init(bo, pitch / 4, cmd->height, 32, pitch);
        if (rc) {
            drm_gem_object_put(bo);
            return ERR_PTR(rc);
        }
        r = drm_bo_virtio(bo);
    }
    if (!r || !r->attached) {
        drm_gem_object_put(bo);
        return ERR_PTR(-ENOENT);
    }
    if (cmd->width > r->width || cmd->height > r->height ||
        (!r->virgl && pitch != (uint64_t)r->width * 4) ||
        (r->virgl && r->format != VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM &&
         r->format != VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM) ||
        (!r->virgl && (uint64_t)pitch * cmd->height > drm_bo_size(bo))) {
        drm_gem_object_put(bo);
        return ERR_PTR(-EINVAL);
    }
    struct drm_framebuffer *fb = drm_async_alloc(sizeof(*fb));
    if (!fb) {
        drm_gem_object_put(bo);
        return ERR_PTR(-ENOMEM);
    }
    *fb = (struct drm_framebuffer){.obj = {bo}};
    drm_helper_mode_fill_fb_struct(dev, fb, cmd);
    int ret = drm_framebuffer_init(dev, fb, &funcs);
    if (ret) {
        vg_fb_destroy(fb);
        return ERR_PTR(ret);
    }
    return fb;
}

/* A failed reset leaves the scanout reference pinned until DMA stops. */
int vg_remove_fb(struct drm_framebuffer *fb)
{
    struct vg_device *vg = to_vg(fb->dev);
    for (unsigned i = 0; i < vg->scanout_count; ++i) {
        if (vg->outputs[i].fb != fb)
            continue;
        if (vg_output_disable(vg, i))
            return -EIO;
        vg_output_unbind(vg, i);
    }
    return 0;
}
