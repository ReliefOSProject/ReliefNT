/* SPDX-License-Identifier: Apache-2.0 */
#include "drm_internal.h"
#include <drm/drm_client.h>
#include <linux/export.h>
#include <linux/poll.h>
#include "sync.h"

#include <linux/slab.h>
#include <linux/err.h>
#include <linux/cred.h>
#include <linux/pid.h>
#include <reliefnt/sched.h>
#include <linux/futex.h>
#include <reliefnt/storage.h>
#include <reliefnt/time.h>
#include <reliefnt/syscall.h>

/** @brief Check initial user namespace authority over the shared DRM device. */
static bool drm_task_admin(const struct task_struct *task)
{
    return task && cred_capable(__task_cred(task), NULL, CAP_SYS_ADMIN);
}

static struct drm_file *drm_file_alloc_task(struct drm_minor *minor, struct task_struct *task,
                                             struct file *filp)
{
    struct drm_file *file = kzalloc(sizeof(*file), GFP_KERNEL);
    if (!file) return ERR_PTR(-ENOMEM);
    if (!get_device(minor->kdev)) {
        kfree(file);
        return ERR_PTR(-ENODEV);
    }
    file->minor = minor;
    spin_lock_init(&file->master_lookup_lock);
    spin_lock_init(&file->table_lock);
    idr_init(&file->object_idr);
    file->pid = task ? get_pid(task_tgid(task)) : NULL;
    file->filp = filp;
    file->event_space = 4096;
    file->authenticated = minor->type != DRM_MINOR_RENDER && drm_task_admin(task);
    INIT_LIST_HEAD(&file->lhead);
    INIT_LIST_HEAD(&file->fbs);
    INIT_LIST_HEAD(&file->blobs);
    mutex_init(&file->fbs_lock);
    init_waitqueue_head(&file->event_wait);
    INIT_LIST_HEAD(&file->pending_event_list);
    INIT_LIST_HEAD(&file->event_list);
    mutex_init(&file->event_read_lock);
    if (minor->dev->driver->open) {
        int ret = minor->dev->driver->open(minor->dev, file);
        if (ret) {
            put_device(minor->kdev);
            put_pid(file->pid);
            kfree(file);
            return ERR_PTR(ret);
        }
    }
    return file;
}

/** @brief Create an internal DRM file without acquiring userspace mastership. */
struct drm_file *drm_file_alloc(struct drm_minor *minor)
{
    return drm_file_alloc_task(minor, sched_current_task(), NULL);
}

/** @brief Resolve the exact character minor before allocating any file or master state. */
int drm_file_open_minor(struct file *filp, unsigned int index)
{
    struct task_struct *task = sched_current_task();
    struct drm_minor *minor = drm_minor_lookup(index);
    if (!task || !filp || !minor) return -ENODEV;
    if (!task_tgid(task)) return -ESRCH;
    struct drm_device *device = minor->dev;
    struct drm_file *file = drm_file_alloc_task(minor, task, filp);
    if (IS_ERR(file)) return PTR_ERR(file);
    if (drm_is_primary_client(file)) {
        int ret = drm_master_open(file);
        if (ret) {
            drm_file_free(file);
            return ret;
        }
    }
    mutex_lock(&device->filelist_mutex);
    list_add(&file->lhead, &device->filelist);
    mutex_unlock(&device->filelist_mutex);
    filp->private_data = file;
    filp->f_mapping = minor->dev->anon_inode->i_mapping;
    return 0;
}

void drm_file_close(struct drm_file *file)
{
    if (!file) return;
    struct drm_device *dev = file->minor->dev;
    drm_dev_get(dev);
    mutex_lock(&dev->filelist_mutex);
    list_del_init(&file->lhead);
    bool last = list_empty(&dev->filelist);
    mutex_unlock(&dev->filelist_mutex);
    drm_file_free(file);
    if (last && dev->registered && !drm_dev_is_unplugged(dev)) drm_client_dev_restore(dev);
    drm_dev_put(dev);
}

void drm_file_free(struct drm_file *file)
{
    /* Handles and SYNCCPU grabs belong to the DRM open-file description.
     * VMA-held task_file references defer this final close until the last
     * mapping is gone. */
    if (!drm_is_render_client(file)) drm_atomic_wait_for_commits(file->minor->dev);
    drm_kms_file_release(file);
    if (file->minor->dev->driver->postclose)
        file->minor->dev->driver->postclose(file->minor->dev, file);
    drm_events_release(file);
    drm_syncobj_release(file);
    drm_gem_release(file);
    if (file->master) drm_master_release(file);
    put_device(file->minor->kdev);
    put_pid(file->pid);
    kfree(file);
}

ssize_t drm_read(struct file *filp, char __user *buffer, size_t length, loff_t *position)
{
    (void)position;
    struct drm_file *file = filp->private_data;
    struct task_struct *task = sched_current_task();
    if (!file) return -LINUX_EBADF;
    if (!length) return 0;
    for (;;) {
        if (!list_empty(&file->event_list)) {
            mutex_lock(&file->event_read_lock);
            if (!list_empty(&file->event_list)) {
                int ret = drm_events_read(task, file, (uintptr_t)buffer, length > UINT32_MAX ? UINT32_MAX : length);
                mutex_unlock(&file->event_read_lock);
                return ret;
            }
            mutex_unlock(&file->event_read_lock);
        }
        if (filp->f_flags & O_NONBLOCK) return -EAGAIN;
        int ret = wait_event_interruptible(file->event_wait,
                                           !list_empty(&file->event_list));
        if (ret) return ret;
    }
}
EXPORT_SYMBOL(drm_read);

__poll_t drm_poll(struct file *filp, poll_table *wait)
{
    struct drm_file *file = filp->private_data;
    poll_wait(filp, &file->event_wait, wait);
    return list_empty(&file->event_list) ? 0 : POLLIN | POLLRDNORM;
}
EXPORT_SYMBOL(drm_poll);
