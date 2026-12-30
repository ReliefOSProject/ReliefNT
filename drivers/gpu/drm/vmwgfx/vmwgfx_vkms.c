/* SPDX-License-Identifier: Apache-2.0 */
#include "kms.h"
#include <drm/drm_managed.h>
#include <linux/compiler.h>
#include <linux/timer.h>

/* One monotonic phase per display unit. SVGA has FIFO completion IRQs but
 * no physical retrace counter. Round only the wakeup, never the frame phase. */
struct vmw_vkms {
    struct drm_crtc *crtc;
    struct timer_list timer;
    ktime_t next;
    int period_ns;
    bool active;
};

static struct vmw_vkms *vkms_for(struct drm_crtc *crtc)
{
    struct vmw_vkms *units = crtc->dev->dev_private;
    return &units[drm_crtc_index(crtc)];
}

static void rearm(struct vmw_vkms *unit, ktime_t now)
{
    s64 delay = unit->next - now;
    unsigned long ticks = delay > 0 ? usecs_to_jiffies((delay + 999) / 1000) : 1;
    mod_timer(&unit->timer, jiffies + ticks);
}

static void vmw_vkms_vblank_simulate(struct timer_list *timer)
{
    struct vmw_vkms *unit = from_timer(unit, timer, timer);
    struct drm_crtc *crtc = unit->crtc;
    unsigned long flags;
    spin_lock_irqsave(&crtc->dev->vbl_lock, flags);
    ktime_t now = ktime_get();
    bool elapsed = unit->period_ns && now >= unit->next;
    if (elapsed) {
        u64 frames = 1 + (now - unit->next) / unit->period_ns;
        unit->next += frames * unit->period_ns;
    }
    if (unit->period_ns) rearm(unit, now);
    spin_unlock_irqrestore(&crtc->dev->vbl_lock, flags);
    if (elapsed) drm_crtc_handle_vblank(crtc);
}

int vmw_vkms_enable_vblank(struct drm_crtc *crtc)
{
    struct vmw_vkms *unit = vkms_for(crtc);
    int interval = drm_crtc_vblank_crtc(crtc)->framedur_ns;
    if (interval <= 0) return -EINVAL;
    unit->period_ns = interval;
    ktime_t now = ktime_get();
    unit->next = now + interval;
    rearm(unit, now);
    return 0;
}

void vmw_vkms_disable_vblank(struct drm_crtc *crtc)
{
    struct vmw_vkms *unit = vkms_for(crtc);
    unit->period_ns = 0;
    timer_delete(&unit->timer);
}

bool vmw_vkms_get_vblank_timestamp(struct drm_crtc *crtc, int *max_error, ktime_t *time,
                                   bool in_irq)
{
    struct vmw_vkms *unit = vkms_for(crtc);
    (void)in_irq;
    *max_error = 0;
    *time = unit->period_ns ? unit->next - unit->period_ns : ktime_get();
    return true;
}

void vmw_vkms_update(struct drm_crtc *crtc)
{
    if (!crtc->dev->dev_private || !drm_dev_has_vblank(crtc->dev)) return;
    struct vmw_vkms *unit = vkms_for(crtc);
    const struct drm_display_mode *old = &drm_crtc_vblank_crtc(crtc)->hwmode;
    const struct drm_display_mode *mode = &crtc->state->adjusted_mode;
    bool active = crtc->state->active;
    if (unit->active == active && (!active || (old->clock == mode->clock &&
        old->htotal == mode->htotal && old->vtotal == mode->vtotal && old->flags == mode->flags)))
        return;
    if (unit->active) drm_crtc_vblank_off(crtc);
    unit->active = active;
    if (active) drm_crtc_vblank_on(crtc);
}

void vmw_vkms_flip(struct drm_crtc *crtc, struct drm_pending_vblank_event *event, bool immediate)
{
    unsigned long flags;
    spin_lock_irqsave(&crtc->dev->event_lock, flags);
    if (immediate || drm_crtc_vblank_get(crtc))
        drm_crtc_send_vblank_event(crtc, event);
    else
        drm_crtc_arm_vblank_event(crtc, event);
    spin_unlock_irqrestore(&crtc->dev->event_lock, flags);
}

static void vmw_vkms_fini(struct drm_device *dev, void *data)
{
    struct vmw_vkms *units = data;
    for (unsigned i = 0; i < dev->mode_config.num_crtc; ++i) timer_shutdown_sync(&units[i].timer);
    dev->dev_private = NULL;
}

int vmw_vkms_init(struct drm_device *dev)
{
    unsigned count = dev->mode_config.num_crtc;
    struct vmw_vkms *units = drmm_kcalloc(dev, count, sizeof(*units), GFP_KERNEL);
    if (!units) return -ENOMEM;
    dev->dev_private = units;
    for (unsigned i = 0; i < count; ++i) {
        units[i].crtc = drm_crtc_from_index(dev, i);
        timer_setup(&units[i].timer, vmw_vkms_vblank_simulate, 0);
    }
    int ret = drmm_add_action_or_reset(dev, vmw_vkms_fini, units);
    if (!ret) ret = drm_vblank_init(dev, count);
    if (!ret) {
        for (unsigned i = 0; i < count; ++i) drm_crtc_vblank_reset(units[i].crtc);
    }
    return ret;
}
