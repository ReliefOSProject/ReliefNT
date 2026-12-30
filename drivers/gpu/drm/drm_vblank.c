/* SPDX-License-Identifier: Apache-2.0 */
#include "drm_internal.h"
#include <drm/drm_managed.h>
#include <linux/export.h>
#include <linux/compiler.h>
#include <linux/slab.h>

struct drm_crtc *drm_crtc_from_index(struct drm_device *dev, int idx)
{
    struct drm_crtc *crtc;
    drm_for_each_crtc(crtc, dev)
        if (crtc->index == (unsigned int)idx) return crtc;
    return NULL;
}
EXPORT_SYMBOL(drm_crtc_from_index);

bool drm_dev_has_vblank(const struct drm_device *dev)
{
    return dev->num_crtcs != 0;
}
EXPORT_SYMBOL(drm_dev_has_vblank);

struct drm_vblank_crtc *drm_crtc_vblank_crtc(struct drm_crtc *crtc)
{
    return crtc && crtc->index < crtc->dev->num_crtcs ? &crtc->dev->vblank[crtc->index] : NULL;
}
EXPORT_SYMBOL(drm_crtc_vblank_crtc);

wait_queue_head_t *drm_crtc_vblank_waitqueue(struct drm_crtc *crtc)
{
    return &drm_crtc_vblank_crtc(crtc)->queue;
}
EXPORT_SYMBOL(drm_crtc_vblank_waitqueue);

u64 drm_crtc_vblank_count(struct drm_crtc *crtc)
{
    struct drm_vblank_crtc *v = drm_crtc_vblank_crtc(crtc);
    return v ? atomic64_read_acquire(&v->count) : 0;
}
EXPORT_SYMBOL(drm_crtc_vblank_count);

u64 drm_crtc_vblank_count_and_time(struct drm_crtc *crtc, ktime_t *vblanktime)
{
    struct drm_vblank_crtc *v = drm_crtc_vblank_crtc(crtc);
    if (!v) {
        *vblanktime = ktime_get();
        return 0;
    }
    unsigned seq;
    u64 count;
    do {
        seq = read_seqbegin(&v->seqlock);
        count = atomic64_read(&v->count);
        *vblanktime = v->time;
    } while (read_seqretry(&v->seqlock, seq));
    return count;
}
EXPORT_SYMBOL(drm_crtc_vblank_count_and_time);

/* Serialize counter wrap and timestamp sampling under vbl_lock. A mode
 * transition establishes a new hardware baseline without resetting userspace. */
static void advance(struct drm_crtc *crtc, struct drm_vblank_crtc *v, bool irq, bool reset)
{
    const struct drm_crtc_funcs *ops = crtc->funcs;
    int error = 20000;
    ktime_t now;
    if (!ops->get_vblank_timestamp || !ops->get_vblank_timestamp(crtc, &error, &now, irq))
        now = ktime_get();
    u32 mask = v->max_vblank_count ? v->max_vblank_count : crtc->dev->max_vblank_count;
    u64 frames = 0;
    if (ops->get_vblank_counter && mask) {
        u32 raw = ops->get_vblank_counter(crtc);
        frames = (raw - v->last) & mask;
        v->last = raw;
    } else if (v->time && now > v->time && v->framedur_ns > 0) {
        frames = ((u64)(now - v->time) + v->framedur_ns / 2) / v->framedur_ns;
    }
    if (reset || (!frames && irq && !mask && !ops->get_vblank_timestamp)) frames = 1;
    if (!frames) return;
    write_seqlock(&v->seqlock);
    v->time = now;
    atomic64_set_release(&v->count, atomic64_read(&v->count) + frames);
    write_sequnlock(&v->seqlock);
}

static int enable(struct drm_crtc *crtc, struct drm_vblank_crtc *v)
{
    if (v->enabled) return 0;
    if (!crtc->funcs->enable_vblank) return -EINVAL;
    int ret = crtc->funcs->enable_vblank(crtc);
    if (!ret) {
        advance(crtc, v, false, false);
        v->enabled = true;
    }
    return ret;
}

static void disable(struct drm_crtc *crtc, struct drm_vblank_crtc *v)
{
    if (!v->enabled) return;
    v->enabled = false;
    if (crtc->funcs->disable_vblank) crtc->funcs->disable_vblank(crtc);
}

