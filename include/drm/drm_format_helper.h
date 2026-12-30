/* SPDX-License-Identifier: Apache-2.0 */
#ifndef DRM_FORMAT_HELPER_H
#define DRM_FORMAT_HELPER_H
#include <drm/drm_framebuffer.h>
#include <drm/drm_rect.h>
#include <linux/iosys-map.h>

struct drm_format_conv_state {
    struct {
        void *mem;
        size_t size;
        bool preallocated;
    } tmp;
};
void *drm_format_conv_state_reserve(struct drm_format_conv_state *state, size_t size, gfp_t flags);
void drm_format_conv_state_release(struct drm_format_conv_state *state);
unsigned int drm_fb_clip_offset(unsigned int pitch, const struct drm_format_info *format,
                                const struct drm_rect *clip);
int drm_fb_blit(struct iosys_map *dst, const unsigned int *dst_pitch, u32 dst_format,
                const struct iosys_map *src, const struct drm_framebuffer *fb,
                const struct drm_rect *clip, struct drm_format_conv_state *state);
#endif
