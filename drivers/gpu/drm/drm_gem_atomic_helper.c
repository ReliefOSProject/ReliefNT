/* SPDX-License-Identifier: Apache-2.0 */
#include "drm_internal.h"
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <linux/dma-fence-chain.h>
#include <linux/export.h>
#include <linux/slab.h>
#include <drm/drm_atomic_state_helper.h>

struct drm_gem_object *drm_gem_fb_get_obj(struct drm_framebuffer *fb, unsigned int plane)
{
    return plane < DRM_FORMAT_MAX_PLANES ? fb->obj[plane] : NULL;
}
EXPORT_SYMBOL_GPL(drm_gem_fb_get_obj);

/** @brief Snapshot producer dependencies before publishing a scanout.
 * An explicit fence replaces implicit writers but never kernel relocation. */
int drm_gem_plane_helper_prepare_fb(struct drm_plane *plane, struct drm_plane_state *state)
{
    (void)plane;
    if (!state->fb) return 0;
    struct dma_fence *wait = dma_fence_get(state->fence);
    enum dma_resv_usage usage = wait ? DMA_RESV_USAGE_KERNEL : DMA_RESV_USAGE_WRITE;
    int ret = 0;
    for (unsigned int i = 0; i < state->fb->format->num_planes; ++i) {
        struct drm_gem_object *obj = drm_gem_fb_get_obj(state->fb, i);
        if (!obj) {
            ret = -EINVAL;
            break;
        }
        struct dma_fence *dependency;
        ret = dma_resv_get_singleton(obj->resv, usage, &dependency);
        if (ret) break;
        if (!dependency) continue;
        if (!wait) {
            wait = dependency;
            continue;
        }
        struct dma_fence_chain *chain = dma_fence_chain_alloc();
        if (!chain) {
            dma_fence_put(dependency);
            ret = -ENOMEM;
            break;
        }
        dma_fence_chain_init(chain, wait, dependency, 1);
        wait = &chain->base;
    }
    if (ret) {
        dma_fence_put(wait);
        return ret;
    }
    dma_fence_put(state->fence);
    state->fence = wait;
    return 0;
}
EXPORT_SYMBOL_GPL(drm_gem_plane_helper_prepare_fb);

void drm_gem_reset_shadow_plane(struct drm_plane *plane)
{
    if (plane->state) plane->funcs->atomic_destroy_state(plane, plane->state);
    struct drm_shadow_plane_state *s = kzalloc(sizeof(*s), GFP_KERNEL);
    __drm_atomic_helper_plane_reset(plane, s ? &s->base : NULL);
}
EXPORT_SYMBOL(drm_gem_reset_shadow_plane);

struct drm_plane_state *drm_gem_duplicate_shadow_plane_state(struct drm_plane *plane)
{
    if (!plane->state) return NULL;
    struct drm_shadow_plane_state *s = kzalloc(sizeof(*s), GFP_KERNEL);
    if (!s) return NULL;
    __drm_atomic_helper_plane_duplicate_state(plane, &s->base);
    return &s->base;
}
EXPORT_SYMBOL(drm_gem_duplicate_shadow_plane_state);

void drm_gem_destroy_shadow_plane_state(struct drm_plane *plane, struct drm_plane_state *ps)
{
    struct drm_shadow_plane_state *s = to_drm_shadow_plane_state(ps);
    drm_gem_end_shadow_fb_access(plane, ps);
    drm_format_conv_state_release(&s->fmtcnv_state);
    __drm_atomic_helper_plane_destroy_state(ps);
    kfree(s);
}
EXPORT_SYMBOL(drm_gem_destroy_shadow_plane_state);

int drm_gem_begin_shadow_fb_access(struct drm_plane *plane, struct drm_plane_state *ps)
{
    (void)plane;
    struct drm_shadow_plane_state *s = to_drm_shadow_plane_state(ps);
    return ps->fb ? drm_gem_fb_vmap(ps->fb, s->map, s->data) : 0;
}
EXPORT_SYMBOL(drm_gem_begin_shadow_fb_access);

void drm_gem_end_shadow_fb_access(struct drm_plane *plane, struct drm_plane_state *ps)
{
    (void)plane;
    struct drm_shadow_plane_state *s = to_drm_shadow_plane_state(ps);
    if (ps->fb) drm_gem_fb_vunmap(ps->fb, s->map);
}
EXPORT_SYMBOL(drm_gem_end_shadow_fb_access);
