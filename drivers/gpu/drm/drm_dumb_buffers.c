/* SPDX-License-Identifier: Apache-2.0 */
#include "drm_internal.h"
#include <linux/mm.h>

/** @brief Check the common 32-bit geometry before a driver selects its layout. */
int drm_mode_create_dumb(struct drm_device *dev, struct drm_mode_create_dumb *args,
                         struct drm_file *file)
{
    if (!dev->driver->dumb_create) return -ENOSYS;
    if (!args->width || !args->height || !args->bpp || args->bpp > UINT32_MAX - 8)
        return -EINVAL;
    u32 cpp = (args->bpp + 7) / 8;
    if (args->width > UINT32_MAX / cpp) return -EINVAL;
    u32 row = args->width * cpp;
    if (args->height > UINT32_MAX / row || !PAGE_ALIGN(row * args->height))
        return -EINVAL;
    args->handle = 0;
    args->pitch = 0;
    args->size = 0;
    return dev->driver->dumb_create(file, dev, args);
}

int drm_mode_create_dumb_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    return drm_mode_create_dumb(dev, data, file);
}

int drm_mode_mmap_dumb_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    struct drm_mode_map_dumb *args = data;
    if (!dev->driver->dumb_create) return -ENOSYS;
    if (dev->driver->dumb_map_offset)
        return dev->driver->dumb_map_offset(file, dev, args->handle, &args->offset);
    return drm_gem_dumb_map_offset(file, dev, args->handle, &args->offset);
}

int drm_mode_destroy_dumb(struct drm_device *dev, u32 handle, struct drm_file *file)
{
    return dev->driver->dumb_create ? drm_gem_handle_delete(file, handle) : -ENOSYS;
}

int drm_mode_destroy_dumb_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    struct drm_mode_destroy_dumb *args = data;
    return drm_mode_destroy_dumb(dev, args->handle, file);
}
