/* SPDX-License-Identifier: Apache-2.0 */
#include "drm_internal.h"
#include <drm/drm_damage_helper.h>
#include <linux/export.h>
#include <linux/slab.h>

void drm_atomic_helper_damage_iter_init(struct drm_atomic_helper_damage_iter *iter,
                                        const struct drm_plane_state *old,
                                        const struct drm_plane_state *state)
{
    *iter = (struct drm_atomic_helper_damage_iter){0};
    if (!state->visible || !state->fb) return;
    iter->plane_src = (struct drm_rect) {
        state->src.x1 >> 16, state->src.y1 >> 16,
        (state->src.x2 + 65535) >> 16, (state->src.y2 + 65535) >> 16,
    };
    iter->clips = drm_plane_get_damage_clips(state);
    if (!iter->clips || !old || !old->visible ||
        __builtin_memcmp(&old->src, &state->src, sizeof(old->src))) {
        iter->full_update = true;
        return;
    }
    iter->num_clips = drm_plane_get_damage_clips_count(state);
}
EXPORT_SYMBOL(drm_atomic_helper_damage_iter_init);

bool drm_atomic_helper_damage_iter_next(struct drm_atomic_helper_damage_iter *iter,
                                        struct drm_rect *rect)
{
    if (iter->full_update) {
        iter->full_update = false;
        *rect = iter->plane_src;
        return true;
    }
    while (iter->curr_clip < iter->num_clips) {
        const struct drm_mode_rect *r = &iter->clips[iter->curr_clip++];
        *rect = (struct drm_rect){r->x1, r->y1, r->x2, r->y2};
        if (drm_rect_intersect(rect, &iter->plane_src)) return true;
    }
    return false;
}
EXPORT_SYMBOL(drm_atomic_helper_damage_iter_next);

static int commit_damage(struct drm_framebuffer *fb, struct drm_property_blob *damage,
                         struct drm_modeset_acquire_ctx *ctx)
{
    struct drm_atomic_state *state = drm_atomic_state_alloc(fb->dev);
    if (!state) return -ENOMEM;
    state->acquire_ctx = ctx;
    int rc = 0;
    bool changed = false;
    struct drm_plane *plane;
    drm_for_each_plane(plane, fb->dev) {
        if (!plane->state || plane->state->fb != fb) continue;
        struct drm_plane_state *ps = drm_atomic_get_plane_state(state, plane);
        if (IS_ERR(ps)) {
            rc = PTR_ERR(ps);
            break;
        }
        drm_property_replace_blob(&ps->fb_damage_clips, damage);
        changed = true;
    }
    if (!rc && changed) rc = drm_atomic_commit(state);
    drm_atomic_state_put(state);
    return rc;
}

int drm_atomic_helper_dirtyfb(struct drm_framebuffer *fb, struct drm_file *file, unsigned int flags,
                              unsigned int color, struct drm_clip_rect *clips, unsigned int count)
{
    (void)file;
    (void)color;
    struct drm_property_blob *damage = NULL;
    if (clips && count) {
        unsigned int step = flags & DRM_MODE_FB_DIRTY_ANNOTATE_COPY ? 2 : 1;
        count /= step;
        struct drm_mode_rect *rects = kcalloc(count, sizeof(*rects), GFP_KERNEL);
        if (!rects) return -ENOMEM;
        for (unsigned int i = 0; i < count; ++i, clips += step)
            rects[i] = (struct drm_mode_rect){clips->x1, clips->y1, clips->x2, clips->y2};
        damage = drm_property_create_blob(fb->dev, sizeof(*rects) * count, rects);
        kfree(rects);
        if (IS_ERR(damage)) return PTR_ERR(damage);
    }
    int ret;
    struct drm_modeset_acquire_ctx ctx;
    DRM_MODESET_LOCK_ALL_BEGIN(fb->dev, ctx, 0, ret)
        ret = commit_damage(fb, damage, &ctx);
    DRM_MODESET_LOCK_ALL_END(fb->dev, ctx, ret);
    drm_property_blob_put(damage);
    return ret;
}
EXPORT_SYMBOL(drm_atomic_helper_dirtyfb);
