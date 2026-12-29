/* SPDX-License-Identifier: Apache-2.0 */
#include "kms.h"
#include <linux/err.h>

static bool render_ready(struct drm_device *dev)
{
    struct vg_device *vg = to_vg(dev);
    return vg->ready && vg->virgl && !vg->fault;
}

static int get_cap(struct drm_get_cap *cap)
{
    switch (cap->capability) {
    case DRM_CAP_CURSOR_WIDTH:
    case DRM_CAP_CURSOR_HEIGHT:
        cap->value = 64;
        return 0;
    case DRM_CAP_ADDFB2_MODIFIERS:
    case DRM_CAP_ASYNC_PAGE_FLIP:
        cap->value = 0;
        return 0;
    case DRM_CAP_CRTC_IN_VBLANK_EVENT:
        cap->value = 1;
        return 0;
    default:
        return -EOPNOTSUPP;
    }
}

static int dumb_init(struct drm_gem_object *bo, uint32_t width, uint32_t height,
                     uint32_t bpp, uint32_t pitch)
{
    if (bpp != 32 && bpp != 24)
        return -EINVAL;
    struct drm_virtgpu_resource_create parameters = {
        .width = width, .height = height, .depth = 1, .array_size = 1,
        .format = VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM, .target = 2, .stride = pitch,
    };
    return vg_resource_create(bo, &parameters, false);
}

static const struct pci_device_id vg_pci_ids[] = {
    {PCI_DEVICE(0x1af4, 0x1050)}, {0},
};
MODULE_DEVICE_TABLE(pci, vg_pci_ids);

const struct drm_driver vg_driver = {
    .name = "virtio_gpu", .desc = "virtio GPU", .minor = 1,
    .stop = vg_device_stop, .render_ready = render_ready,
    .ioctls = vg_ioctls, .num_ioctls = sizeof(vg_ioctls) / sizeof(vg_ioctls[0]),
    .dumb_init = dumb_init, .get_cap = get_cap,
    .driver_features = DRIVER_GEM | DRIVER_MODESET | DRIVER_RENDER | DRIVER_ATOMIC |
                       DRIVER_SYNCOBJ | DRIVER_SYNCOBJ_TIMELINE,
    .postclose = vg_context_close, .supports_sg = true,
    .kms_ioctl = vg_kms_ioctl, .kms_file_release = vg_kms_file_release,
    .modeset_init = vg_modeset_init, .kms_active = vg_kms_active,
    .kms_vt_release = vg_kms_vt_release, .connector_info = vg_connector_info,
    .retire = vg_process_retirements, .panic_prepare = vg_panic_prepare,
    .panic_damage = vg_panic_damage, .panic_present = vg_panic_present,
};

struct vg_card {
    struct drm_device drm;
    struct vg_device gpu;
};

/** @brief Allocate one controller per PCI function with DRM reference lifetime. */
static int vg_pci_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    if (pci_get_drvdata(pdev)) return -EBUSY;
    struct vg_card *card = devm_drm_dev_alloc(&pdev->dev, &vg_driver, struct vg_card, drm);
    if (IS_ERR(card)) return PTR_ERR(card);
    card->drm.dev_private = &card->gpu;
    card->gpu.drm = &card->drm;
    int rc = vg_device_probe(&card->drm, id);
    if (rc) return rc;
    rc = drm_device_publish(pdev, &card->drm);
    if (rc) vg_device_stop(&card->drm);
    return rc;
}

const struct pci_driver vg_pci_driver = {
    .name = "virtio_gpu", .id_table = vg_pci_ids, .probe = vg_pci_probe,
};
