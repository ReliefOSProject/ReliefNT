/* SPDX-License-Identifier: Apache-2.0 */
#ifndef DRM_MODESET_LOCK_H_
#define DRM_MODESET_LOCK_H_

#include <linux/errno.h>
#include <linux/list.h>
#include <linux/ww_mutex.h>

struct drm_device;
struct drm_modeset_lock {
    struct ww_mutex mutex;
    struct list_head head;
};

struct drm_modeset_acquire_ctx {
    struct ww_acquire_ctx ww_ctx;
    struct drm_modeset_lock *contended;
    struct list_head locked;
    bool trylock_only, interruptible;
};

#define DRM_MODESET_ACQUIRE_INTERRUPTIBLE (1u << 0)

void drm_modeset_acquire_init(struct drm_modeset_acquire_ctx *ctx, u32 flags);
void drm_modeset_acquire_fini(struct drm_modeset_acquire_ctx *ctx);
void drm_modeset_drop_locks(struct drm_modeset_acquire_ctx *ctx);
int drm_modeset_backoff(struct drm_modeset_acquire_ctx *ctx);
void drm_modeset_lock_init(struct drm_modeset_lock *lock);
int drm_modeset_lock(struct drm_modeset_lock *lock, struct drm_modeset_acquire_ctx *ctx);
int drm_modeset_lock_single_interruptible(struct drm_modeset_lock *lock);
void drm_modeset_unlock(struct drm_modeset_lock *lock);
int drm_modeset_lock_all_ctx(struct drm_device *dev, struct drm_modeset_acquire_ctx *ctx);
void drm_modeset_lock_all(struct drm_device *dev);
void drm_modeset_unlock_all(struct drm_device *dev);

static inline void drm_modeset_lock_fini(struct drm_modeset_lock *lock)
{
    ww_mutex_destroy(&lock->mutex);
}

static inline bool drm_modeset_is_locked(struct drm_modeset_lock *lock)
{
    return ww_mutex_is_locked(&lock->mutex);
}

/* On a deadlock the protected block must be repeatable. The slow path
 * reacquires the contended lock before restarting the entire operation. */
#define DRM_MODESET_LOCK_ALL_BEGIN(dev, ctx, flags, ret) \
    do { \
        bool __legacy = !drm_drv_uses_atomic_modeset(dev); \
        if (__legacy) mutex_lock(&(dev)->mode_config.mutex); \
        drm_modeset_acquire_init(&(ctx), (flags)); \
        for (;;) { \
            (ret) = drm_modeset_lock_all_ctx((dev), &(ctx)); \
            if ((ret)) goto modeset_lock_fail;

#define DRM_MODESET_LOCK_ALL_END(dev, ctx, ret) \
modeset_lock_fail: \
            if ((ret) != -EDEADLK) break; \
            (ret) = drm_modeset_backoff(&(ctx)); \
            if ((ret)) break; \
        } \
        drm_modeset_drop_locks(&(ctx)); \
        drm_modeset_acquire_fini(&(ctx)); \
        if (__legacy) mutex_unlock(&(dev)->mode_config.mutex); \
    } while (0)

#endif
