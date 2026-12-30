/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_ATOMIC_H
#define RELIEFNT_DRM_ATOMIC_H
#include <drm/drm_mode_config.h>
#include <linux/err.h>
#include <linux/completion.h>

/** @brief Completion points shared by the CRTC, its event and dependent commits. */
struct drm_crtc_commit {
    struct drm_crtc *crtc;
    struct kref ref;
    struct completion flip_done, hw_done, cleanup_done;
    struct list_head commit_entry;
    struct drm_pending_vblank_event *event;
    bool abort_completion;
};

void __drm_crtc_commit_free(struct kref *ref);
int drm_crtc_commit_wait(struct drm_crtc_commit *commit);

static inline struct drm_crtc_commit *drm_crtc_commit_get(struct drm_crtc_commit *commit)
{
    kref_get(&commit->ref);
    return commit;
}

static inline void drm_crtc_commit_put(struct drm_crtc_commit *commit)
{
    kref_put(&commit->ref, __drm_crtc_commit_free);
}

/* Index by hardware mask bit, including holes left by a removed object.
 * The transaction owns its candidate until swap, then owns the old state. */
struct __drm_planes_state {
    struct drm_plane *ptr;
    struct drm_plane_state *state, *old_state, *new_state;
    bool prepared, access_begun;
};
struct __drm_crtcs_state {
    struct drm_crtc *ptr;
    struct drm_crtc_state *state, *old_state, *new_state;
    struct drm_crtc_commit *commit;
    u64 last_vblank_count;
    s32 __user *out_fence_ptr;
};
struct __drm_connnectors_state {
    struct drm_connector *ptr;
    struct drm_connector_state *state, *old_state, *new_state;
};

struct drm_printer;
struct drm_private_obj;
struct drm_private_state {
    struct drm_atomic_state *state;
    struct drm_private_obj *obj;
};

struct drm_private_state_funcs {
    struct drm_private_state *(*atomic_duplicate_state)(struct drm_private_obj *obj);
    void (*atomic_destroy_state)(struct drm_private_obj *obj, struct drm_private_state *state);
    void (*atomic_print_state)(struct drm_printer *p, const struct drm_private_state *state);
};

/** @brief A shared driver resource participating in the modeset transaction. */
struct drm_private_obj {
    struct list_head head;
    struct drm_modeset_lock lock;
    struct drm_private_state *state;
    const struct drm_private_state_funcs *funcs;
};
struct __drm_private_objs_state {
    struct drm_private_obj *ptr;
    struct drm_private_state *state, *old_state, *new_state;
};

#define drm_for_each_privobj(obj, dev) \
    list_for_each_entry(obj, &(dev)->mode_config.privobj_list, head)

struct drm_atomic_state {
    struct drm_device *dev;
    struct kref ref;
    bool allow_modeset, legacy_cursor_update;
    struct drm_modeset_acquire_ctx *acquire_ctx;
    struct work_struct commit_work;
    struct drm_crtc_commit *fake_commit;
    struct __drm_planes_state *planes;
    struct __drm_crtcs_state *crtcs;
    unsigned int num_connector;
    struct __drm_connnectors_state *connectors;
    int num_private_objs;
    struct __drm_private_objs_state *private_objs;
};

void drm_atomic_private_obj_init(struct drm_device *dev, struct drm_private_obj *obj,
                                 struct drm_private_state *state,
                                 const struct drm_private_state_funcs *funcs);
void drm_atomic_private_obj_fini(struct drm_private_obj *obj);
struct drm_private_state *drm_atomic_get_private_obj_state(struct drm_atomic_state *state,
                                                           struct drm_private_obj *obj);
struct drm_private_state *drm_atomic_get_old_private_obj_state(const struct drm_atomic_state *state,
                                                               struct drm_private_obj *obj);
struct drm_private_state *drm_atomic_get_new_private_obj_state(const struct drm_atomic_state *state,
                                                               struct drm_private_obj *obj);
