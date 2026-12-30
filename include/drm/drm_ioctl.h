/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_IOCTL_H
#define RELIEFNT_DRM_IOCTL_H
#define DRM_MAJOR 226

#include <linux/types.h>
#include <drm/drm.h>

struct file;
struct drm_device;
struct drm_file;
typedef int drm_ioctl_t(struct drm_device *dev, void *data, struct drm_file *file_priv);

enum drm_ioctl_flags {
    DRM_AUTH = 1u << 0,
    DRM_MASTER = 1u << 1,
    DRM_ROOT_ONLY = 1u << 2,
    DRM_RENDER_ALLOW = 1u << 5,
};
struct drm_ioctl_desc {
    unsigned int cmd;
    enum drm_ioctl_flags flags;
    drm_ioctl_t *func;
    const char *name;
};
#define DRM_IOCTL_NR(cmd) _IOC_NR(cmd)
#define DRM_IOCTL_DEF_DRV(suffix, callback, access) \
    [DRM_IOCTL_NR(DRM_IOCTL_##suffix) - DRM_COMMAND_BASE] = { \
        .cmd = DRM_IOCTL_##suffix, .flags = (access), .func = (callback), .name = #suffix }

/** @brief Submit a user ABI request using the open file's exact device. */
long drm_ioctl(struct file *filp, unsigned int cmd, unsigned long arg);
/** @brief Invoke a driver operation on an already copied kernel argument.
 * @param filp Retained DRM file. @param func Handler selected by the caller.
 * @param data Kernel argument. @param flags DRM authorization requirements.
 * @return Handler status or negative errno. Task context under execution ownership.
 */
long drm_ioctl_kernel(struct file *filp, drm_ioctl_t *func, void *data, u32 flags);
/** @brief Query core permissions by command number, excluding driver ranges. */
bool drm_ioctl_flags(unsigned int nr, unsigned int *flags);
int drm_noop(struct drm_device *dev, void *data, struct drm_file *file);
int drm_invalid_op(struct drm_device *dev, void *data, struct drm_file *file);
#endif
