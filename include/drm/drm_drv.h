/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_DRV_H
#define RELIEFNT_DRM_DRV_H
#include <drm/drm_file.h>
#include <drm/drm_ioctl.h>
#include <linux/pci.h>
struct task;
struct graphics_connector_info;
struct sg_table;
struct dma_buf_attachment;
/** @brief Allocate an enclosing driver object with an embedded DRM device.
 * PCI devres owns the initial reference. Unregister before unbinding. The
 * enclosing allocation survives until the final DRM reference is dropped.
 */
void *__devm_drm_dev_alloc(struct device *parent, const struct drm_driver *driver,
                           size_t size, size_t offset);
#define devm_drm_dev_alloc(parent, driver, type, member) \
    ((type *)__devm_drm_dev_alloc(parent, driver, sizeof(type), offsetof(type, member)))
struct drm_device *drm_dev_alloc(const struct drm_driver *driver, struct device *parent);
int drm_dev_register(struct drm_device *dev, unsigned long flags);
void drm_dev_unregister(struct drm_device *dev);
void drm_dev_get(struct drm_device *dev);
void drm_dev_put(struct drm_device *dev);

enum drm_driver_feature {
    DRIVER_GEM = 1u << 0,
    DRIVER_MODESET = 1u << 1,
    DRIVER_RENDER = 1u << 3,
    DRIVER_ATOMIC = 1u << 4,
    DRIVER_SYNCOBJ = 1u << 5,
    DRIVER_SYNCOBJ_TIMELINE = 1u << 6,
    DRIVER_COMPUTE_ACCEL = 1u << 7,
    DRIVER_GEM_GPUVA = 1u << 8,
    DRIVER_CURSOR_HOTSPOT = 1u << 9,
};

/* Internal to the pinned DRM provider. The device owns one immutable table.
 * Task methods run under execution ownership. File methods use the exact
 * device retained by the OFD, including rollback and final close. Panic
 * methods may only use preallocated state, after other CPUs have stopped. */
struct drm_driver {
    const char *name, *desc, *date;
    int major, minor, patchlevel;
    void (*stop)(struct drm_device *dev);
    void (*release)(struct drm_device *dev);
    bool (*render_ready)(struct drm_device *dev);
    const struct drm_ioctl_desc *ioctls;
    int num_ioctls;
    void (*ioctl_rollback)(struct drm_file *file, uint32_t command, const void *data, uint32_t object);
    bool prime_bo;
    /* Only a backend that programs every DMA segment can accept split GEM storage. */
    bool supports_sg;
    /* Optional demand-mapping preparation for non-dumb BOs. */
    int (*bo_cpu_access)(struct drm_gem_object *bo);
    int (*prime_export)(struct task *task, struct drm_file *file, struct drm_prime_handle *arg);
    int (*prime_import)(struct drm_file *file, void *object, uint32_t *handle);
    struct drm_gem_object *(*gem_prime_import_sg_table)(struct drm_device *dev,
                                                        struct dma_buf_attachment *attach,
                                                        struct sg_table *sgt);
    int (*dumb_init)(struct drm_gem_object *bo, uint32_t width, uint32_t height,
                     uint32_t bpp, uint32_t pitch);
    int (*get_cap)(struct drm_get_cap *cap);
    uint32_t driver_features;
    int (*open)(struct drm_device *dev, struct drm_file *file);
    void (*postclose)(struct drm_device *dev, struct drm_file *file);
    int (*kms_ioctl)(struct task *task, struct drm_file *file, uint32_t command,
                     void *data, uint32_t *created_fb);
    void (*kms_file_release)(struct drm_file *file);
    int (*modeset_init)(struct drm_device *dev);
    bool (*kms_active)(struct drm_device *dev);
    void (*kms_vt_release)(struct drm_device *dev);
    int (*connector_info)(struct drm_device *dev, uint32_t index, struct graphics_connector_info *out);
    uint32_t (*retire)(struct drm_device *dev, uint32_t budget);
    void (*panic_prepare)(struct drm_device *dev);
    void (*panic_damage)(struct drm_device *dev, uint32_t x, uint32_t y, uint32_t width, uint32_t height);
    void (*panic_present)(struct drm_device *dev);
};

static inline bool drm_core_check_all_features(const struct drm_device *dev, uint32_t features)
{
    uint32_t supported = dev->driver_features & dev->driver->driver_features;
    return features && (supported & features) == features;
}

static inline bool drm_core_check_feature(const struct drm_device *dev, enum drm_driver_feature feature)
{
    return drm_core_check_all_features(dev, feature);
}
#endif
