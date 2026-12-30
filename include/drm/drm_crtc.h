/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_CRTC_H
#define RELIEFNT_DRM_CRTC_H
#include <drm/drm_plane.h>
#include <drm/drm_modes.h>
#include <linux/ktime.h>
#include <linux/spinlock.h>

struct drm_crtc;
struct drm_pending_vblank_event;
struct drm_crtc_state {
    struct drm_crtc *crtc;
    struct drm_atomic_state *state;
    bool enable, active;
    bool planes_changed, mode_changed, active_changed, connectors_changed;
    uint32_t plane_mask, connector_mask, encoder_mask;
    struct drm_display_mode mode, adjusted_mode;
    struct drm_property_blob *mode_blob, *degamma_lut, *ctm, *gamma_lut;
    bool color_mgmt_changed;
    struct drm_pending_vblank_event *event;
    struct drm_crtc_commit *commit;
    bool no_vblank;
};

static inline bool drm_atomic_crtc_needs_modeset(const struct drm_crtc_state *state)
{
    return state->mode_changed || state->active_changed || state->connectors_changed;
}
struct drm_mode_set {
    struct drm_framebuffer *fb;
    struct drm_crtc *crtc;
    struct drm_display_mode *mode;
    uint32_t x, y;
    struct drm_connector **connectors;
    size_t num_connectors;
};
struct drm_crtc_funcs {
    int (*atomic_set_property)(struct drm_crtc *crtc, struct drm_crtc_state *state,
                               struct drm_property *property, u64 value);
    int (*atomic_get_property)(struct drm_crtc *crtc, const struct drm_crtc_state *state,
                               struct drm_property *property, u64 *value);
    void (*reset)(struct drm_crtc *crtc);
    struct drm_crtc_state *(*atomic_duplicate_state)(struct drm_crtc *crtc);
    void (*atomic_destroy_state)(struct drm_crtc *crtc, struct drm_crtc_state *state);
    void (*destroy)(struct drm_crtc *crtc);
    int (*set_config)(struct drm_mode_set *set, struct drm_modeset_acquire_ctx *ctx);
    int (*gamma_set)(struct drm_crtc *crtc, u16 *r, u16 *g, u16 *b, u32 size,
                     struct drm_modeset_acquire_ctx *ctx);
    int (*enable_vblank)(struct drm_crtc *crtc);
    void (*disable_vblank)(struct drm_crtc *crtc);
    u32 (*get_vblank_counter)(struct drm_crtc *crtc);
    bool (*get_vblank_timestamp)(struct drm_crtc *crtc, int *max_error,
                                 ktime_t *vblank_time, bool in_vblank_irq);
    int (*cursor_set)(struct drm_crtc *crtc, struct drm_file *file, u32 handle, u32 width, u32 height);
    int (*cursor_set2)(struct drm_crtc *crtc, struct drm_file *file, u32 handle, u32 width,
                       u32 height, s32 hot_x, s32 hot_y);
    int (*cursor_move)(struct drm_crtc *crtc, int x, int y);
    int (*page_flip_target)(struct drm_crtc *crtc, struct drm_framebuffer *fb,
                            struct drm_pending_vblank_event *event, u32 flags, u32 target,
                            struct drm_modeset_acquire_ctx *ctx);
    int (*page_flip)(struct drm_crtc *crtc, struct drm_framebuffer *fb,
                     struct drm_pending_vblank_event *event, uint32_t flags,
                     struct drm_modeset_acquire_ctx *ctx);
};

struct drm_crtc {
    struct drm_modeset_lock mutex;
    struct drm_mode_object base;
    char *name;
    const struct drm_crtc_funcs *funcs;
    const struct drm_crtc_helper_funcs *helper_private;
    struct drm_device *dev;
    struct list_head head;
    struct drm_crtc_state *state;
    unsigned int fence_context;
    spinlock_t fence_lock;
    unsigned long fence_seqno;
    char timeline_name[32];
    spinlock_t commit_lock;
    struct list_head commit_list;
    unsigned int index;
    struct drm_plane *primary, *cursor;
    bool enabled;
    uint32_t x, y, gamma_size;
    u16 *gamma_store;
    int cursor_x, cursor_y;
    struct drm_display_mode mode;
    struct drm_object_properties properties;
};

static inline unsigned int drm_crtc_index(const struct drm_crtc *crtc) { return crtc->index; }
static inline uint32_t drm_crtc_mask(const struct drm_crtc *crtc) { return 1u << crtc->index; }
#define drm_for_each_crtc(crtc, dev) \
    list_for_each_entry(crtc, &(dev)->mode_config.crtc_list, head)
int drm_crtc_init_with_planes(struct drm_device *dev, struct drm_crtc *crtc,
                              struct drm_plane *primary, struct drm_plane *cursor,
                              const struct drm_crtc_funcs *funcs, const char *name, ...);
struct drm_crtc *drm_crtc_from_index(struct drm_device *dev, int idx);
void drm_crtc_cleanup(struct drm_crtc *crtc);
#define obj_to_crtc(obj) container_of(obj, struct drm_crtc, base)
static inline struct drm_crtc *drm_crtc_find(struct drm_device *dev,
                                            struct drm_file *file, u32 id)
{
    struct drm_mode_object *obj = drm_mode_object_find(dev, file, id, DRM_MODE_OBJECT_CRTC);
    return obj ? obj_to_crtc(obj) : NULL;
}
#endif
