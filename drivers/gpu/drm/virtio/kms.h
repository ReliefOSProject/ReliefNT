/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_VIRTGPU_KMS_H
#define RELIEFNT_VIRTGPU_KMS_H
#include "internal.h"
extern const struct drm_crtc_funcs vg_crtc_funcs;
extern const struct drm_plane_funcs vg_primary_funcs;

int virtio_gpu_create_scanout(struct drm_gem_object *bo, u32 width, u32 height, u32 format);
int vg_modeset_init(struct drm_device *dev);
void virtio_gpu_crtc_atomic_flush(struct drm_crtc *crtc, struct drm_atomic_state *state);
struct drm_framebuffer *vg_fb_create(struct drm_device *dev, struct drm_file *file,
                                     const struct drm_mode_fb_cmd2 *cmd);
int vg_dirty_fb(struct drm_framebuffer *fb, struct drm_file *file, unsigned int flags,
                unsigned int color, struct drm_clip_rect *clips, unsigned int count);
void vg_output_unbind(struct vg_device *vg, unsigned index);

/** @brief Disable one CRTC and release its retained scanout and cursor references.
 * @param index Hardware output. @return Zero or protocol errno.
 */
int vg_output_disable(struct vg_device *vg, unsigned index);
extern const struct drm_plane_helper_funcs virtio_gpu_cursor_helper_funcs;
/** @brief Hide the host cursor before releasing its retained image backing.
 * @param output Hardware scanout. @return Zero or command/reset errno.
 */
int vg_cursor_disable(struct vg_device *vg, unsigned output);
#endif
