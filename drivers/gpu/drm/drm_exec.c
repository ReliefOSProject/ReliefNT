/* SPDX-License-Identifier: Apache-2.0 */
#include <drm/drm_exec.h>
#include <drm/drm_gem.h>
#include <linux/dma-resv.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/slab.h>

/** @brief Start a multi-object reservation, allocating lazily if the hint fails. */
void drm_exec_init(struct drm_exec *exec, u32 flags, unsigned int nr)
{
    *exec = (struct drm_exec){.flags = flags, .contended = ERR_PTR(-EAGAIN)};
    if (nr) {
        exec->objects = kmalloc_array(nr, sizeof(*exec->objects), GFP_KERNEL);
        if (exec->objects) exec->max_objects = nr;
    }
}
EXPORT_SYMBOL(drm_exec_init);

static void drop_locks(struct drm_exec *exec)
{
    while (exec->num_objects) {
        struct drm_gem_object *obj = exec->objects[--exec->num_objects];
        dma_resv_unlock(obj->resv);
        drm_gem_object_put(obj);
    }
    exec->prelocked = NULL;
}

void drm_exec_fini(struct drm_exec *exec)
{
    drop_locks(exec);
    if (!IS_ERR(exec->contended)) {
        drm_gem_object_put(exec->contended);
        ww_acquire_fini(&exec->ticket);
    }
    kfree(exec->objects);
}
EXPORT_SYMBOL(drm_exec_fini);

bool drm_exec_cleanup(struct drm_exec *exec)
{
    if (!exec->contended) {
        ww_acquire_done(&exec->ticket);
        return false;
    }
    if (IS_ERR(exec->contended)) {
        ww_acquire_init(&exec->ticket, &reservation_ww_class);
        exec->contended = NULL;
    } else {
        drop_locks(exec);
    }
    return true;
}
EXPORT_SYMBOL(drm_exec_cleanup);

static int make_room(struct drm_exec *exec)
{
    if (exec->max_objects > exec->num_objects) return 0;
    if (exec->num_objects > UINT32_MAX / 2) return -ENOMEM;
    unsigned int count = exec->num_objects ? 2 * exec->num_objects : 16;
    struct drm_gem_object **array = kmalloc_array(count, sizeof(*array), GFP_KERNEL);
    if (!array) return -ENOMEM;
    if (exec->num_objects)
        __builtin_memcpy(array, exec->objects, exec->num_objects * sizeof(*array));
    kfree(exec->objects);
    exec->objects = array;
    exec->max_objects = count;
    return 0;
}

/** @brief After contention, take the previously blocked lock first on the next pass. */
int drm_exec_lock_obj(struct drm_exec *exec, struct drm_gem_object *obj)
{
    if (!obj || !obj->resv || IS_ERR(exec->contended)) return -EINVAL;
    bool interruptible = exec->flags & DRM_EXEC_INTERRUPTIBLE_WAIT;
    if (exec->contended) {
        struct drm_gem_object *first = exec->contended;
        exec->contended = NULL;
        int ret = make_room(exec);
        if (!ret) {
            if (interruptible)
                ret = dma_resv_lock_slow_interruptible(first->resv, &exec->ticket);
            else dma_resv_lock_slow(first->resv, &exec->ticket);
        }
        if (ret) {
            drm_gem_object_put(first);
            return ret;
        }
        exec->objects[exec->num_objects++] = first;
        exec->prelocked = first;
    }
    if (exec->prelocked == obj) {
        exec->prelocked = NULL;
        return 0;
    }
    int ret = make_room(exec);
    if (ret) return ret;
    ret = interruptible ? dma_resv_lock_interruptible(obj->resv, &exec->ticket) :
                          dma_resv_lock(obj->resv, &exec->ticket);
    if (ret == -EALREADY && (exec->flags & DRM_EXEC_IGNORE_DUPLICATES)) return 0;
    if (ret && ret != -EDEADLK) return ret;
    drm_gem_object_get(obj);
    if (ret) exec->contended = obj;
    else exec->objects[exec->num_objects++] = obj;
    return ret;
}
EXPORT_SYMBOL(drm_exec_lock_obj);

void drm_exec_unlock_obj(struct drm_exec *exec, struct drm_gem_object *obj)
{
    for (unsigned i = exec->num_objects; i > 0; --i) {
        if (exec->objects[i - 1] != obj) continue;
        if (exec->prelocked == obj) exec->prelocked = NULL;
        --exec->num_objects;
        for (unsigned j = i - 1; j < exec->num_objects; ++j)
            exec->objects[j] = exec->objects[j + 1];
        dma_resv_unlock(obj->resv);
        drm_gem_object_put(obj);
        break;
    }
}
EXPORT_SYMBOL(drm_exec_unlock_obj);

int drm_exec_prepare_obj(struct drm_exec *exec, struct drm_gem_object *obj, unsigned int num_fences)
{
    int ret = drm_exec_lock_obj(exec, obj);
    if (ret || !num_fences) return ret;
    ret = dma_resv_reserve_fences(obj->resv, num_fences);
    if (ret) drm_exec_unlock_obj(exec, obj);
    return ret;
}
EXPORT_SYMBOL(drm_exec_prepare_obj);

int drm_exec_prepare_array(struct drm_exec *exec, struct drm_gem_object **objects,
                           unsigned int count, unsigned int num_fences)
{
    for (unsigned i = 0; i < count; ++i) {
        int ret = drm_exec_prepare_obj(exec, objects[i], num_fences);
        if (ret) return ret;
    }
    return 0;
}
EXPORT_SYMBOL(drm_exec_prepare_array);
