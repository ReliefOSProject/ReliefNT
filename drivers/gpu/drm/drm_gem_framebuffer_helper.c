/* SPDX-License-Identifier: Apache-2.0 */
#include "drm_modeset.h"
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_gem.h>
#include <linux/err.h>
#include <linux/export.h>
#include <linux/slab.h>

void drm_gem_fb_destroy(struct drm_framebuffer *fb)
{
    drm_framebuffer_cleanup(fb);
    for (unsigned int i = 0; i < fb->format->num_planes; ++i) drm_gem_object_put(fb->obj[i]);
    kfree(fb);
}
EXPORT_SYMBOL(drm_gem_fb_destroy);

int drm_gem_fb_create_handle(struct drm_framebuffer *fb, struct drm_file *file, u32 *handle)
{
    return drm_gem_handle_create(file, fb->obj[0], handle);
}
EXPORT_SYMBOL(drm_gem_fb_create_handle);

/** @brief Check each plane's last visible byte before publishing a GEM framebuffer. */
int drm_gem_fb_init_with_funcs(struct drm_device *dev, struct drm_framebuffer *fb,
                                struct drm_file *file, const struct drm_mode_fb_cmd2 *cmd,
                                const struct drm_framebuffer_funcs *funcs)
{
    const struct drm_format_info *fmt = drm_format_info(cmd->pixel_format);
    if (!fmt || !cmd->width || !cmd->height) return -EINVAL;
    unsigned int n = 0;
    int ret;
    while (n < fmt->num_planes) {
        struct drm_gem_object *obj = drm_gem_object_lookup(file, cmd->handles[n]);
        if (!obj) {
            ret = -ENOENT;
            goto undo;
        }
        u64 row = (u64)cmd->width * fmt->cpp[n];
        u64 offset = (u64)(cmd->height - 1) * cmd->pitches[n] + cmd->offsets[n];
        if (obj->dev != dev || row > cmd->pitches[n] || offset > obj->size ||
            row > obj->size - offset) {
            drm_gem_object_put(obj);
            ret = -EINVAL;
            goto undo;
        }
        fb->obj[n++] = obj;
    }
    drm_helper_mode_fill_fb_struct(dev, fb, cmd);
    ret = drm_framebuffer_init(dev, fb, funcs);
    if (!ret) return 0;
undo:
    while (n) {
        drm_gem_object_put(fb->obj[--n]);
        fb->obj[n] = NULL;
    }
    return ret;
}
EXPORT_SYMBOL(drm_gem_fb_init_with_funcs);

struct drm_framebuffer *drm_gem_fb_create_with_funcs(struct drm_device *dev,
                                                      struct drm_file *file,
                                                      const struct drm_mode_fb_cmd2 *cmd,
                                                      const struct drm_framebuffer_funcs *funcs)
{
    struct drm_framebuffer *fb = kzalloc(sizeof(*fb), GFP_KERNEL);
    if (!fb) return ERR_PTR(-ENOMEM);
    int rc = drm_gem_fb_init_with_funcs(dev, fb, file, cmd, funcs);
    if (!rc) return fb;
    kfree(fb);
    return ERR_PTR(rc);
}
EXPORT_SYMBOL(drm_gem_fb_create_with_funcs);

struct drm_framebuffer *drm_gem_fb_create(struct drm_device *dev, struct drm_file *file,
                                            const struct drm_mode_fb_cmd2 *cmd)
{
    static const struct drm_framebuffer_funcs funcs = {
        .destroy = drm_gem_fb_destroy, .create_handle = drm_gem_fb_create_handle,
    };
    return drm_gem_fb_create_with_funcs(dev, file, cmd, &funcs);
}
EXPORT_SYMBOL(drm_gem_fb_create);
