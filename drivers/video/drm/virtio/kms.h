/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_VIRTGPU_KMS_H
#define RELIEFNT_VIRTGPU_KMS_H
#include "internal.h"
extern const struct drm_crtc_funcs vg_crtc_funcs;
extern const struct drm_plane_funcs vg_primary_funcs;
#define VG_CRTC 0x100u
#define VG_ENCODER 0x200u
#define VG_CONNECTOR 0x300u
#define VG_PLANE 0x400u
#define VG_PROP_EDID 1u
#define VG_PROP_DPMS 2u
#define VG_PROP_PLANE_TYPE 3u


int vg_modeset_init(struct drm_device *dev);
int vg_program_pipe(struct drm_crtc *crtc, struct drm_atomic_state *state);
struct drm_framebuffer *vg_fb_create(struct drm_device *dev, struct drm_file *file,
                                     const struct drm_mode_fb_cmd2 *cmd);
int vg_remove_fb(struct drm_framebuffer *fb);
int vg_dirty_fb(struct task *task, struct drm_file *file, struct drm_mode_fb_dirty_cmd *arg);
void vg_output_unbind(struct vg_device *vg, unsigned index);

/** @brief Disable one CRTC and release its retained scanout and cursor references.
 * @param index Hardware output. @return Zero or protocol errno.
 */
int vg_output_disable(struct vg_device *vg, unsigned index);
/** @brief Apply legacy CURSOR/CURSOR2 on the independent fast queue.
 * @param file Authorized owner. @param command Canonical selector.
 * @param data Copied cursor argument. @return Zero or validation/protocol errno.
 */
int vg_cursor_ioctl(struct drm_file *file,uint32_t command,void *data);
/** @brief Hide the host cursor before releasing its retained image backing.
 * @param output Hardware scanout. @return Zero or command/reset errno.
 */
int vg_cursor_disable(struct vg_device *vg, unsigned output);
#endif
