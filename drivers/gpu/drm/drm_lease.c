/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/file.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include "drm_internal.h"

/* The mode_config IDR mutex covers all membership changes. Each child owns
 * a reference to its parent, while the parent's index is non-owning. */
struct drm_master *drm_lease_owner(struct drm_master *master)
{
    while (master && master->lessor) master = master->lessor;
    return master;
}

bool _drm_lease_held(struct drm_file *file, int id)
{
    if (!file) return true;
    spin_lock(&file->master_lookup_lock);
    struct drm_master *master = file->master;
    bool held = !master || !master->lessor || idr_find(&master->leases, id);
    spin_unlock(&file->master_lookup_lock);
    return held;
}

bool drm_lease_held(struct drm_file *file, int id)
{
    if (!file) return true;
    struct mutex *lock = &file->minor->dev->mode_config.idr_mutex;
    mutex_lock(lock);
    bool held = _drm_lease_held(file, id);
    mutex_unlock(lock);
    return held;
}

u32 drm_lease_filter_crtcs(struct drm_file *file, u32 crtcs)
{
    if (!file) return crtcs;
    struct drm_master *m = drm_file_get_master(file);
    if (!m) return crtcs;
    if (m->lessor) {
        u32 mask = 0, bit = 1;
        struct drm_crtc *crtc;
        mutex_lock(&m->dev->mode_config.idr_mutex);
        drm_for_each_crtc(crtc, m->dev) {
            if (!idr_find(&m->leases, crtc->base.id)) continue;
            if (crtcs & drm_crtc_mask(crtc)) mask |= bit;
            bit <<= 1;
        }
        mutex_unlock(&m->dev->mode_config.idr_mutex);
        crtcs = mask;
    }
    drm_master_put(&m);
    return crtcs;
}

void drm_lease_destroy(struct drm_master *master)
{
    struct drm_master *lessor = master->lessor;
    if (!lessor) return;
    mutex_lock(&master->dev->mode_config.idr_mutex);
    idr_remove(&drm_lease_owner(lessor)->lessee_idr, master->lessee_id);
    list_del_init(&master->lessee_list);
    mutex_unlock(&master->dev->mode_config.idr_mutex);
    drm_master_put(&master->lessor);
}

/* Revocation empties the ID set. The file, its GEM handles and the lessee
 * ID continue to exist until close. CREATE_LEASE disallows subleasing. */
void drm_lease_revoke(struct drm_master *master)
{
    mutex_lock(&master->dev->mode_config.idr_mutex);
    struct drm_master *child;
    list_for_each_entry(child, &master->lessees, lessee_list)
        idr_destroy(&child->leases);
    idr_destroy(&master->leases);
    mutex_unlock(&master->dev->mode_config.idr_mutex);
}

static int lease_add(struct idr *ids, u32 id)
{
    int ret = idr_alloc(ids, (void *)1UL, id, id == INT32_MAX ? 0 : (int)id + 1, GFP_KERNEL);
    return ret < 0 ? ret : 0;
}

static int collect_lease(struct drm_file *file, struct idr *ids, const u32 *objects, u32 count)
{
    bool has_crtc = false, has_plane = false, has_connector = false;
    for (u32 i = 0; i < count; ++i) {
        struct drm_mode_object *obj = drm_mode_object_find(file->minor->dev, file, objects[i],
                                                           DRM_MODE_OBJECT_ANY);
        if (!obj) return -ENOENT;
        int ret = drm_mode_object_lease_required(obj->type) ? lease_add(ids, obj->id) : -EINVAL;
        if (obj->type == DRM_MODE_OBJECT_CRTC) {
            struct drm_crtc *crtc = obj_to_crtc(obj);
            has_crtc = true;
            if (!file->universal_planes) {
                if (!ret && crtc->primary) ret = lease_add(ids, crtc->primary->base.id);
                if (!ret && crtc->cursor) ret = lease_add(ids, crtc->cursor->base.id);
            }
        }
        if (obj->type == DRM_MODE_OBJECT_CONNECTOR) has_connector = true;
        if (obj->type == DRM_MODE_OBJECT_PLANE) has_plane = true;
        drm_mode_object_put(obj);
        if (ret) return ret;
    }
    if (!has_crtc || !has_connector || (file->universal_planes && !has_plane)) return -EINVAL;
    return 0;
}

static int publish_lease(struct drm_master *lessor, struct drm_master *child)
{
    struct drm_mode_config *config = &lessor->dev->mode_config;
    void *entry;
    int id;
    idr_for_each_entry(&child->leases, entry, id) {
        if (!idr_find(&config->object_idr, id)) return -ENOENT;
        struct drm_master *other;
        list_for_each_entry(other, &lessor->lessees, lessee_list)
            if (idr_find(&other->leases, id)) return -EBUSY;
    }
    id = idr_alloc(&lessor->lessee_idr, child, 1, 0, GFP_KERNEL);
    if (id < 0) return id;
    child->lessee_id = id;
    child->lessor = drm_master_get(lessor);
    list_add_tail(&child->lessee_list, &lessor->lessees);
    return 0;
}

