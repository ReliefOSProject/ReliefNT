/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __DRM_EXEC_H__
#define __DRM_EXEC_H__
#include <linux/ww_mutex.h>

#define DRM_EXEC_INTERRUPTIBLE_WAIT (1u << 0)
#define DRM_EXEC_IGNORE_DUPLICATES (1u << 1)

struct drm_gem_object;
struct drm_exec {
    u32 flags;
    struct ww_acquire_ctx ticket;
    unsigned int num_objects, max_objects;
    struct drm_gem_object **objects;
    struct drm_gem_object *contended, *prelocked;
};

void drm_exec_init(struct drm_exec *exec, u32 flags, unsigned int nr);
void drm_exec_fini(struct drm_exec *exec);
bool drm_exec_cleanup(struct drm_exec *exec);
int drm_exec_lock_obj(struct drm_exec *exec, struct drm_gem_object *obj);
void drm_exec_unlock_obj(struct drm_exec *exec, struct drm_gem_object *obj);
int drm_exec_prepare_obj(struct drm_exec *exec, struct drm_gem_object *obj, unsigned int num_fences);
int drm_exec_prepare_array(struct drm_exec *exec, struct drm_gem_object **objects,
                           unsigned int count, unsigned int num_fences);
static inline struct drm_gem_object *drm_exec_obj(struct drm_exec *exec, unsigned long idx)
{
    return idx >= exec->num_objects ? NULL : exec->objects[idx];
}
static inline bool drm_exec_is_contended(struct drm_exec *exec) { return exec->contended != NULL; }

#define drm_exec_for_each_locked_object(e, i, o) \
    for ((i) = 0; ((o) = drm_exec_obj(e, i)); ++(i))
#define drm_exec_for_each_locked_object_reverse(e, i, o) \
    for ((i) = (e)->num_objects; (i)-- && ((o) = drm_exec_obj(e, i));)

/* A retry can originate inside a nested object walk. The local target
 * returns directly to the outer acquisition pass and keeps the ticket. */
#define __drm_retry_token(n) __drm_retry_label_##n
#define __drm_retry_label(n) __drm_retry_token(n)
#define __drm_lock_pass(e, label) label: \
    for (void *__attribute__((unused)) __retry_pass = &&label; drm_exec_cleanup(e); )
#define drm_exec_until_all_locked(e) __drm_lock_pass(e, __drm_retry_label(__COUNTER__))
#define drm_exec_retry_on_contention(e) do { \
    if (drm_exec_is_contended(e)) goto *__retry_pass; \
} while (0)
#endif