static void disable_timer(struct timer_list *timer)
{
    struct drm_vblank_crtc *v = from_timer(v, timer, disable_timer);
    struct drm_device *dev = v->dev;
    unsigned long flags;
    spin_lock_irqsave(&dev->vbl_lock, flags);
    struct drm_crtc *crtc = drm_crtc_from_index(dev, v->pipe);
    if (crtc && !atomic_read(&v->refcount)) disable(crtc, v);
    spin_unlock_irqrestore(&dev->vbl_lock, flags);
}

static void vblank_fini(struct drm_device *dev, void *data)
{
    (void)data;
    for (unsigned int i = 0; i < dev->num_crtcs; ++i) {
        struct drm_crtc *crtc = drm_crtc_from_index(dev, i);
        if (crtc) drm_crtc_vblank_off(crtc);
        timer_shutdown_sync(&dev->vblank[i].disable_timer);
    }
    dev->vblank = NULL;
    dev->num_crtcs = 0;
}

/** @brief Allocate per-pipe counters with managed teardown before CRTC destruction. */
int drm_vblank_init(struct drm_device *dev, unsigned int num_crtcs)
{
    if (!num_crtcs || dev->vblank) return -EINVAL;
    struct drm_vblank_crtc *pipes = drmm_kcalloc(dev, num_crtcs, sizeof(*pipes), GFP_KERNEL);
    if (!pipes) return -ENOMEM;
    spin_lock_init(&dev->vbl_lock);
    dev->num_crtcs = num_crtcs;
    dev->vblank = pipes;
    for (unsigned int i = 0; i < num_crtcs; ++i) {
        struct drm_vblank_crtc *v = &pipes[i];
        v->pipe = i;
        v->dev = dev;
        v->config.offdelay_ms = 5000;
        init_waitqueue_head(&v->queue);
        init_waitqueue_head(&v->work_wait_queue);
        INIT_LIST_HEAD(&v->pending_work);
        seqlock_init(&v->seqlock);
        timer_setup(&v->disable_timer, disable_timer, 0);
    }
    return drmm_add_action_or_reset(dev, vblank_fini, NULL);
}
EXPORT_SYMBOL(drm_vblank_init);

int drm_crtc_vblank_get(struct drm_crtc *crtc)
{
    struct drm_vblank_crtc *v = drm_crtc_vblank_crtc(crtc);
    if (!v) return -EINVAL;
    unsigned long flags;
    spin_lock_irqsave(&crtc->dev->vbl_lock, flags);
    int ret = v->inmodeset ? -EINVAL : enable(crtc, v);
    if (!ret) atomic_inc(&v->refcount);
    spin_unlock_irqrestore(&crtc->dev->vbl_lock, flags);
    return ret;
}
EXPORT_SYMBOL(drm_crtc_vblank_get);

void drm_crtc_vblank_put(struct drm_crtc *crtc)
{
    struct drm_vblank_crtc *v = drm_crtc_vblank_crtc(crtc);
    if (!v) return;
    unsigned long flags;
    spin_lock_irqsave(&crtc->dev->vbl_lock, flags);
    if (atomic_read(&v->refcount) && atomic_dec_and_test(&v->refcount) && v->enabled) {
        if (v->config.offdelay_ms < 0) disable(crtc, v);
        else if (v->config.offdelay_ms && !v->config.disable_immediate)
            mod_timer(&v->disable_timer, jiffies + msecs_to_jiffies(v->config.offdelay_ms));
    }
    spin_unlock_irqrestore(&crtc->dev->vbl_lock, flags);
}
EXPORT_SYMBOL(drm_crtc_vblank_put);

/** @brief Caller holds event_lock. Fence timestamps and user events share one sample. */
void drm_crtc_send_vblank_event(struct drm_crtc *crtc, struct drm_pending_vblank_event *event)
{
    ktime_t now;
    u64 count = drm_crtc_vblank_count_and_time(crtc, &now);
    event->pipe = crtc->index;
    if (event->event.base.type == DRM_EVENT_CRTC_SEQUENCE) {
        event->event.seq.time_ns = now;
        event->event.seq.sequence = count;
    } else {
        event->event.vbl.crtc_id = crtc->base.id;
        event->event.vbl.sequence = count;
        event->event.vbl.tv_sec = now / 1000000000;
        event->event.vbl.tv_usec = (now % 1000000000) / 1000;
    }
    drm_send_event_timestamp_locked(crtc->dev, &event->base, now);
}
EXPORT_SYMBOL(drm_crtc_send_vblank_event);

