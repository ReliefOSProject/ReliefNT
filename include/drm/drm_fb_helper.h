/* SPDX-License-Identifier: Apache-2.0 */
#ifndef DRM_FB_HELPER_H
#define DRM_FB_HELPER_H
#include <drm/drm_client.h>
struct fb_info;
#include <linux/workqueue.h>
struct drm_fb_helper;
struct drm_clip_rect;
struct drm_fb_helper_surface_size {
    u32 fb_width, fb_height, surface_width, surface_height, surface_bpp, surface_depth;
};
struct drm_fb_helper_funcs {
    int (*fb_probe)(struct drm_fb_helper *helper, struct drm_fb_helper_surface_size *sizes);
    int (*fb_dirty)(struct drm_fb_helper *helper, struct drm_clip_rect *clip);
};
struct drm_fb_helper {
    struct drm_client_dev client;
    struct drm_client_buffer *buffer;
    struct drm_framebuffer *fb;
    struct drm_device *dev;
    const struct drm_fb_helper_funcs *funcs;
    struct fb_info *info;
    struct work_struct damage_work;
    u32 pseudo_palette[16];
    unsigned int preferred_bpp;
};
void drm_fb_helper_prepare(struct drm_device *dev, struct drm_fb_helper *helper,
                           unsigned int preferred_bpp, const struct drm_fb_helper_funcs *funcs);
int drm_fb_helper_init(struct drm_device *dev, struct drm_fb_helper *helper);
#endif
