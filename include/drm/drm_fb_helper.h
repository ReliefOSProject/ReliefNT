/* SPDX-License-Identifier: Apache-2.0 */
#ifndef DRM_FB_HELPER_H
#define DRM_FB_HELPER_H
#include <drm/drm_client.h>
struct fb_info;
struct drm_fb_helper_funcs;
struct drm_fb_helper {
    struct drm_client_dev client;
    struct drm_client_buffer *buffer;
    struct drm_framebuffer *fb;
    struct drm_device *dev;
    const struct drm_fb_helper_funcs *funcs;
    struct fb_info *info;
    u32 pseudo_palette[16];
    unsigned int preferred_bpp;
};
#endif