static void queue_event(struct drm_crtc *crtc, struct drm_pending_vblank_event *event, u64 target)
{
    event->pipe = crtc->index;
    event->sequence = target;
    list_add_tail(&event->base.link, &crtc->dev->vblank_event_list);
}

/** @brief Transfer the caller's vblank reference to an event for the next retrace. */
void drm_crtc_arm_vblank_event(struct drm_crtc *crtc, struct drm_pending_vblank_event *event)
{
    queue_event(crtc, event, drm_crtc_vblank_count(crtc) + 1);
}
EXPORT_SYMBOL(drm_crtc_arm_vblank_event);

static void deliver(struct drm_crtc *crtc, bool drain)
{
    struct drm_pending_vblank_event *entry, *next;
    u64 count = drm_crtc_vblank_count(crtc);
    list_for_each_entry_safe(entry, next, &crtc->dev->vblank_event_list, base.link) {
        if (entry->pipe != crtc->index || (!drain && (s64)(count - entry->sequence) < 0))
            continue;
        list_del(&entry->base.link);
        drm_crtc_vblank_put(crtc);
        drm_crtc_send_vblank_event(crtc, entry);
    }
}

bool drm_crtc_handle_vblank(struct drm_crtc *crtc)
{
    struct drm_vblank_crtc *v = drm_crtc_vblank_crtc(crtc);
    if (!v) return false;
    struct drm_device *dev = crtc->dev;
    unsigned long flags;
    spin_lock_irqsave(&dev->event_lock, flags);
    spin_lock(&dev->vbl_lock);
    bool handled = v->enabled;
    if (handled) {
        advance(crtc, v, true, false);
        if (v->config.disable_immediate && v->config.offdelay_ms && !atomic_read(&v->refcount))
            disable(crtc, v);
    }
    spin_unlock(&dev->vbl_lock);
    if (handled) {
        wake_up_all(&v->queue);
        deliver(crtc, false);
    }
    spin_unlock_irqrestore(&dev->event_lock, flags);
    return handled;
}
EXPORT_SYMBOL(drm_crtc_handle_vblank);

bool drm_handle_vblank(struct drm_device *dev, unsigned int pipe)
{
    return drm_crtc_handle_vblank(drm_crtc_from_index(dev, pipe));
}
EXPORT_SYMBOL(drm_handle_vblank);

void drm_crtc_vblank_off(struct drm_crtc *crtc)
{
    struct drm_vblank_crtc *v = drm_crtc_vblank_crtc(crtc);
    if (!v) return;
    struct drm_device *dev = crtc->dev;
    unsigned long flags;
    spin_lock_irqsave(&dev->event_lock, flags);
    spin_lock(&dev->vbl_lock);
    disable(crtc, v);
    v->inmodeset = 1;
    spin_unlock(&dev->vbl_lock);
    wake_up_all(&v->queue);
    deliver(crtc, true);
    spin_unlock_irqrestore(&dev->event_lock, flags);
}
EXPORT_SYMBOL(drm_crtc_vblank_off);

void drm_crtc_vblank_reset(struct drm_crtc *crtc)
{
    struct drm_vblank_crtc *v = drm_crtc_vblank_crtc(crtc);
    if (!v) return;
    unsigned long flags;
    spin_lock_irqsave(&crtc->dev->vbl_lock, flags);
    v->inmodeset = 1;
    spin_unlock_irqrestore(&crtc->dev->vbl_lock, flags);
}
EXPORT_SYMBOL(drm_crtc_vblank_reset);

void drm_crtc_set_max_vblank_count(struct drm_crtc *crtc, u32 max_vblank_count)
{
    struct drm_vblank_crtc *v = drm_crtc_vblank_crtc(crtc);
    if (v) v->max_vblank_count = max_vblank_count;
}
EXPORT_SYMBOL(drm_crtc_set_max_vblank_count);