#define for_each_oldnew_private_obj_in_state(s, obj, old, new, i) \
    for ((i) = 0; (i) < (s)->num_private_objs; ++(i)) \
        if (((obj) = (s)->private_objs[i].ptr) && \
            ((old) = (s)->private_objs[i].old_state) && ((new) = (s)->private_objs[i].new_state))
#define for_each_new_private_obj_in_state(s, obj, new, i) \
    for ((i) = 0; (i) < (s)->num_private_objs; ++(i)) \
        if (((obj) = (s)->private_objs[i].ptr) && ((new) = (s)->private_objs[i].new_state))
#define for_each_old_private_obj_in_state(s, obj, old, i) \
    for ((i) = 0; (i) < (s)->num_private_objs; ++(i)) \
        if (((obj) = (s)->private_objs[i].ptr) && ((old) = (s)->private_objs[i].old_state))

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
    for ((i) = 0; (i) < (s)->dev->mode_config.num_total_plane; ++(i)) \
        if (((obj) = (s)->planes[i].ptr) && \
            ((new) = (s)->planes[i].new_state))
#define for_each_old_plane_in_state(s, obj, old, i) \
    for ((i) = 0; (i) < (s)->dev->mode_config.num_total_plane; ++(i)) \
        if (((obj) = (s)->planes[i].ptr) && \
            ((old) = (s)->planes[i].old_state))
#define for_each_oldnew_plane_in_state(s, obj, old, new, i) \
    for ((i) = 0; (i) < (s)->dev->mode_config.num_total_plane; ++(i)) \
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
    for ((i) = 0; (i) < (s)->dev->mode_config.num_crtc; ++(i)) \
        if (((obj) = (s)->crtcs[i].ptr) && \
            ((new) = (s)->crtcs[i].new_state))
#define for_each_old_crtc_in_state(s, obj, old, i) \
    for ((i) = 0; (i) < (s)->dev->mode_config.num_crtc; ++(i)) \
        if (((obj) = (s)->crtcs[i].ptr) && \
            ((old) = (s)->crtcs[i].old_state))
#define for_each_oldnew_crtc_in_state(s, obj, old, new, i) \
    for ((i) = 0; (i) < (s)->dev->mode_config.num_crtc; ++(i)) \
        if (((obj) = (s)->crtcs[i].ptr) && \
            ((old) = (s)->crtcs[i].old_state) && \
            ((new) = (s)->crtcs[i].new_state))

struct drm_connector_state *drm_atomic_get_connector_state(struct drm_atomic_state *state,
                                           struct drm_connector *connector);
static inline struct drm_connector_state *
drm_atomic_get_old_connector_state(const struct drm_atomic_state *state, struct drm_connector *connector)
{
    if (drm_connector_index(connector) >= state->num_connector) return NULL;
    return state->connectors[drm_connector_index(connector)].old_state;
}
static inline struct drm_connector_state *
drm_atomic_get_new_connector_state(const struct drm_atomic_state *state, struct drm_connector *connector)
{
    if (drm_connector_index(connector) >= state->num_connector) return NULL;
    return state->connectors[drm_connector_index(connector)].new_state;
}
#define for_each_new_connector_in_state(s, obj, new, i) \
    for ((i) = 0; (i) < (s)->num_connector; ++(i)) \
        if (((obj) = (s)->connectors[i].ptr) && \
            ((new) = (s)->connectors[i].new_state))
#define for_each_old_connector_in_state(s, obj, old, i) \
    for ((i) = 0; (i) < (s)->num_connector; ++(i)) \
        if (((obj) = (s)->connectors[i].ptr) && \
            ((old) = (s)->connectors[i].old_state))
#define for_each_oldnew_connector_in_state(s, obj, old, new, i) \
    for ((i) = 0; (i) < (s)->num_connector; ++(i)) \
        if (((obj) = (s)->connectors[i].ptr) && \
            ((old) = (s)->connectors[i].old_state) && \
            ((new) = (s)->connectors[i].new_state))
#endif
