/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_MODE_CONFIG_H
#define RELIEFNT_DRM_MODE_CONFIG_H
#include <drm/drm_connector.h>
#include <linux/mutex.h>
#include <linux/idr.h>
#include <linux/workqueue.h>
#include <drm/drm_crtc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_property.h>

struct drm_atomic_state;
struct drm_mode_config_funcs {
    enum drm_mode_status (*mode_valid)(struct drm_device *dev, const struct drm_display_mode *mode);
    int (*atomic_check)(struct drm_device *dev, struct drm_atomic_state *state);
    int (*atomic_commit)(struct drm_device *dev, struct drm_atomic_state *state, bool nonblock);
    struct drm_atomic_state *(*atomic_state_alloc)(struct drm_device *dev);
    void (*atomic_state_clear)(struct drm_atomic_state *state);
    void (*atomic_state_free)(struct drm_atomic_state *state);
    struct drm_framebuffer *(*fb_create)(struct drm_device *dev, struct drm_file *file,
                                         const struct drm_mode_fb_cmd2 *mode_cmd);
};

struct drm_mode_config {
    struct mutex mutex;
    struct drm_modeset_lock connection_mutex;
    struct drm_modeset_acquire_ctx *acquire_ctx;
    uint32_t min_width, min_height, max_width, max_height;
    uint32_t preferred_depth, prefer_shadow;
    uint32_t cursor_width, cursor_height;
    bool async_page_flip;
    bool fb_modifiers_not_supported;
    bool quirk_addfb_prefer_host_byte_order;
    const struct drm_mode_config_funcs *funcs;
    const struct drm_mode_config_helper_funcs *helper_private;
    unsigned int num_crtc, num_encoder, num_connector, num_total_plane;
    struct mutex fb_lock;
    int num_fb;
    struct list_head fb_list;
    struct list_head crtc_list, encoder_list, connector_list, plane_list;
    struct list_head privobj_list;
    spinlock_t connector_list_lock;
    struct mutex idr_mutex;
    struct idr object_idr;
    struct mutex blob_lock;
    struct list_head property_blob_list;
    struct list_head property_list;
    struct drm_property *plane_type_property, *dpms_property, *edid_property;
    struct drm_property *tile_property, *path_property, *link_status_property;
    struct drm_property *non_desktop_property;
    struct drm_property *prop_active, *prop_mode_id, *prop_crtc_id, *prop_fb_id;
    struct drm_property *prop_src_x, *prop_src_y, *prop_src_w, *prop_src_h;
    struct drm_property *prop_crtc_x, *prop_crtc_y, *prop_crtc_w, *prop_crtc_h;
    struct drm_property *prop_fb_damage_clips;
    struct drm_property *degamma_lut_property, *degamma_lut_size_property;
    struct drm_property *ctm_property, *gamma_lut_property, *gamma_lut_size_property;
    struct drm_property *prop_in_fence_fd, *prop_out_fence_ptr;
    struct drm_property *suggested_x_property, *suggested_y_property;
};

int drm_mode_config_init(struct drm_device *dev);
int drmm_mode_config_init(struct drm_device *dev);
void drm_mode_config_reset(struct drm_device *dev);
void drm_mode_config_cleanup(struct drm_device *dev);
#endif