int drm_mode_create_lease_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    struct drm_mode_create_lease *arg = data;
    if (!drm_core_check_feature(dev, DRIVER_MODESET)) return -EOPNOTSUPP;
    if (arg->flags & ~(O_CLOEXEC | O_NONBLOCK)) return -EINVAL;
    struct drm_master *lessor = drm_file_get_master(file);
    int ret = -EINVAL;
    if (!lessor || lessor->lessor) goto out;
    struct drm_master *child = drm_master_create(dev);
    if (!child) {
        ret = -ENOMEM;
        goto out;
    }
    if (arg->object_count) {
        u32 *objects = kmalloc_array(arg->object_count, sizeof(*objects), GFP_KERNEL);
        ret = -ENOMEM;
        if (!objects) goto put;
        size_t bytes = (size_t)arg->object_count * sizeof(*objects);
        if (copy_from_user(objects, u64_to_user_ptr(arg->object_ids), bytes)) ret = -EFAULT;
        else ret = collect_lease(file, &child->leases, objects, arg->object_count);
        kfree(objects);
        if (ret) goto put;
    }
    int fd = get_unused_fd_flags(arg->flags);
    if (fd < 0) {
        ret = fd;
        goto put;
    }
    mutex_lock(&dev->mode_config.idr_mutex);
    ret = publish_lease(lessor, child);
    mutex_unlock(&dev->mode_config.idr_mutex);
    if (ret) goto release_fd;

    struct file *clone = file_clone_open(file->filp);
    if (IS_ERR(clone)) {
        ret = PTR_ERR(clone);
        goto release_fd;
    }
    struct drm_file *priv = clone->private_data;
    drm_master_put(&priv->master);
    priv->master = child;
    priv->authenticated = priv->is_master = true;
    arg->fd = fd;
    arg->lessee_id = child->lessee_id;
    fd_install(fd, clone);
    goto out;

release_fd:
    put_unused_fd(fd);
put:
    drm_master_put(&child);
out:
    drm_master_put(&lessor);
    return ret;
}

int drm_mode_list_lessees_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    struct drm_mode_list_lessees *arg = data;
    if (arg->pad) return -EINVAL;
    if (!drm_core_check_feature(dev, DRIVER_MODESET)) return -EOPNOTSUPP;
    struct drm_master *lessor = drm_file_get_master(file), *child;
    u32 __user *ids = u64_to_user_ptr(arg->lessees_ptr);
    u32 n = 0;
    int ret = 0;
    mutex_lock(&dev->mode_config.idr_mutex);
    list_for_each_entry(child, &lessor->lessees, lessee_list) {
        if (idr_is_empty(&child->leases)) continue;
        if (n < arg->count_lessees && put_user(child->lessee_id, &ids[n])) {
            ret = -EFAULT;
            break;
        }
        ++n;
    }
    if (!ret) arg->count_lessees = n;
    mutex_unlock(&dev->mode_config.idr_mutex);
    drm_master_put(&lessor);
    return ret;
}

int drm_mode_get_lease_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    struct drm_mode_get_lease *arg = data;
    if (arg->pad) return -EINVAL;
    if (!drm_core_check_feature(dev, DRIVER_MODESET)) return -EOPNOTSUPP;
    struct drm_master *m = drm_file_get_master(file);
    u32 __user *ids = u64_to_user_ptr(arg->objects_ptr);
    u32 n = 0;
    int id, ret = 0;
    void *entry;
    mutex_lock(&dev->mode_config.idr_mutex);
    struct idr *objects = m->lessor ? &m->leases : &dev->mode_config.object_idr;
    idr_for_each_entry(objects, entry, id) {
        if (n < arg->count_objects && put_user(id, &ids[n])) {
            ret = -EFAULT;
            break;
        }
        ++n;
    }
    if (!ret) arg->count_objects = n;
    mutex_unlock(&dev->mode_config.idr_mutex);
    drm_master_put(&m);
    return ret;
}

int drm_mode_revoke_lease_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_MODESET)) return -EOPNOTSUPP;
    struct drm_mode_revoke_lease *arg = data;
    struct drm_master *lessor = drm_file_get_master(file);
    int ret = 0;
    mutex_lock(&dev->mode_config.idr_mutex);
    struct drm_master *m = idr_find(&drm_lease_owner(lessor)->lessee_idr, arg->lessee_id);
    if (!m) ret = -ENOENT;
    else if (m->lessor != lessor) ret = -EACCES;
    else idr_destroy(&m->leases);
    mutex_unlock(&dev->mode_config.idr_mutex);
    drm_master_put(&lessor);
    return ret;
}
