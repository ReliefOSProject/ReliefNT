/* SPDX-License-Identifier: Apache-2.0 */
#include "drm_internal.h"
#include <linux/completion.h>
#include <linux/dma-fence.h>
#include <linux/export.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <reliefnt/usercopy.h>

/** @brief Reserve read queue space before submitting work. Caller holds event_lock. */
int drm_event_reserve_init_locked(struct drm_device *dev, struct drm_file *file,
                                  struct drm_pending_event *pending, struct drm_event *event)
{
    if (!file || file->minor->dev != dev || !pending || !event || event->length < sizeof(*event))
        return -EINVAL;
    if (event->length > file->event_space) return -ENOMEM;
    file->event_space -= event->length;
    pending->event = event;
    pending->file_priv = file;
    list_add(&pending->pending_link, &file->pending_event_list);
    return 0;
}
EXPORT_SYMBOL(drm_event_reserve_init_locked);

int drm_event_reserve_init(struct drm_device *dev, struct drm_file *file,
                           struct drm_pending_event *pending, struct drm_event *event)
{
    unsigned long flags;
    spin_lock_irqsave(&dev->event_lock, flags);
    int ret = drm_event_reserve_init_locked(dev, file, pending, event);
    spin_unlock_irqrestore(&dev->event_lock, flags);
    return ret;
}
EXPORT_SYMBOL(drm_event_reserve_init);

void drm_event_cancel_free(struct drm_device *dev, struct drm_pending_event *p)
{
    if (!p) return;
    unsigned long flags;
    spin_lock_irqsave(&dev->event_lock, flags);
    if (p->file_priv) {
        list_del(&p->pending_link);
        p->file_priv->event_space += p->event->length;
    }
    spin_unlock_irqrestore(&dev->event_lock, flags);
    dma_fence_put(p->fence);
    kfree(p);
}
EXPORT_SYMBOL(drm_event_cancel_free);

/** @brief Signal in-kernel waiters even if the userspace recipient has closed. */
void drm_send_event_timestamp_locked(struct drm_device *dev, struct drm_pending_event *e,
                                      ktime_t timestamp)
{
    (void)dev;
    if (e->completion) {
        complete_all(e->completion);
        if (e->completion_release) e->completion_release(e->completion);
        e->completion = NULL;
    }
    if (e->fence) {
        if (timestamp) dma_fence_signal_timestamp(e->fence, timestamp);
        else dma_fence_signal(e->fence);
        dma_fence_put(e->fence);
        e->fence = NULL;
    }
    if (!e->file_priv) {
        kfree(e);
        return;
    }
    list_del(&e->pending_link);
    list_add_tail(&e->link, &e->file_priv->event_list);
    wake_up_interruptible_poll(&e->file_priv->event_wait, POLLIN | POLLRDNORM);
}
EXPORT_SYMBOL(drm_send_event_timestamp_locked);

void drm_send_event_locked(struct drm_device *dev, struct drm_pending_event *e)
{
    drm_send_event_timestamp_locked(dev, e, 0);
}
EXPORT_SYMBOL(drm_send_event_locked);

void drm_send_event(struct drm_device *dev, struct drm_pending_event *e)
{
    unsigned long flags;
    spin_lock_irqsave(&dev->event_lock, flags);
    drm_send_event_locked(dev, e);
    spin_unlock_irqrestore(&dev->event_lock, flags);
}
EXPORT_SYMBOL(drm_send_event);

void drm_events_release(struct drm_file *file)
{
    struct drm_pending_event *p, *next;
    unsigned long flags;
    spin_lock_irqsave(&file->minor->dev->event_lock, flags);
    list_for_each_entry_safe(p, next, &file->pending_event_list, pending_link) {
        list_del(&p->pending_link);
        p->file_priv = NULL;
    }
    list_for_each_entry_safe(p, next, &file->event_list, link) {
        list_del(&p->link);
        kfree(p);
    }
    spin_unlock_irqrestore(&file->minor->dev->event_lock, flags);
}

/** @brief The reader mutex protects the head. IRQ producers can append during usercopy. */
int drm_events_read(struct task_struct *task, struct drm_file *file, uint64_t address, uint32_t length)
{
    struct drm_pending_event *p;
    unsigned long flags;
    uint32_t bytes = 0;
    spin_lock_irqsave(&file->minor->dev->event_lock, flags);
    list_for_each_entry(p, &file->event_list, link) {
        if (p->event->length > length - bytes) break;
        bytes += p->event->length;
    }
    spin_unlock_irqrestore(&file->minor->dev->event_lock, flags);
    if (!bytes) return 0;
    if (address > UINT64_MAX - bytes) return -EFAULT;
#ifdef CONFIG_SWAP
    int ret = drm_user_prepare(task, address, bytes, true);
    if (ret) return ret;
#endif
    uint32_t copied = 0;
    while (copied < bytes) {
        p = list_first_entry(&file->event_list, struct drm_pending_event, link);
        if (user_copy_to_task(task, address + copied, p->event, p->event->length) < 0)
            return copied ? (int)copied : -EFAULT;
        copied += p->event->length;
        spin_lock_irqsave(&file->minor->dev->event_lock, flags);
        list_del(&p->link);
        file->event_space += p->event->length;
        spin_unlock_irqrestore(&file->minor->dev->event_lock, flags);
        kfree(p);
    }
    return copied;
}
