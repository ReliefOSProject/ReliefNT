/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __I915_GEM_OBJECT_H__
#define __I915_GEM_OBJECT_H__
#include <drm/drm_gem.h>

struct drm_i915_gem_object {
    struct drm_gem_object base;
    void *vaddr;
    dma_addr_t dma_addr;
};

static inline struct drm_i915_gem_object *to_intel_bo(struct drm_gem_object *obj)
{
    return container_of(obj, struct drm_i915_gem_object, base);
}
struct drm_mode_create_dumb;
int i915_gem_create_dumb(struct drm_file *file, struct drm_device *dev,
                          struct drm_mode_create_dumb *args);
#endif
