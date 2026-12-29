#include "drm_internal.h"
#include "sync.h"

#include <linux/slab.h>
#include <linux/cred.h>
#include <linux/pid.h>
#include <reliefnt/sched.h>
#include <reliefnt/futex.h>
#include <reliefnt/storage.h>
#include <reliefnt/time.h>
#include <reliefnt/syscall.h>

/** @brief Check initial user namespace authority over the shared DRM device. */
static bool drm_task_admin(const struct task *task)
{
    return task && cred_capable(__task_cred(task), NULL, CAP_SYS_ADMIN);
}

static void drm_master_release_device(struct drm_file *file)
{
    struct drm_device *device = file->device;
    struct drm_master *master = file->master;
    if (!device || !master) return;
    if (device->master == master && file->is_master) {
        device->master = NULL;
        drm_master_put(master);
    }
}

static void drm_master_remove_file_magics(struct drm_file *file)
{
    struct drm_magic_entry **link;
    if (!file->master) return;
    link = &file->master->magics;
    while (*link) {
        if ((*link)->file == file ||
            (file->magic && (*link)->magic == file->magic)) {
            struct drm_magic_entry *entry = *link;
            *link = entry->next;
            kfree(entry);
        } else {
            link = &(*link)->next;
        }
    }
}

int drm_file_open(struct task *task, struct task_file *task_file)
{
    if (!task_file) return -ENODEV;
    uint32_t kind = task_file->node.first_cluster;
    return drm_file_open_minor(task, task_file, kind ? storage_drm_minor(kind) : 0);
}

/** @brief Resolve the exact character minor before allocating any file or master state. */
int drm_file_open_minor(struct task *task, struct task_file *task_file, unsigned int index)
{
    struct drm_minor *minor = drm_minor_lookup(index);
    if (!task || !task_file || !minor) return -ENODEV;
    struct drm_device *device = minor->dev;
    struct drm_file *file;
    bool is_render = minor->type == DRM_MINOR_RENDER;
    if (is_render && device->driver->render_ready && !device->driver->render_ready(device))
        return -ENODEV;
    struct pid *owner = task_tgid(task);
    if (!owner) return -ESRCH;
    file = kzalloc(sizeof(*file), GFP_KERNEL);
    if (!file) return -LINUX_ENOMEM;
    *file = (struct drm_file){
        .filp = &task_file->filp,
        .device = device,
        .pid = get_pid(owner),
        .event_space = 4096,
        .authenticated = !is_render && drm_task_admin(task),
        .minor = minor,
    };
    if (!get_device(file->minor->kdev)) {
        put_pid(file->pid);
        kfree(file);
        return -ENODEV;
    }
    kernel_wait_queue_init(&file->event_wait);
    if (device->driver->open) {
        int ret = device->driver->open(device, file);
        if (ret) {
            put_device(file->minor->kdev);
            put_pid(file->pid);
            kfree(file);
            return ret;
        }
    }
    if (is_render) {
        /* Render OFDs have their own client class and never participate in
         * primary DRM master ownership, even when they open first. */
    } else if (!device->master) {
        struct drm_master *master = drm_master_create();
        if (!master) {
            if (device->driver->postclose)
                device->driver->postclose(device, file);
            drm_events_release(file);
            put_device(file->minor->kdev);
            put_pid(file->pid);
            kfree(file);
            return -LINUX_ENOMEM;
        }
        /* The master is referenced once by the open file and once by device. */
        drm_master_get(master);
        file->master = master;
        file->is_master = true;
        file->was_master = true;
        file->authenticated = true;
        device->master = master;
    } else {
        file->master = device->master;
        drm_master_get(file->master);
    }
    task_file->drm_file = file;
    return 0;
}

void drm_file_close(struct task_file *task_file)
{
    struct drm_file *file;
    if (!task_file || !task_file->drm_file) return;
    file = task_file->drm_file;
    task_file->drm_file = NULL;
    /* Handles and SYNCCPU grabs belong to the DRM open-file description.
     * VMA-held task_file references defer this final close until the last
     * mapping is gone. */
    drm_kms_file_release(file);
    if (file->device->driver->postclose)
        file->device->driver->postclose(file->device, file);
    drm_events_release(file);
    drm_syncobj_release(file);
    drm_gem_release(file);
    drm_master_remove_file_magics(file);
    drm_master_release_device(file);
    drm_master_put(file->master);
    put_device(file->minor->kdev);
    put_pid(file->pid);
    kfree(file);
}

int drm_file_set_master(struct task *task, struct drm_file *file)
{
    struct drm_device *device;
    struct drm_master *master;
    bool was_owner;
    if (!task || !file || !(device = file->device)) return -LINUX_EINVAL;
    if (drm_is_render_client(file)) return -LINUX_EACCES;
    was_owner = file->was_master && file->pid && file->pid == task_tgid(task);
    if (!was_owner && !drm_task_admin(task)) return -LINUX_EACCES;
    if (file->is_master && device->master == file->master) return 0;
    if (device->master) return -LINUX_EBUSY;
    if (!file->master) return -LINUX_EINVAL;
    if (!file->is_master) {
        master = drm_master_create();
        if (!master) return -LINUX_ENOMEM;
        drm_master_get(master);
        /* Magic entries are owned by the old master. Drop them before the
         * per-open file switches its master reference. */
        drm_master_remove_file_magics(file);
        file->magic = 0;
        drm_master_put(file->master);
        file->master = master;
    } else {
        master = file->master;
        drm_master_get(master);
    }
    device->master = master;
    file->is_master = true;
    file->was_master = true;
    file->authenticated = true;
    return 0;
}

int drm_file_drop_master(struct task *task, struct drm_file *file)
{
    struct drm_device *device;
    if (!task || !file || !(device = file->device)) return -LINUX_EINVAL;
    if (drm_is_render_client(file)) return -LINUX_EACCES;
    if (!(file->was_master && file->pid && file->pid == task_tgid(task)) &&
        !drm_task_admin(task))
        return -LINUX_EACCES;
    if (!file->is_master || device->master != file->master || !device->master)
        return -LINUX_EINVAL;
    drm_kms_drop_master(file);
    device->master = NULL;
    drm_master_put(file->master);
    return 0;
}

int drm_file_read(struct task *task, struct task_file *task_file,
                  void *buffer, uint32_t length)
{
    struct drm_file *file = task_file ? task_file->drm_file : NULL;
    if (!file) return -LINUX_EBADF;
    if (!length) return 0;
    if (file->event_list || file->event_error)
        return drm_events_read(task, file, (uintptr_t)buffer, length);
    if (task_file->flags & RELIEFOS_O_NONBLOCK) return -LINUX_EAGAIN;
    if (kernel_wait_queue_add(&file->event_wait, task) == 0)
        sched_block_current();
    else
        /* A saturated generic queue must still preserve blocking read
         * semantics. Retry after one tick so a freed slot or pending signal
         * is observed without turning this syscall into a busy loop. */
        sched_sleep_current_until(time_ticks() + 1u);
    return KERNEL_SYSCALL_BLOCKED;
}

uint32_t drm_file_poll(struct task_file *task_file, uint32_t events)
{
    struct drm_file *file = task_file ? task_file->drm_file : NULL;
    if (file && (file->event_list || file->event_error))
        return events & (POLLIN | POLLRDNORM);
    return 0;
}
