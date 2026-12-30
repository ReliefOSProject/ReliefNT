/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/export.h>
#include <linux/slab.h>
#include "drm_internal.h"

static DEFINE_WW_CLASS(crtc_ww_class);

void drm_modeset_lock_init(struct drm_modeset_lock *lock)
{
    ww_mutex_init(&lock->mutex, &crtc_ww_class);
    INIT_LIST_HEAD(&lock->head);
}
EXPORT_SYMBOL(drm_modeset_lock_init);

void drm_modeset_acquire_init(struct drm_modeset_acquire_ctx *ctx, u32 flags)
{
    *ctx = (struct drm_modeset_acquire_ctx){
        .interruptible = !!(flags & DRM_MODESET_ACQUIRE_INTERRUPTIBLE),
    };
    INIT_LIST_HEAD(&ctx->locked);
    ww_acquire_init(&ctx->ww_ctx, &crtc_ww_class);
}
EXPORT_SYMBOL(drm_modeset_acquire_init);

void drm_modeset_acquire_fini(struct drm_modeset_acquire_ctx *ctx)
{
    ww_acquire_fini(&ctx->ww_ctx);
}
EXPORT_SYMBOL(drm_modeset_acquire_fini);

/** @brief Take one modeset lock, recording successful acquisitions for unwind. */
int drm_modeset_lock(struct drm_modeset_lock *lock, struct drm_modeset_acquire_ctx *ctx)
{
    if (!ctx) return ww_mutex_lock(&lock->mutex, NULL);
    if (ctx->trylock_only) return ww_mutex_trylock(&lock->mutex, NULL) ? 0 : -EBUSY;
    int ret = ctx->interruptible ? ww_mutex_lock_interruptible(&lock->mutex, &ctx->ww_ctx) :
                                   ww_mutex_lock(&lock->mutex, &ctx->ww_ctx);
    switch (ret) {
    case 0:
        list_add(&lock->head, &ctx->locked);
        break;
    case -EALREADY:
        return 0;
    case -EDEADLK:
        ctx->contended = lock;
        break;
    }
    return ret;
}
EXPORT_SYMBOL(drm_modeset_lock);

int drm_modeset_lock_single_interruptible(struct drm_modeset_lock *lock)
{
    return ww_mutex_lock_interruptible(&lock->mutex, NULL);
}
EXPORT_SYMBOL(drm_modeset_lock_single_interruptible);

void drm_modeset_unlock(struct drm_modeset_lock *lock)
{
    list_del_init(&lock->head);
    ww_mutex_unlock(&lock->mutex);
}
EXPORT_SYMBOL(drm_modeset_unlock);

void drm_modeset_drop_locks(struct drm_modeset_acquire_ctx *ctx)
{
    while (!list_empty(&ctx->locked)) {
        struct drm_modeset_lock *last = list_first_entry(&ctx->locked, struct drm_modeset_lock, head);
        drm_modeset_unlock(last);
    }
}
EXPORT_SYMBOL(drm_modeset_drop_locks);

/** @brief Break a wound/wait cycle while retaining the original transaction age. */
int drm_modeset_backoff(struct drm_modeset_acquire_ctx *ctx)
{
    struct drm_modeset_lock *lock = ctx->contended;
    if (!lock) return -EINVAL;
    ctx->contended = NULL;
    drm_modeset_drop_locks(ctx);
    if (ctx->interruptible) {
        int ret = ww_mutex_lock_slow_interruptible(&lock->mutex, &ctx->ww_ctx);
        if (ret) return ret;
    } else {
        ww_mutex_lock_slow(&lock->mutex, &ctx->ww_ctx);
    }
    list_add(&lock->head, &ctx->locked);
    return 0;
}
EXPORT_SYMBOL(drm_modeset_backoff);

int drm_modeset_lock_all_ctx(struct drm_device *dev, struct drm_modeset_acquire_ctx *ctx)
{
    struct drm_crtc *crtc;
    struct drm_plane *plane;
    int ret = drm_modeset_lock(&dev->mode_config.connection_mutex, ctx);
    if (ret) return ret;
    drm_for_each_crtc(crtc, dev) {
        ret = drm_modeset_lock(&crtc->mutex, ctx);
        if (ret) return ret;
    }
    drm_for_each_plane(plane, dev) {
        ret = drm_modeset_lock(&plane->mutex, ctx);
        if (ret) return ret;
    }
    struct drm_private_obj *obj;
    drm_for_each_privobj(obj, dev) {
        ret = drm_modeset_lock(&obj->lock, ctx);
        if (ret) return ret;
    }
    return 0;
}
EXPORT_SYMBOL(drm_modeset_lock_all_ctx);

void drm_modeset_lock_all(struct drm_device *dev)
{
    struct drm_modeset_acquire_ctx *ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
    if (!ctx) return;
    mutex_lock(&dev->mode_config.mutex);
    drm_modeset_acquire_init(ctx, 0);
    int ret;
    while ((ret = drm_modeset_lock_all_ctx(dev, ctx)) == -EDEADLK) {
        ret = drm_modeset_backoff(ctx);
        if (ret) break;
    }
    if (!ret) {
        dev->mode_config.acquire_ctx = ctx;
        return;
    }
    drm_modeset_drop_locks(ctx);
    drm_modeset_acquire_fini(ctx);
    mutex_unlock(&dev->mode_config.mutex);
    kfree(ctx);
}
EXPORT_SYMBOL(drm_modeset_lock_all);

void drm_modeset_unlock_all(struct drm_device *dev)
{
    struct drm_modeset_acquire_ctx *ctx = dev->mode_config.acquire_ctx;
    if (!ctx) return;
    dev->mode_config.acquire_ctx = NULL;
    drm_modeset_drop_locks(ctx);
    drm_modeset_acquire_fini(ctx);
    mutex_unlock(&dev->mode_config.mutex);
    kfree(ctx);
}
EXPORT_SYMBOL(drm_modeset_unlock_all);
