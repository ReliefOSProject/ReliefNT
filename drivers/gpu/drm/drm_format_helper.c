/* SPDX-License-Identifier: Apache-2.0 */
#include <drm/drm_format_helper.h>
#include <linux/export.h>
#include <linux/errno.h>
#include <linux/slab.h>

void *drm_format_conv_state_reserve(struct drm_format_conv_state *state, size_t size, gfp_t flags)
{
    if (size <= state->tmp.size) return state->tmp.mem;
    if (state->tmp.preallocated) return NULL;
    void *line = kmalloc(size, flags);
    if (!line) return NULL;
    kfree(state->tmp.mem);
    state->tmp.mem = line;
    state->tmp.size = size;
    return line;
}
EXPORT_SYMBOL(drm_format_conv_state_reserve);

void drm_format_conv_state_release(struct drm_format_conv_state *state)
{
    if (!state->tmp.preallocated) kfree(state->tmp.mem);
    *state = (struct drm_format_conv_state){0};
}
EXPORT_SYMBOL(drm_format_conv_state_release);

unsigned int drm_fb_clip_offset(unsigned int pitch, const struct drm_format_info *format,
                                const struct drm_rect *clip)
{
    return clip->y1 * pitch + clip->x1 * format->cpp[0];
}
EXPORT_SYMBOL(drm_fb_clip_offset);

static u32 pack_rgb(u32 rgb, u32 format)
{
    u32 r = (rgb >> 16) & 255, g = (rgb >> 8) & 255, b = rgb & 255;
    switch (format) {
    case DRM_FORMAT_RGB565: return ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3);
    case DRM_FORMAT_XRGB1555: return ((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3);
    case DRM_FORMAT_XBGR8888: return (b << 16) | (g << 8) | r;
    case DRM_FORMAT_XRGB2101010:
        return (r << 22) | ((r >> 6) << 20) | (g << 12) | ((g >> 6) << 10) |
               (b << 2) | (b >> 6);
    default: return rgb;
    }
}

/* The source is the start of the image, the destination already points at
 * the first pixel of the clipped rectangle. Never overwrite stride padding. */
int drm_fb_blit(struct iosys_map *dst, const unsigned int *dst_pitch, u32 dst_format,
                const struct iosys_map *src, const struct drm_framebuffer *fb,
                const struct drm_rect *clip, struct drm_format_conv_state *state)
{
    const struct drm_format_info *fmt = drm_format_info(dst_format);
    bool convert = dst_format != fb->format->format;
    if (!fmt || (convert && (fb->format->format != DRM_FORMAT_XRGB8888 ||
        dst_format == DRM_FORMAT_BGRX8888 || dst_format == DRM_FORMAT_ARGB8888))) return -EINVAL;
    if (clip->x1 < 0 || clip->y1 < 0 || drm_rect_width(clip) <= 0 ||
        drm_rect_height(clip) <= 0 || (u32)clip->x2 > fb->width || (u32)clip->y2 > fb->height)
        return -EINVAL;
    size_t width = drm_rect_width(clip);
    size_t bytes = width * fmt->cpp[0], in = width * fb->format->cpp[0];
    size_t stride = dst_pitch && *dst_pitch ? *dst_pitch : bytes;
    if (stride < bytes) return -EINVAL;
    size_t off = drm_fb_clip_offset(fb->pitches[0], fb->format, clip);
    u8 *line = NULL;
    if (convert || src->is_iomem) {
        line = drm_format_conv_state_reserve(state, in, GFP_KERNEL);
        if (!line) return -ENOMEM;
    }
    for (int y = 0; y < drm_rect_height(clip); ++y, off += fb->pitches[0]) {
        if (line) iosys_map_memcpy_from(line, src, off, in);
        if (convert) {
            for (size_t x = 0; x < width; ++x) {
                u32 val = pack_rgb(((u32 *)line)[x], dst_format);
                __builtin_memcpy(line + x * fmt->cpp[0], &val, fmt->cpp[0]);
            }
        }
        iosys_map_memcpy_to(dst, y * stride, line ? line : (const u8 *)src->vaddr + off, bytes);
    }
    return 0;
}
EXPORT_SYMBOL(drm_fb_blit);