void drm_crtc_vblank_on_config(struct drm_crtc *crtc, const struct drm_vblank_crtc_config *config)
{
    struct drm_vblank_crtc *v = drm_crtc_vblank_crtc(crtc);
    if (!v) return;
    unsigned long flags;
    spin_lock_irqsave(&crtc->dev->vbl_lock, flags);
    v->config = *config;
    v->inmodeset = 0;
    v->hwmode = crtc->state ? crtc->state->adjusted_mode : crtc->mode;
    const struct drm_display_mode *mode = &v->hwmode;
    if (mode->clock > 0) {
        u64 line = (u64)mode->htotal * 1000000;
        v->linedur_ns = line / mode->clock;
        v->framedur_ns = (line * mode->vtotal) / mode->clock;
        if (mode->flags & DRM_MODE_FLAG_INTERLACE) v->framedur_ns /= 2;
    }
    advance(crtc, v, false, true);
    if (atomic_read(&v->refcount) || !config->offdelay_ms) enable(crtc, v);
    spin_unlock_irqrestore(&crtc->dev->vbl_lock, flags);
}
EXPORT_SYMBOL(drm_crtc_vblank_on_config);

void drm_crtc_vblank_on(struct drm_crtc *crtc)
{
    struct drm_vblank_crtc_config config = {
        .offdelay_ms = 5000, .disable_immediate = crtc->dev->vblank_disable_immediate,
    };
    drm_crtc_vblank_on_config(crtc, &config);
}
EXPORT_SYMBOL(drm_crtc_vblank_on);

void drm_crtc_wait_one_vblank(struct drm_crtc *crtc)
{
    if (drm_crtc_vblank_get(crtc)) return;
    u64 count = drm_crtc_vblank_count(crtc);
    wait_event_timeout(*drm_crtc_vblank_waitqueue(crtc), drm_crtc_vblank_count(crtc) != count,
                       msecs_to_jiffies(100));
    drm_crtc_vblank_put(crtc);
}
EXPORT_SYMBOL(drm_crtc_wait_one_vblank);

void drm_wait_one_vblank(struct drm_device *dev, unsigned int pipe)
{
    drm_crtc_wait_one_vblank(drm_crtc_from_index(dev, pipe));
}
EXPORT_SYMBOL(drm_wait_one_vblank);

/* The caller owns a vblank reference. Transfer it only if an event remains queued. */
static int request_event(struct drm_crtc *crtc, struct drm_file *file, u64 *target, u64 user_data,
                         bool sequence_event)
{
    struct drm_device *dev = crtc->dev;
    struct drm_pending_vblank_event *event = kzalloc(sizeof(*event), GFP_KERNEL);
    if (!event) {
        drm_crtc_vblank_put(crtc);
        return -ENOMEM;
    }
    if (sequence_event) {
        event->event.seq.base.type = DRM_EVENT_CRTC_SEQUENCE;
        event->event.seq.base.length = sizeof(event->event.seq);
        event->event.seq.user_data = user_data;
    } else {
        event->event.vbl.base.type = DRM_EVENT_VBLANK;
        event->event.vbl.base.length = sizeof(event->event.vbl);
        event->event.vbl.user_data = user_data;
    }
    unsigned long flags;
    spin_lock_irqsave(&dev->event_lock, flags);
    int ret = drm_crtc_vblank_crtc(crtc)->enabled ?
        drm_event_reserve_init_locked(dev, file, &event->base, &event->event.base) : -EINVAL;
    u64 count = drm_crtc_vblank_count(crtc);
    if (ret) {
        kfree(event);
        drm_crtc_vblank_put(crtc);
    } else if ((s64)(count - *target) >= 0) {
        *target = count;
        drm_crtc_vblank_put(crtc);
        drm_crtc_send_vblank_event(crtc, event);
    } else {
        queue_event(crtc, event, *target);
    }
    spin_unlock_irqrestore(&dev->event_lock, flags);
    return ret;
}

