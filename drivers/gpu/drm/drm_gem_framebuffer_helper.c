/* SPDX-License-Identifier: Apache-2.0 */
#include "drm_modeset.h"
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_damage_helper.h>
#include <linux/iosys-map.h>
#include <linux/dma-resv.h>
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

struct drm_framebuffer *drm_gem_fb_create_with_dirty(struct drm_device *dev, struct drm_file *file,
                                                      const struct drm_mode_fb_cmd2 *cmd)
{
    static const struct drm_framebuffer_funcs funcs = {
        .create_handle = drm_gem_fb_create_handle,
        .destroy = drm_gem_fb_destroy,
        .dirty = drm_atomic_helper_dirtyfb,
    };
    return drm_gem_fb_create_with_funcs(dev, file, cmd, &funcs);
}
EXPORT_SYMBOL_GPL(drm_gem_fb_create_with_dirty);

void drm_gem_fb_vunmap(struct drm_framebuffer *fb, struct iosys_map *map)
{
    for (unsigned int n = fb->format->num_planes; n; --n) {
        unsigned int i = n - 1;
        struct drm_gem_object *obj = fb->obj[i];
        if (iosys_map_is_null(&map[i])) continue;
        dma_resv_lock(obj->resv, NULL);
        if (obj->funcs->vunmap) obj->funcs->vunmap(obj, &map[i]);
        dma_resv_unlock(obj->resv);
        iosys_map_clear(&map[i]);
    }
}
EXPORT_SYMBOL(drm_gem_fb_vunmap);

int drm_gem_fb_vmap(struct drm_framebuffer *fb, struct iosys_map *map, struct iosys_map *data)
{
    for (unsigned int i = 0; i < fb->format->num_planes; ++i)
        iosys_map_clear(&map[i]);
    for (unsigned int i = 0; i < fb->format->num_planes; ++i) {
        struct drm_gem_object *obj = fb->obj[i];
        int rc = obj && obj->funcs->vmap ? dma_resv_lock(obj->resv, NULL) : -EOPNOTSUPP;
        if (!rc) {
            rc = obj->funcs->vmap(obj, &map[i]);
            dma_resv_unlock(obj->resv);
        }
        if (rc) {
            iosys_map_clear(&map[i]);
            drm_gem_fb_vunmap(fb, map);
            return rc;
        }
        if (data) {
            data[i] = map[i];
            iosys_map_incr(&data[i], fb->offsets[i]);
        }
    }
    return 0;
}
EXPORT_SYMBOL(drm_gem_fb_vmap);
