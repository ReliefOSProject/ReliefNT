/* SPDX-License-Identifier: Apache-2.0 */
#include "drm_internal.h"
#include <linux/export.h>
#include <linux/err.h>

/** @brief A universal cursor uses an internal ARGB framebuffer, never a user FB ID. */
static int drm_mode_cursor_universal(struct drm_crtc *crtc, const struct drm_mode_cursor2 *arg,
                                     struct drm_file *file, struct drm_modeset_acquire_ctx *ctx)
{
    struct drm_plane *plane = crtc->cursor;
    struct drm_framebuffer *fb = NULL;
    s32 old_hot_x = plane->state ? plane->state->hotspot_x : 0;
    s32 old_hot_y = plane->state ? plane->state->hotspot_y : 0;
    if (arg->flags & DRM_MODE_CURSOR_BO) {
        if (arg->handle) {
            struct drm_mode_fb_cmd2 cmd = {
                .width = arg->width, .height = arg->height, .pixel_format = DRM_FORMAT_ARGB8888,
                .handles = {arg->handle}, .pitches = {arg->width * 4},
            };
            fb = drm_internal_framebuffer_create(crtc->dev, &cmd, file);
            if (IS_ERR(fb)) return PTR_ERR(fb);
            if (plane->state && plane->hotspot_x_property) plane->state->hotspot_x = arg->hot_x;
            if (plane->state && plane->hotspot_y_property) plane->state->hotspot_y = arg->hot_y;
        }
    } else {
        fb = plane->state ? plane->state->fb : plane->fb;
        if (fb) drm_framebuffer_get(fb);
    }
    int x = arg->flags & DRM_MODE_CURSOR_MOVE ? arg->x : crtc->cursor_x;
    int y = arg->flags & DRM_MODE_CURSOR_MOVE ? arg->y : crtc->cursor_y;
    int ret = -EOPNOTSUPP;
    if (fb) {
        if (plane->funcs->update_plane)
            ret = plane->funcs->update_plane(plane, crtc, fb, x, y, fb->width, fb->height,
                                             0, 0, fb->width << 16, fb->height << 16, ctx);
        drm_framebuffer_put(fb);
    } else if (plane->funcs->disable_plane) {
        ret = plane->funcs->disable_plane(plane, ctx);
    }
    if (ret && plane->state) {
        plane->state->hotspot_x = old_hot_x;
        plane->state->hotspot_y = old_hot_y;
    }
    if (!ret && (arg->flags & DRM_MODE_CURSOR_MOVE)) {
        crtc->cursor_x = x;
        crtc->cursor_y = y;
    }
    return ret;
}

static int drm_mode_cursor_common(struct drm_device *dev, const struct drm_mode_cursor2 *arg,
                                  struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_MODESET)) return -EOPNOTSUPP;
    if (!arg->flags || arg->flags & ~DRM_MODE_CURSOR_FLAGS) return -EINVAL;
    struct drm_crtc *crtc = drm_crtc_find(dev, file, arg->crtc_id);
    if (!crtc) return -ENOENT;
    if (crtc->cursor && !drm_lease_held(file, crtc->cursor->base.id)) return -EACCES;
    if (crtc->cursor) {
        struct drm_modeset_acquire_ctx ctx;
        int ret;
        DRM_MODESET_LOCK_ALL_BEGIN(dev, ctx, DRM_MODESET_ACQUIRE_INTERRUPTIBLE, ret);
        ret = drm_mode_cursor_universal(crtc, arg, file, &ctx);
        DRM_MODESET_LOCK_ALL_END(dev, ctx, ret);
        return ret;
    }
    const struct drm_crtc_funcs *ops = crtc->funcs;
    int ret = 0;
    if (arg->flags & DRM_MODE_CURSOR_BO) {
        if (ops->cursor_set2)
            ret = ops->cursor_set2(crtc, file, arg->handle, arg->width, arg->height,
                                   arg->hot_x, arg->hot_y);
        else if (ops->cursor_set)
            ret = ops->cursor_set(crtc, file, arg->handle, arg->width, arg->height);
        else
            return -ENXIO;
    }
    if (arg->flags & DRM_MODE_CURSOR_MOVE)
        ret = ops->cursor_move ? ops->cursor_move(crtc, arg->x, arg->y) : -EFAULT;
    return ret;
}

int drm_mode_cursor_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    struct drm_mode_cursor2 args = {0};
    __builtin_memcpy(&args, data, sizeof(struct drm_mode_cursor));
    return drm_mode_cursor_common(dev, &args, file);
}

int drm_mode_cursor2_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    return drm_mode_cursor_common(dev, data, file);
}

void drm_plane_enable_fb_damage_clips(struct drm_plane *plane)
{
    drm_object_attach_property(&plane->base, plane->dev->mode_config.prop_fb_damage_clips, 0);
}
EXPORT_SYMBOL(drm_plane_enable_fb_damage_clips);

unsigned int drm_plane_get_damage_clips_count(const struct drm_plane_state *state)
{
    return state->fb_damage_clips ? state->fb_damage_clips->length / sizeof(struct drm_mode_rect) : 0;
}
EXPORT_SYMBOL(drm_plane_get_damage_clips_count);

struct drm_mode_rect *drm_plane_get_damage_clips(const struct drm_plane_state *state)
{
    return state->fb_damage_clips ? state->fb_damage_clips->data : NULL;
}
EXPORT_SYMBOL(drm_plane_get_damage_clips);
