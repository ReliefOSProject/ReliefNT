/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_MODESET_H
#define RELIEFNT_DRM_MODESET_H
#include <drm/drm_drv.h>
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_uapi.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_probe_helper.h>
#include <linux/err.h>

bool drm_mode_object_lease_required(u32 type);
int __drm_mode_object_add(struct drm_device *dev, struct drm_mode_object *obj,
                          u32 type, bool publish, void (*release)(struct kref *));
int drm_mode_object_add(struct drm_device *dev, struct drm_mode_object *obj, u32 type);
void drm_mode_object_register(struct drm_device *dev, struct drm_mode_object *obj);
int drm_mode_create_standard_properties(struct drm_device *dev);
void drm_atomic_clear_commit(struct __drm_crtcs_state *slot);
void drm_atomic_wait_for_commits(struct drm_device *dev);
struct drm_pending_vblank_event *drm_kms_reserve_flip(struct drm_file *file, struct drm_crtc *crtc,
                                                      uint64_t user_data);
int drm_atomic_set_property(struct drm_atomic_state *state, struct drm_file *file,
                            struct drm_mode_object *obj,
                               struct drm_property *property, uint64_t value, bool async_flip);
int drm_kms_check_plane(const struct drm_plane_state *plane);
void drm_atomic_clear_objects(struct drm_atomic_state *state);
int drm_atomic_get_property(struct drm_mode_object *obj, struct drm_property *property, u64 *value);
int drm_kms_probe_connectors(const struct drm_device *dev);
void drm_modes_destroy_list(struct drm_device *dev, struct list_head *head);
int drm_kms_get_properties(struct task_struct *task, struct drm_file *file, struct drm_mode_object *obj,
                           uint64_t ids, uint64_t values, uint32_t *count);
int drm_kms_blob_destroy(struct drm_file *file, uint32_t id);
void drm_property_destroy_user_blobs(struct drm_device *dev, struct drm_file *file);
int drm_kms_copy_prefix(struct task_struct *task, uint64_t address, uint32_t capacity,
                        const void *data, uint32_t count, uint32_t size);

void drm_helper_mode_fill_fb_struct(struct drm_device *dev, struct drm_framebuffer *fb,
                                    const struct drm_mode_fb_cmd2 *mode_cmd);
struct drm_framebuffer *drm_internal_framebuffer_create(struct drm_device *dev,
                                                        const struct drm_mode_fb_cmd2 *arg,
                                                        struct drm_file *file);
int drm_wait_vblank_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_crtc_get_sequence_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_crtc_queue_sequence_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_mode_obj_set_property_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_connector_property_set_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_mode_cursor_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_mode_cursor2_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
void drm_kms_fbs_release(struct drm_file *file);

#endif
