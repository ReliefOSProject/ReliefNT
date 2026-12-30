/* SPDX-License-Identifier: Apache-2.0 */
#include <drm/drm_atomic_helper.h>
#include <linux/mm.h>
#include <drm/drm_managed.h>
#include "kms.h"
#include <linux/err.h>

static bool render_ready(struct drm_device *dev)
{
    struct vg_device *vg = to_vg(dev);
    return vg->ready && vg->virgl && !vg->fault;
}

int virtio_gpu_create_scanout(struct drm_gem_object *bo, u32 width, u32 height, u32 format)
{
    struct drm_virtgpu_resource_create parameters = {
        .width = width, .height = height, .depth = 1, .array_size = 1,
        .format = format, .target = 2, .stride = width * 4,
    };
    return vg_resource_create(bo, &parameters, false);
}

static int virtio_gpu_mode_dumb_create(struct drm_file *file, struct drm_device *dev,
                                       struct drm_mode_create_dumb *args)
{
    if (args->bpp != 32) return -EINVAL;
    args->pitch = args->width * 4;
    args->size = PAGE_ALIGN((u64)args->pitch * args->height);
    struct drm_gem_object *obj = virtio_gpu_object_create(dev, args->size);
    if (IS_ERR(obj)) return PTR_ERR(obj);
    int ret;
    ret = virtio_gpu_create_scanout(obj, args->width, args->height,
                                    VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM);
    if (!ret) ret = drm_gem_handle_create(file, obj, &args->handle);
    drm_gem_object_put(obj);
    return ret;
}

static const struct virtio_device_id virtio_gpu_id_table[] = {
    { VIRTIO_ID_GPU, VIRTIO_DEV_ANY_ID }, { }
};
MODULE_DEVICE_TABLE(virtio, virtio_gpu_id_table);

static int virtio_gpu_client_restore(struct drm_client_dev *client)
{
    drm_atomic_helper_shutdown(client->dev);
    vg_kms_vt_release(client->dev);
    return 0;
}

static const struct drm_client_funcs virtio_gpu_client_funcs = {
    .owner = THIS_MODULE,
    .restore = virtio_gpu_client_restore,
    .unregister = drm_client_release,
};

DEFINE_DRM_GEM_FOPS(virtio_gpu_fops);

const struct drm_driver vg_driver = {
    .fops = &virtio_gpu_fops,
    .name = "virtio_gpu", .desc = "virtio GPU", .minor = 1,
    .gem_prime_import_sg_table = virtio_gpu_gem_prime_import_sg_table,
    .ioctls = vg_ioctls, .num_ioctls = sizeof(vg_ioctls) / sizeof(vg_ioctls[0]),
    .dumb_create = virtio_gpu_mode_dumb_create,
    .driver_features = DRIVER_GEM | DRIVER_MODESET | DRIVER_RENDER | DRIVER_ATOMIC |
                       DRIVER_SYNCOBJ | DRIVER_SYNCOBJ_TIMELINE | DRIVER_CURSOR_HOTSPOT,
    .postclose = vg_context_close,
};

static int virtio_gpu_probe(struct virtio_device *vdev)
{
    if (!vdev->config->get || !vdev->config->set)
        return -EINVAL;
    struct drm_device *dev = drm_dev_alloc(&vg_driver, vdev->dev.parent);
    if (IS_ERR(dev))
        return PTR_ERR(dev);
    struct vg_device *vg = drmm_kzalloc(dev, sizeof(*vg), GFP_KERNEL);
    if (!vg) {
        drm_dev_put(dev);
        return -ENOMEM;
    }
    dev->dev_private = vg;
    vg->drm = dev;
    vdev->priv = dev;
    int ret = vg_device_probe(dev, vdev);
    if (ret)
        goto put;
    if (!render_ready(dev))
        dev->driver_features &= ~DRIVER_RENDER;
    ret = drmm_mode_config_init(dev);
    if (!ret)
        ret = vg_modeset_init(dev);
    if (!ret)
        ret = drm_dev_register(dev, 0);
    if (!ret) {
        ret = drm_client_init(dev, &vg->client, "fbdev", &virtio_gpu_client_funcs);
        if (!ret) {
            drm_client_register(&vg->client);
            return 0;
        }
        drm_dev_unregister(dev);
    }
    vg_device_stop(dev);
put:
    vdev->priv = NULL;
    drm_dev_put(dev);
    return ret;
}

static void virtio_gpu_remove(struct virtio_device *vdev)
{
    struct drm_device *dev = vdev->priv;
    drm_dev_unplug(dev);
    drm_atomic_helper_shutdown(dev);
    vg_kms_vt_release(dev);
    vg_device_stop(dev);
    vdev->priv = NULL;
    drm_dev_put(dev);
}

static const unsigned int virtio_gpu_features[] = {
    VIRTIO_GPU_F_VIRGL, VIRTIO_GPU_F_EDID,
};
static struct virtio_driver virtio_gpu_driver = {
    .driver.name = "virtio_gpu",
    .id_table = virtio_gpu_id_table,
    .feature_table = virtio_gpu_features,
    .feature_table_size = sizeof(virtio_gpu_features) / sizeof(virtio_gpu_features[0]),
    .probe = virtio_gpu_probe,
    .remove = virtio_gpu_remove,
    .config_changed = virtio_gpu_config_changed,
};
module_virtio_driver(virtio_gpu_driver);
MODULE_LICENSE("Apache-2.0");
MODULE_DESCRIPTION("VirtIO GPU DRM/KMS driver");
