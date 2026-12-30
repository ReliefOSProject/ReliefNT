/* SPDX-License-Identifier: Apache-2.0 */
#include "kms.h"

static void vg_fb_destroy(struct drm_framebuffer *fb)
{
    drm_framebuffer_cleanup(fb);
    drm_gem_object_put(fb->obj[0]);
    kfree(fb);
}

struct drm_framebuffer *vg_fb_create(struct drm_device *dev, struct drm_file *file,
                                     const struct drm_mode_fb_cmd2 *cmd)
{
    static const struct drm_framebuffer_funcs funcs = {.destroy = vg_fb_destroy, .dirty = vg_dirty_fb};
    uint32_t pitch = cmd->pitches[0];
    if (cmd->offsets[0] || (pitch & 3))
        return ERR_PTR(-EINVAL);
    struct drm_gem_object *bo = drm_gem_object_lookup(file, cmd->handles[0]);
    const struct vg_resource *r = virtio_gpu_resource(bo);
    /* A PRIME attachment has pages but no host resource or implicit pixel
     * dimensions. ADDFB2 supplies the validated linear layout for scanout. */
    if (!r && bo && bo->import_attach &&
        (cmd->pixel_format == DRM_FORMAT_XRGB8888 || cmd->pixel_format == DRM_FORMAT_ARGB8888) &&
        pitch / 4 >= cmd->width && (u64)pitch * cmd->height <= bo->size) {
        u32 format = cmd->pixel_format == DRM_FORMAT_ARGB8888 ?
                     VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM : VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM;
        int rc = virtio_gpu_create_scanout(bo, pitch / 4, cmd->height, format);
        if (rc) {
            drm_gem_object_put(bo);
            return ERR_PTR(rc);
        }
        r = virtio_gpu_resource(bo);
    }
    if (!r || !r->attached) {
        drm_gem_object_put(bo);
        return ERR_PTR(-ENOENT);
    }
    if (cmd->width > r->width || cmd->height > r->height ||
        (!r->virgl && pitch != (uint64_t)r->width * 4) ||
        (r->virgl && r->format != VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM &&
         r->format != VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM) ||
        (!r->virgl && (uint64_t)pitch * cmd->height > bo->size)) {
        drm_gem_object_put(bo);
        return ERR_PTR(-EINVAL);
    }
    struct drm_framebuffer *fb = kzalloc(sizeof(*fb), GFP_KERNEL);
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
