/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_RECT_H
#define RELIEFNT_DRM_RECT_H
#include <linux/types.h>

struct drm_rect { int x1, y1, x2, y2; };
#define DRM_RECT_INIT(x, y, w, h) ((struct drm_rect){ (x), (y), (x) + (w), (y) + (h) })
static inline int drm_rect_width(const struct drm_rect *r) { return r->x2 - r->x1; }
static inline int drm_rect_height(const struct drm_rect *r) { return r->y2 - r->y1; }
static inline bool drm_rect_visible(const struct drm_rect *r)
{
    return r->x2 > r->x1 && r->y2 > r->y1;
}
static inline bool drm_rect_equals(const struct drm_rect *a, const struct drm_rect *b)
{
    return a->x1 == b->x1 && a->y1 == b->y1 && a->x2 == b->x2 && a->y2 == b->y2;
}
static inline bool drm_rect_overlap(const struct drm_rect *a, const struct drm_rect *b)
{
    return a->x1 < b->x2 && b->x1 < a->x2 && a->y1 < b->y2 && b->y1 < a->y2;
}
static inline void drm_rect_translate(struct drm_rect *r, int dx, int dy)
{
    r->x1 += dx; r->x2 += dx;
    r->y1 += dy; r->y2 += dy;
}
bool drm_rect_intersect(struct drm_rect *r, const struct drm_rect *clip);
bool drm_rect_clip_scaled(struct drm_rect *src, struct drm_rect *dst, const struct drm_rect *clip);
int drm_rect_calc_hscale(const struct drm_rect *src, const struct drm_rect *dst, int min, int max);
int drm_rect_calc_vscale(const struct drm_rect *src, const struct drm_rect *dst, int min, int max);
void drm_rect_rotate(struct drm_rect *r, int width, int height, unsigned int rotation);
void drm_rect_rotate_inv(struct drm_rect *r, int width, int height, unsigned int rotation);
#endif
