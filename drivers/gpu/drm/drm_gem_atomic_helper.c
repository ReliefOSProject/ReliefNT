/* SPDX-License-Identifier: Apache-2.0 */
#include "drm_internal.h"
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <linux/dma-fence-chain.h>
#include <linux/export.h>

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
