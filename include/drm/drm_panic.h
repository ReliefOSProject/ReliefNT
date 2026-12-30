/* SPDX-License-Identifier: Apache-2.0 */
#ifndef DRM_PANIC_H
#define DRM_PANIC_H
#include <drm/drm_framebuffer.h>
#include <linux/iosys-map.h>

struct drm_scanout_buffer {
    const struct drm_format_info *format;
    struct iosys_map map[DRM_FORMAT_MAX_PLANES];
    unsigned int width, height, pitch[DRM_FORMAT_MAX_PLANES];
    void (*set_pixel)(struct drm_scanout_buffer *sb, unsigned int x, unsigned int y, u32 color);
};

bool drm_panic_is_enabled(struct drm_device *dev);
#endif
