/* SPDX-License-Identifier: Apache-2.0 */
#ifndef DRM_DAMAGE_HELPER_H
#define DRM_DAMAGE_HELPER_H
#include <drm/drm_framebuffer.h>
#include <drm/drm_plane.h>
struct drm_atomic_helper_damage_iter {
    struct drm_rect plane_src;
    const struct drm_mode_rect *clips;
    unsigned int num_clips, curr_clip;
    bool full_update;
};
void drm_atomic_helper_damage_iter_init(struct drm_atomic_helper_damage_iter *iter,
                                        const struct drm_plane_state *old,
                                        const struct drm_plane_state *state);
bool drm_atomic_helper_damage_iter_next(struct drm_atomic_helper_damage_iter *iter,
                                        struct drm_rect *rect);
#define drm_atomic_for_each_plane_damage(iter, rect) \
    while (drm_atomic_helper_damage_iter_next((iter), (rect)))
int drm_atomic_helper_dirtyfb(struct drm_framebuffer *fb, struct drm_file *file, unsigned int flags,
                              unsigned int color, struct drm_clip_rect *clips, unsigned int count);
#endif
