/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_ATOMIC_H
#define RELIEFNT_DRM_ATOMIC_H
#include <drm/drm_mode_config.h>
#include <linux/err.h>

/* Index by hardware mask bit, including holes left by a removed object.
 * Each populated slot owns two snapshots, independent of hardware readout. */
struct __drm_planes_state {
    struct drm_plane *ptr;
    struct drm_plane_state *state, *old_state, *new_state;
    bool prepared;
};
struct __drm_crtcs_state {
    struct drm_crtc *ptr;
    struct drm_crtc_state *state, *old_state, *new_state;
};
struct __drm_connnectors_state {
    struct drm_connector *ptr;
    struct drm_connector_state *state, *old_state, *new_state;
};

struct drm_atomic_state {
    struct drm_device *dev;
    struct kref ref;
    bool allow_modeset, legacy_cursor_update;
    struct drm_modeset_acquire_ctx *acquire_ctx;
    struct __drm_planes_state planes[32];
    struct __drm_crtcs_state crtcs[32];
    struct __drm_connnectors_state connectors[32];
    struct drm_file *file_priv;
    uint32_t flags, explicit_crtcs;
    uint64_t user_data;
};

int drm_atomic_state_init(struct drm_device *dev, struct drm_atomic_state *state);
struct drm_atomic_state *drm_atomic_state_alloc(struct drm_device *dev);
struct drm_atomic_state *drm_atomic_state_get(struct drm_atomic_state *state);
void drm_atomic_state_put(struct drm_atomic_state *state);
void drm_atomic_state_clear(struct drm_atomic_state *state);
void drm_atomic_state_default_clear(struct drm_atomic_state *state);
void drm_atomic_state_default_release(struct drm_atomic_state *state);
int drm_atomic_check_only(struct drm_atomic_state *state);
int drm_atomic_commit(struct drm_atomic_state *state);
int drm_atomic_nonblocking_commit(struct drm_atomic_state *state);
int drm_atomic_add_affected_planes(struct drm_atomic_state *state, struct drm_crtc *crtc);
int drm_atomic_add_affected_connectors(struct drm_atomic_state *state, struct drm_crtc *crtc);

struct drm_plane_state *drm_atomic_get_plane_state(struct drm_atomic_state *state,
                                           struct drm_plane *plane);
static inline struct drm_plane_state *
drm_atomic_get_old_plane_state(const struct drm_atomic_state *state, struct drm_plane *plane)
{
    return state->planes[drm_plane_index(plane)].old_state;
}
static inline struct drm_plane_state *
drm_atomic_get_new_plane_state(const struct drm_atomic_state *state, struct drm_plane *plane)
{
    return state->planes[drm_plane_index(plane)].new_state;
}
#define for_each_new_plane_in_state(s, obj, new, i) \
    for ((i) = 0; (i) < 32; ++(i)) \
        if (((obj) = (s)->planes[i].ptr) && \
            ((new) = (s)->planes[i].new_state))
#define for_each_old_plane_in_state(s, obj, old, i) \
    for ((i) = 0; (i) < 32; ++(i)) \
        if (((obj) = (s)->planes[i].ptr) && \
            ((old) = (s)->planes[i].old_state))
#define for_each_oldnew_plane_in_state(s, obj, old, new, i) \
    for ((i) = 0; (i) < 32; ++(i)) \
        if (((obj) = (s)->planes[i].ptr) && \
            ((old) = (s)->planes[i].old_state) && \
            ((new) = (s)->planes[i].new_state))

struct drm_crtc_state *drm_atomic_get_crtc_state(struct drm_atomic_state *state,
                                           struct drm_crtc *crtc);
static inline struct drm_crtc_state *
drm_atomic_get_old_crtc_state(const struct drm_atomic_state *state, struct drm_crtc *crtc)
{
    return state->crtcs[drm_crtc_index(crtc)].old_state;
}
static inline struct drm_crtc_state *
drm_atomic_get_new_crtc_state(const struct drm_atomic_state *state, struct drm_crtc *crtc)
{
    return state->crtcs[drm_crtc_index(crtc)].new_state;
}
#define for_each_new_crtc_in_state(s, obj, new, i) \
    for ((i) = 0; (i) < 32; ++(i)) \
        if (((obj) = (s)->crtcs[i].ptr) && \
            ((new) = (s)->crtcs[i].new_state))
#define for_each_old_crtc_in_state(s, obj, old, i) \
    for ((i) = 0; (i) < 32; ++(i)) \
        if (((obj) = (s)->crtcs[i].ptr) && \
            ((old) = (s)->crtcs[i].old_state))
#define for_each_oldnew_crtc_in_state(s, obj, old, new, i) \
    for ((i) = 0; (i) < 32; ++(i)) \
        if (((obj) = (s)->crtcs[i].ptr) && \
            ((old) = (s)->crtcs[i].old_state) && \
            ((new) = (s)->crtcs[i].new_state))

struct drm_connector_state *drm_atomic_get_connector_state(struct drm_atomic_state *state,
                                           struct drm_connector *connector);
static inline struct drm_connector_state *
drm_atomic_get_old_connector_state(const struct drm_atomic_state *state, struct drm_connector *connector)
{
    return state->connectors[drm_connector_index(connector)].old_state;
}
static inline struct drm_connector_state *
drm_atomic_get_new_connector_state(const struct drm_atomic_state *state, struct drm_connector *connector)
{
    return state->connectors[drm_connector_index(connector)].new_state;
}
#define for_each_new_connector_in_state(s, obj, new, i) \
    for ((i) = 0; (i) < 32; ++(i)) \
        if (((obj) = (s)->connectors[i].ptr) && \
            ((new) = (s)->connectors[i].new_state))
#define for_each_old_connector_in_state(s, obj, old, i) \
    for ((i) = 0; (i) < 32; ++(i)) \
        if (((obj) = (s)->connectors[i].ptr) && \
            ((old) = (s)->connectors[i].old_state))
#define for_each_oldnew_connector_in_state(s, obj, old, new, i) \
    for ((i) = 0; (i) < 32; ++(i)) \
        if (((obj) = (s)->connectors[i].ptr) && \
            ((old) = (s)->connectors[i].old_state) && \
            ((new) = (s)->connectors[i].new_state))
#endif
