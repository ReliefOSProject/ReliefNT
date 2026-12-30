/* SPDX-License-Identifier: Apache-2.0 */
#include <asm/current.h>
#include <linux/cred.h>
#include <linux/export.h>
#include <linux/pid.h>
#include <linux/slab.h>
#include "drm_internal.h"

/** @brief Initialize an independent authentication and modeset namespace. */
struct drm_master *drm_master_create(struct drm_device *dev)
{
    struct drm_master *m = kzalloc(sizeof(*m), GFP_KERNEL);
    if (!m) return NULL;
    kref_init(&m->refcount);
    m->dev = dev;
    INIT_LIST_HEAD(&m->lessee_list);
    INIT_LIST_HEAD(&m->lessees);
    idr_init_base(&m->magic_map, 1);
    idr_init_base(&m->lessee_idr, 1);
    idr_init(&m->leases);
    return m;
}

static void drm_master_destroy(struct kref *ref)
{
    struct drm_master *m = container_of(ref, struct drm_master, refcount);
    if (m->lessor) drm_lease_destroy(m);
    idr_destroy(&m->magic_map);
    idr_destroy(&m->lessee_idr);
    idr_destroy(&m->leases);
    kfree(m->unique);
    kfree(m);
}

struct drm_master *drm_master_get(struct drm_master *master)
{
    if (master) kref_get(&master->refcount);
    return master;
}
EXPORT_SYMBOL(drm_master_get);

void drm_master_put(struct drm_master **master)
{
    struct drm_master *m = *master;
    *master = NULL;
    if (m) kref_put(&m->refcount, drm_master_destroy);
}
EXPORT_SYMBOL(drm_master_put);

/** @brief Pin the file's master even if SET_MASTER replaces it after lookup. */
struct drm_master *drm_file_get_master(struct drm_file *file)
{
    spin_lock(&file->master_lookup_lock);
    struct drm_master *m = drm_master_get(file->master);
    spin_unlock(&file->master_lookup_lock);
    return m;
}
EXPORT_SYMBOL(drm_file_get_master);

bool drm_is_current_master(struct drm_file *file)
{
    spin_lock(&file->master_lookup_lock);
    bool active = file->is_master && file->master &&
                  drm_lease_owner(file->master) == file->minor->dev->master;
    spin_unlock(&file->master_lookup_lock);
    return active;
}
EXPORT_SYMBOL(drm_is_current_master);

bool drm_master_internal_acquire(struct drm_device *dev)
{
    mutex_lock(&dev->master_mutex);
    if (!dev->master) return true;
    mutex_unlock(&dev->master_mutex);
    return false;
}
EXPORT_SYMBOL(drm_master_internal_acquire);

void drm_master_internal_release(struct drm_device *dev)
{
    mutex_unlock(&dev->master_mutex);
}
EXPORT_SYMBOL(drm_master_internal_release);

int drm_getmagic(struct drm_device *dev, void *data, struct drm_file *file)
{
    struct drm_auth *auth = data;
    int ret = 0;
    mutex_lock(&dev->master_mutex);
    if (!file->magic) {
        int id = idr_alloc(&file->master->magic_map, file, 1, 0, GFP_KERNEL);
        if (id < 0) ret = id;
        else file->magic = id;
    }
    auth->magic = file->magic;
    mutex_unlock(&dev->master_mutex);
    return ret;
}

int drm_authmagic(struct drm_device *dev, void *data, struct drm_file *file)
{
    const struct drm_auth *auth = data;
    mutex_lock(&dev->master_mutex);
    struct idr *map = &file->master->magic_map;
    struct drm_file *client = idr_find(map, auth->magic);
    if (client) {
        client->authenticated = true;
        /* A consumed token stays reserved until its file closes. */
        idr_replace(map, NULL, auth->magic);
    }
    mutex_unlock(&dev->master_mutex);
    return client ? 0 : -EINVAL;
}

static void clear_magic(struct drm_file *file)
{
    if (file->magic) idr_remove(&file->master->magic_map, file->magic);
    file->magic = 0;
}

static int become_master(struct drm_device *dev, struct drm_file *file)
{
    bool create = !file->is_master;
    if (create) {
        struct drm_master *next = drm_master_create(dev);
        if (!next) return -ENOMEM;
        struct drm_master *old = file->master;
        clear_magic(file);
        spin_lock(&file->master_lookup_lock);
        file->master = next;
        file->is_master = true;
        spin_unlock(&file->master_lookup_lock);
        file->authenticated = true;
        drm_master_put(&old);
    }
    dev->master = drm_master_get(file->master);
    if (dev->driver->master_set) dev->driver->master_set(dev, file, create);
    file->was_master = true;
    return 0;
}

static void drop_master(struct drm_device *dev, struct drm_file *file)
{
    if (dev->driver->master_drop) dev->driver->master_drop(dev, file);
    drm_master_put(&dev->master);
}

int drm_master_open(struct drm_file *file)
{
    struct drm_device *dev = file->minor->dev;
    int ret = 0;
    mutex_lock(&dev->master_mutex);
    if (dev->master) file->master = drm_master_get(dev->master);
    else ret = become_master(dev, file);
    mutex_unlock(&dev->master_mutex);
    return ret;
}

void drm_master_release(struct drm_file *file)
{
    struct drm_device *dev = file->minor->dev;
    mutex_lock(&dev->master_mutex);
    clear_magic(file);
    if (file->is_master) {
        if (dev->master == file->master) drop_master(dev, file);
        if (drm_core_check_feature(dev, DRIVER_MODESET)) drm_lease_revoke(file->master);
    }
    drm_master_put(&file->master);
    mutex_unlock(&dev->master_mutex);
}

static bool master_allowed(struct drm_file *file)
{
    return (file->was_master && file->pid == task_tgid(current)) ||
           cred_capable(__task_cred(current), NULL, CAP_SYS_ADMIN);
}

int drm_setmaster_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    (void)data;
    int ret = 0;
    mutex_lock(&dev->master_mutex);
    if (!master_allowed(file)) ret = -EACCES;
    else if (!drm_is_current_master(file)) {
        if (dev->master) ret = -EBUSY;
        else if (!file->master || file->master->lessor) ret = -EINVAL;
        else ret = become_master(dev, file);
    }
    mutex_unlock(&dev->master_mutex);
    return ret;
}

int drm_dropmaster_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    (void)data;
    int ret = 0;
    mutex_lock(&dev->master_mutex);
    if (!master_allowed(file)) ret = -EACCES;
    else if (!drm_is_current_master(file) || file->master->lessor) ret = -EINVAL;
    else drop_master(dev, file);
    mutex_unlock(&dev->master_mutex);
    return ret;
}
