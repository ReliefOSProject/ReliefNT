/* SPDX-License-Identifier: Apache-2.0 */
#include "drm_internal.h"
#include <reliefnt/heap.h>
#include <reliefnt/usercopy.h>

/* Submission, completion workers, read and close all run under the graphics
 * execution owner. IRQ handlers only wake the worker. No lock spans usercopy. */
int drm_event_reserve_init(struct drm_device *dev, struct drm_file *file,
                           struct drm_pending_event *p, struct drm_event *event)
{
    if (!file || file->device != dev || !p || !event || event->length < sizeof(*event))
        return -EINVAL;
    if (event->length > file->event_space)
        return -ENOMEM;
    file->event_space -= event->length;
    *p = (struct drm_pending_event){
        .event = event, .file_priv = file, .next = file->pending_event_list,
        .pending_link = &file->pending_event_list, .release = kernel_free,
    };
    if (p->next)
        p->next->pending_link = &p->next;
    file->pending_event_list = p;
    return 0;
}

static void unlink_pending(struct drm_pending_event *p)
{
    *p->pending_link = p->next;
    if (p->next)
        p->next->pending_link = p->pending_link;
    p->pending_link = NULL;
    p->next = NULL;
}

void drm_event_cancel_free(struct drm_device *dev, struct drm_pending_event *p)
{
    (void)dev;
    if (p->file_priv) {
        unlink_pending(p);
        p->file_priv->event_space += p->event->length;
    }
    p->release(p);
}

void drm_send_event(struct drm_device *dev, struct drm_pending_event *p)
{
    (void)dev;
    struct drm_file *file = p->file_priv;
    if (!file) {
        p->release(p);
        return;
    }
    unlink_pending(p);
    if (file->event_tail)
        file->event_tail->next = p;
    else
        file->event_list = p;
    file->event_tail = p;
    (void)kernel_wait_queue_wake_all(&file->event_wait);
}

static void consume(struct drm_file *file)
{
    struct drm_pending_event *p = file->event_list;
    file->event_list = p->next;
    if (!file->event_list)
        file->event_tail = NULL;
    file->event_space += p->event->length;
    p->release(p);
}

void drm_events_release(struct drm_file *file)
{
    while (file->pending_event_list) {
        struct drm_pending_event *p = file->pending_event_list;
        unlink_pending(p);
        p->file_priv = NULL;
    }
    while (file->event_list)
        consume(file);
}

int drm_events_read(struct task *task, struct drm_file *file, uint64_t address, uint32_t length)
{
    if (!file->event_list && file->event_error) {
        int error = file->event_error;
        file->event_error = 0;
        return error;
    }
    /* Prepare the entire eligible prefix before consuming any event. A swap
     * retry can replay the syscall and must see the same records. */
    uint32_t bytes = 0;
    for (struct drm_pending_event *p = file->event_list; p; p = p->next) {
        if (p->event->length > length - bytes)
            break;
        bytes += p->event->length;
    }
    if (!bytes)
        return 0;
    if (address > UINT64_MAX - bytes)
        return -EFAULT;
#ifdef CONFIG_SWAP
    int ret = drm_user_prepare(task, address, bytes, true);
    if (ret)
        return ret;
#endif
    uint32_t copied = 0;
    while (copied < bytes) {
        struct drm_event *event = file->event_list->event;
        if (user_copy_to_task(task, address + copied, event, event->length) < 0)
            return copied ? (int)copied : -EFAULT;
        copied += event->length;
        consume(file);
    }
    return copied;
}