int drm_crtc_get_sequence_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_MODESET) || !drm_dev_has_vblank(dev))
        return -EOPNOTSUPP;
    struct drm_crtc_get_sequence *req = data;
    struct drm_crtc *crtc = drm_crtc_find(dev, file, req->crtc_id);
    if (!crtc) return -ENOENT;
    int ret = drm_crtc_vblank_get(crtc);
    if (ret) return ret;
    ktime_t time;
    req->active = crtc->state ? crtc->state->enable : crtc->enabled;
    req->sequence = drm_crtc_vblank_count_and_time(crtc, &time);
    req->sequence_ns = time;
    drm_crtc_vblank_put(crtc);
    return 0;
}

int drm_crtc_queue_sequence_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_MODESET) || !drm_dev_has_vblank(dev))
        return -EOPNOTSUPP;
    struct drm_crtc_queue_sequence *req = data;
    struct drm_crtc *crtc = drm_crtc_find(dev, file, req->crtc_id);
    if (!crtc) return -ENOENT;
    if (req->flags & ~(DRM_CRTC_SEQUENCE_RELATIVE | DRM_CRTC_SEQUENCE_NEXT_ON_MISS))
        return -EINVAL;
    int ret = drm_crtc_vblank_get(crtc);
    if (ret) return ret;
    u64 count = drm_crtc_vblank_count(crtc);
    u64 target = req->sequence;
    if (req->flags & DRM_CRTC_SEQUENCE_RELATIVE) target += count;
    if ((req->flags & DRM_CRTC_SEQUENCE_NEXT_ON_MISS) && (s64)(count - target) >= 0)
        target = count + 1;
    ret = request_event(crtc, file, &target, req->user_data, true);
    if (!ret) req->sequence = target;
    return ret;
}

int drm_wait_vblank_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_dev_has_vblank(dev)) return -EOPNOTSUPP;
    union drm_wait_vblank *req = data;
    u32 type = req->request.type;
    if ((type & _DRM_VBLANK_SIGNAL) ||
        (type & ~(_DRM_VBLANK_FLAGS_MASK | _DRM_VBLANK_TYPES_MASK | _DRM_VBLANK_HIGH_CRTC_MASK)))
        return -EINVAL;
    unsigned int pipe = (type & _DRM_VBLANK_HIGH_CRTC_MASK) >> _DRM_VBLANK_HIGH_CRTC_SHIFT;
    if (!pipe && (type & _DRM_VBLANK_SECONDARY)) pipe = 1;
    struct drm_crtc *crtc = NULL, *candidate;
    drm_for_each_crtc(candidate, dev) {
        if (!drm_lease_held(file, candidate->base.id)) continue;
        if (!pipe--) {
            crtc = candidate;
            break;
        }
    }
    if (!crtc) return -EINVAL;
    int ret = drm_crtc_vblank_get(crtc);
    if (ret) return ret;
    struct drm_vblank_crtc *v = drm_crtc_vblank_crtc(crtc);
    u64 count = drm_crtc_vblank_count(crtc);
    u64 target = count;
    if (type & _DRM_VBLANK_RELATIVE) target += req->request.sequence;
    else target += (s32)(req->request.sequence - (u32)count);
    req->request.type &= ~_DRM_VBLANK_RELATIVE;
    if ((type & _DRM_VBLANK_NEXTONMISS) && (s64)(count - target) >= 0) {
        target = count + 1;
        req->request.type &= ~_DRM_VBLANK_NEXTONMISS;
    }
    if (type & _DRM_VBLANK_EVENT) {
        ret = request_event(crtc, file, &target, req->request.signal, false);
        if (!ret) req->reply.sequence = target;
        return ret;
    }
    long waited = wait_event_interruptible_timeout(v->queue,
        (s64)(drm_crtc_vblank_count(crtc) - target) >= 0 || !READ_ONCE(v->enabled),
        msecs_to_jiffies(3000));
    if (!waited) ret = -EBUSY;
    else if (waited < 0) ret = waited == -ERESTARTSYS ? -EINTR : waited;
    if (ret != -EINTR) {
        ktime_t now;
        req->reply.sequence = drm_crtc_vblank_count_and_time(crtc, &now);
        req->reply.tval_sec = now / 1000000000;
        req->reply.tval_usec = now % 1000000000 / 1000;
    }
    drm_crtc_vblank_put(crtc);
    return ret;
}
