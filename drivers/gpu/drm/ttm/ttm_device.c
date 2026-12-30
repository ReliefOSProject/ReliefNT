/* SPDX-License-Identifier: Apache-2.0 */
#include <drm/ttm/ttm_bo.h>
#include <linux/export.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/module.h>

static LIST_HEAD(ttm_devices);
static DEFINE_MUTEX(ttm_devices_lock);

static int alloc_system(struct ttm_resource_manager *man, struct ttm_buffer_object *bo,
                        const struct ttm_place *place, struct ttm_resource **out)
{
    (void)man;
    struct ttm_resource *res = kzalloc(sizeof(*res), GFP_KERNEL);
    if (!res) return -ENOMEM;
    ttm_resource_init(bo, place, res);
    *out = res;
    return 0;
}

static void free_system(struct ttm_resource_manager *man, struct ttm_resource *res)
{
    ttm_resource_fini(man, res);
    kfree(res);
}

static const struct ttm_resource_manager_func sys_funcs = {
    .alloc = alloc_system, .free = free_system,
};

int ttm_device_init(struct ttm_device *bdev, const struct ttm_device_funcs *funcs,
                    struct device *dev, struct address_space *mapping,
                    struct drm_vma_offset_manager *vma_manager, bool dma_alloc, bool dma32)
{
    if (!bdev || !funcs || !dev || !mapping || !vma_manager) return -EINVAL;
    bdev->wq = alloc_workqueue("ttm", WQ_MEM_RECLAIM | WQ_HIGHPRI | WQ_UNBOUND, 16);
    if (!bdev->wq) return -ENOMEM;
    bdev->funcs = funcs;
    bdev->dev_mapping = mapping;
    bdev->vma_manager = vma_manager;
    spin_lock_init(&bdev->lru_lock);
    INIT_LIST_HEAD(&bdev->pinned);
    ttm_pool_init(&bdev->pool, dev, -1, dma_alloc, dma32);
    ttm_resource_manager_init(&bdev->sysman, bdev, 0);
    bdev->sysman.func = &sys_funcs;
    bdev->sysman.use_tt = true;
    ttm_set_driver_manager(bdev, TTM_PL_SYSTEM, &bdev->sysman);
    ttm_resource_manager_set_used(&bdev->sysman, true);
    mutex_lock(&ttm_devices_lock);
    list_add_tail(&bdev->device_list, &ttm_devices);
    mutex_unlock(&ttm_devices_lock);
    return 0;
}
EXPORT_SYMBOL(ttm_device_init);

void ttm_device_fini(struct ttm_device *bdev)
{
    mutex_lock(&ttm_devices_lock);
    list_del_init(&bdev->device_list);
    mutex_unlock(&ttm_devices_lock);
    destroy_workqueue(bdev->wq);
    ttm_resource_manager_set_used(&bdev->sysman, false);
    ttm_set_driver_manager(bdev, TTM_PL_SYSTEM, NULL);
    ttm_resource_manager_cleanup(&bdev->sysman);
    ttm_pool_fini(&bdev->pool);
}
EXPORT_SYMBOL(ttm_device_fini);
MODULE_DESCRIPTION("TTM buffer object and memory placement management");
MODULE_LICENSE("Apache-2.0");
