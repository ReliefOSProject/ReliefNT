/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/export.h>
#include "drm_internal.h"
#include <drm/drm_rect.h>

/** @brief Intersect half-open pixel bounds in place. */
bool drm_rect_intersect(struct drm_rect *r, const struct drm_rect *clip)
{
    if (r->x1 < clip->x1) r->x1 = clip->x1;
    if (r->y1 < clip->y1) r->y1 = clip->y1;
    if (r->x2 > clip->x2) r->x2 = clip->x2;
    if (r->y2 > clip->y2) r->y2 = clip->y2;
    return drm_rect_visible(r);
}
EXPORT_SYMBOL(drm_rect_intersect);

/* Round away from unity for hardware limits. Source dimensions are 16.16. */
static int scale(int64_t src, int64_t dst, int min, int max)
{
    if (src < 0 || dst < 0) return -EINVAL;
    if (!dst) return 0;
    int64_t ratio = src / dst;
    if (src > (dst << 16) && src % dst) ++ratio;
    return ratio < min || ratio > max ? -ERANGE : (int)ratio;
}

int drm_rect_calc_hscale(const struct drm_rect *src, const struct drm_rect *dst, int min, int max)
{
    return scale((int64_t)src->x2 - src->x1, (int64_t)dst->x2 - dst->x1, min, max);
}
EXPORT_SYMBOL(drm_rect_calc_hscale);

int drm_rect_calc_vscale(const struct drm_rect *src, const struct drm_rect *dst, int min, int max)
{
    return scale((int64_t)src->y2 - src->y1, (int64_t)dst->y2 - dst->y1, min, max);
}
EXPORT_SYMBOL(drm_rect_calc_vscale);

/* Clip the near and far edges successively, rounding the remaining source
 * length towards unity. Widen differences before clipping INT_MIN positions. */
static void clip_axis(int *s1, int *s2, int *d1, int *d2, int low, int high)
{
    for (int end = 0; end < 2; ++end) {
        int64_t cut = end ? (int64_t)*d2 - high : (int64_t)low - *d1;
        int64_t dst = (int64_t)*d2 - *d1, src = (int64_t)*s2 - *s1;
        if (cut <= 0 || dst <= 0 || src < 0) continue;
        if (cut > dst) cut = dst;
        uint64_t scaled = (uint64_t)src * (dst - cut);
        int64_t keep = scaled / dst;
        if (src < (dst << 16) && scaled % dst) ++keep;
        if (end) {
            *s2 = *s1 + keep;
            *d2 = *d2 - cut;
        } else {
            *s1 = *s2 - keep;
            *d1 = *d1 + cut;
        }
    }
}

bool drm_rect_clip_scaled(struct drm_rect *src, struct drm_rect *dst, const struct drm_rect *clip)
{
    clip_axis(&src->x1, &src->x2, &dst->x1, &dst->x2, clip->x1, clip->x2);
    clip_axis(&src->y1, &src->y2, &dst->y1, &dst->y2, clip->y1, clip->y2);
    return drm_rect_visible(dst);
}
EXPORT_SYMBOL(drm_rect_clip_scaled);

static void reflect(struct drm_rect *r, int w, int h, unsigned int flags)
{
    struct drm_rect before = *r;
    if (flags & DRM_MODE_REFLECT_X) { r->x1 = w - before.x2; r->x2 = w - before.x1; }
    if (flags & DRM_MODE_REFLECT_Y) { r->y1 = h - before.y2; r->y2 = h - before.y1; }
}

/** @brief Reflect in framebuffer coordinates, then rotate counterclockwise. */
void drm_rect_rotate(struct drm_rect *r, int w, int h, unsigned int rotation)
{
    reflect(r, w, h, rotation);
    if (rotation & DRM_MODE_ROTATE_180) {
        reflect(r, w, h, DRM_MODE_REFLECT_X | DRM_MODE_REFLECT_Y);
    } else if (rotation & (DRM_MODE_ROTATE_90 | DRM_MODE_ROTATE_270)) {
        *r = (struct drm_rect){ r->y1, r->x1, r->y2, r->x2 };
        reflect(r, h, w, rotation & DRM_MODE_ROTATE_90 ? DRM_MODE_REFLECT_Y : DRM_MODE_REFLECT_X);
    }
}
EXPORT_SYMBOL(drm_rect_rotate);

void drm_rect_rotate_inv(struct drm_rect *r, int w, int h, unsigned int rotation)
{
    if (rotation & (DRM_MODE_ROTATE_90 | DRM_MODE_ROTATE_270))
        drm_rect_rotate(r, h, w, rotation & DRM_MODE_ROTATE_90 ? DRM_MODE_ROTATE_270 : DRM_MODE_ROTATE_90);
    else if (rotation & DRM_MODE_ROTATE_180)
        drm_rect_rotate(r, w, h, DRM_MODE_ROTATE_180);
    reflect(r, w, h, rotation);
}
EXPORT_SYMBOL(drm_rect_rotate_inv);
