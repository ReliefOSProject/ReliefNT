/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_FILE_H
#define RELIEFNT_DRM_FILE_H
#include <linux/wait.h>
#include <linux/ktime.h>
#include <linux/fs.h>
#include <linux/idr.h>
#include <drm/drm_device.h>

enum drm_minor_type {
    DRM_MINOR_PRIMARY = 0,
    DRM_MINOR_CONTROL = 1,
    DRM_MINOR_RENDER = 2,
    DRM_MINOR_ACCEL = 32,
};

struct drm_minor {
    int index, type;
    struct device *kdev;
    struct drm_device *dev;
};

/* Embed as the first member. Until send/cancel, the driver owns the
 * allocation. Closing the file disarms pending completions. */
struct drm_pending_event {
    struct completion *completion;
    void (*completion_release)(struct completion *);
    struct drm_event *event;
    struct dma_fence *fence;
    struct drm_file *file_priv;
    struct list_head link, pending_link;
};

int drm_open(struct inode *inode, struct file *filp);
int drm_release(struct inode *inode, struct file *filp);
ssize_t drm_read(struct file *filp, char __user *buf, size_t count, loff_t *pos);
__poll_t drm_poll(struct file *filp, struct poll_table_struct *wait);
long drm_ioctl(struct file *filp, unsigned int cmd, unsigned long arg);

struct drm_file {
    struct list_head lhead;
    struct file *filp;
    struct drm_minor *minor;
    spinlock_t master_lookup_lock;
    struct drm_master *master;
    struct pid *pid;
    uint32_t magic;
    bool is_master;
    bool was_master;
    bool authenticated;
    wait_queue_head_t event_wait;
    struct mutex event_read_lock;
    struct list_head pending_event_list, event_list;
    uint32_t event_space;
    spinlock_t table_lock;
    struct idr object_idr;
    struct idr syncobj_idr;
    struct list_head fbs;
    struct mutex fbs_lock;
    struct list_head blobs;
    void *driver_priv;
    bool universal_planes, atomic, supports_virtualized_cursor_plane;
    bool stereo_allowed, aspect_ratio_allowed, writeback_connectors;
};

static inline bool drm_is_primary_client(const struct drm_file *file)
{
    return file->minor && file->minor->type == DRM_MINOR_PRIMARY;
}

static inline bool drm_is_render_client(const struct drm_file *file)
{
    return file->minor && file->minor->type == DRM_MINOR_RENDER;
}
int drm_event_reserve_init_locked(struct drm_device *dev, struct drm_file *file,
                                  struct drm_pending_event *pending, struct drm_event *event);
void drm_send_event_timestamp_locked(struct drm_device *dev, struct drm_pending_event *pending,
                                      ktime_t timestamp);
void drm_send_event_locked(struct drm_device *dev, struct drm_pending_event *pending);
int drm_event_reserve_init(struct drm_device *dev, struct drm_file *file,
                           struct drm_pending_event *pending, struct drm_event *event);
void drm_event_cancel_free(struct drm_device *dev, struct drm_pending_event *pending);
void drm_send_event(struct drm_device *dev, struct drm_pending_event *pending);
#endif
