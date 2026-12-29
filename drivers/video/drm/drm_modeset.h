/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_MODESET_H
#define RELIEFNT_DRM_MODESET_H
#include <drm/drm_drv.h>
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_uapi.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_probe_helper.h>
#include <linux/err.h>

/* Adapter for the fixed one-to-one pipes of the current PCI drivers.
 * Keep their published IDs while the legacy register programming paths
 * still address hardware by subtracting the first object ID. */
struct drm_kms_output {
    struct drm_crtc crtc;
    struct drm_encoder encoder;
    struct drm_connector connector;
    struct drm_plane primary, cursor;
    struct drm_crtc_state crtc_state;
    struct drm_connector_state connector_state;
    struct drm_plane_state primary_state, cursor_state;
    int (*program)(struct drm_crtc *crtc, struct drm_atomic_state *state);
};

struct drm_kms_layout {
    unsigned int count;
    uint32_t crtc_id, encoder_id, connector_id, primary_id, cursor_id, type_id;
    int connector_type, encoder_type;
    const struct drm_connector_funcs *connector_funcs;
    const struct drm_connector_helper_funcs *connector_helpers;
    const struct drm_crtc_funcs *crtc_funcs;
    const struct drm_plane_funcs *primary_funcs, *cursor_funcs;
};

struct drm_kms_property {
    uint32_t id;
    const char *name;
    uint32_t flags, count;
    uint64_t values[2]; /* endpoints or object type */
    const struct drm_prop_enum_list *enums;
};

/* Borrowed only under execution ownership. Use drm_mode_object_find()
 * when retaining the object across a release or a scheduling boundary. */
struct drm_mode_object *drm_kms_lookup(struct drm_device *dev, struct drm_file *file,
                                       uint32_t id, uint32_t type);
int drm_mode_object_register(struct drm_device *dev, struct drm_mode_object *obj,
                             uint32_t id, uint32_t type, void (*release)(struct drm_mode_object *));
int drm_kms_atomic_ioctl(struct task *task, struct drm_file *file, const struct drm_mode_atomic *arg);
int drm_kms_atomic_properties_init(struct drm_device *dev, uint32_t first_id);
int drm_kms_check_single(struct drm_device *dev, struct drm_atomic_state *state);
int drm_kms_commit_single(struct drm_device *dev, struct drm_atomic_state *state, bool nonblock);
bool drm_kms_drain_commit(struct drm_device *dev);
void drm_kms_cancel_commit(struct drm_device *dev, struct drm_file *file);
void drm_kms_readout_single(struct drm_kms_output *out, struct drm_property_blob *mode,
                            bool active, struct drm_framebuffer *fb, uint32_t x, uint32_t y);
struct drm_pending_vblank_event *drm_kms_reserve_flip(struct drm_file *file, struct drm_crtc *crtc,
                                                      uint64_t user_data);
int drm_atomic_import_property(struct drm_atomic_state *state, struct drm_mode_object *obj,
                               struct drm_property *property, uint64_t value);
int drm_kms_check_plane(const struct drm_plane_state *plane);
void drm_atomic_clear_objects(struct drm_atomic_state *state);
void drm_atomic_readout_properties(struct drm_device *dev);
int drm_plane_type_property_init(struct drm_device *dev, uint32_t id);
int drm_kms_init_outputs(struct drm_device *dev, const struct drm_kms_layout *layout);
int drm_kms_probe_connectors(const struct drm_device *dev);
void drm_modes_destroy_list(struct drm_device *dev, struct list_head *head);
void drm_kms_virtual_mode(struct drm_display_mode *mode, unsigned width, unsigned height,
                          bool preferred);
int drm_kms_add_modes(struct drm_connector *conn, const struct drm_display_mode *modes,
                       unsigned int count);
int drm_kms_property_create(struct drm_device *dev, const struct drm_kms_property *spec,
                            struct drm_property **out);
int drm_kms_property_add(struct drm_device *dev, const struct drm_kms_property *spec);
int drm_kms_attach(struct drm_mode_object *obj, uint32_t id, uint64_t value);
void drm_kms_set(struct drm_mode_object *obj, uint32_t id, uint64_t value);
int drm_kms_get_property(struct task *task, struct drm_file *file, struct drm_mode_get_property *arg);
int drm_kms_get_properties(struct task *task, struct drm_file *file, struct drm_mode_object *obj,
                           uint64_t ids, uint64_t values, uint32_t *count);
int drm_kms_blob_ioctl(struct task *task, struct drm_file *file, uint32_t command, void *data);
int drm_kms_blob_destroy(struct drm_file *file, uint32_t id);
void drm_kms_blobs_release(struct drm_file *file);
int drm_kms_update_edid(struct drm_kms_output *output, const void *data, size_t size, uint32_t property);
int drm_kms_copy_prefix(struct task *task, uint64_t address, uint32_t capacity,
                        const void *data, uint32_t count, uint32_t size);

void drm_helper_mode_fill_fb_struct(struct drm_device *dev, struct drm_framebuffer *fb,
                                    const struct drm_mode_fb_cmd2 *mode_cmd);
struct drm_framebuffer *drm_kms_owned_fb(const struct drm_file *file, uint32_t id);
int drm_kms_fb_ioctl(struct task *task, struct drm_file *file, uint32_t command, void *data,
                     uint32_t *created_fb, uint32_t *created_handle);
void drm_kms_fbs_release(struct drm_file *file);

#endif
