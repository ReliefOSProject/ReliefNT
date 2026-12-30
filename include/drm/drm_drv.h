/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_DRV_H
#define RELIEFNT_DRM_DRV_H
#include <drm/drm_file.h>
#include <drm/drm_ioctl.h>
#include <linux/pci.h>
struct drm_mode_create_dumb;
struct sg_table;
struct dma_buf;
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
void drm_dev_unplug(struct drm_device *dev);
bool drm_dev_enter(struct drm_device *dev, int *idx);
void drm_dev_exit(int idx);
static inline bool drm_dev_is_unplugged(struct drm_device *dev)
{
    return __atomic_load_n(&dev->unplugged, __ATOMIC_ACQUIRE);
}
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

/** @brief Operations and capabilities shared by the DRM devices of one driver. */
struct drm_driver {
    const struct file_operations *fops;
    const char *name, *desc, *date;
    int major, minor, patchlevel;
    void (*release)(struct drm_device *dev);
    const struct drm_ioctl_desc *ioctls;
    int num_ioctls;

    struct drm_gem_object *(*gem_create_object)(struct drm_device *dev, size_t size);
    int (*prime_handle_to_fd)(struct drm_device *dev, struct drm_file *file,
                              u32 handle, u32 flags, int *prime_fd);
    int (*prime_fd_to_handle)(struct drm_device *dev, struct drm_file *file,
                              int prime_fd, u32 *handle);
    struct drm_gem_object *(*gem_prime_import)(struct drm_device *dev, struct dma_buf *dma_buf);
    struct drm_gem_object *(*gem_prime_import_sg_table)(struct drm_device *dev,
                                                        struct dma_buf_attachment *attach,
                                                        struct sg_table *sgt);
    int (*dumb_create)(struct drm_file *file_priv, struct drm_device *dev,
                       struct drm_mode_create_dumb *args);
    int (*dumb_map_offset)(struct drm_file *file_priv, struct drm_device *dev,
                           u32 handle, u64 *offset);
    uint32_t driver_features;
    int (*open)(struct drm_device *dev, struct drm_file *file);
    void (*master_set)(struct drm_device *dev, struct drm_file *file, bool new_master);
    void (*master_drop)(struct drm_device *dev, struct drm_file *file);
    void (*postclose)(struct drm_device *dev, struct drm_file *file);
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
static inline bool drm_drv_uses_atomic_modeset(struct drm_device *dev)
{
    return drm_core_check_feature(dev, DRIVER_ATOMIC) ||
           (dev->mode_config.funcs && dev->mode_config.funcs->atomic_commit);
}
#endif
