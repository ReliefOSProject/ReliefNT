/* SPDX-License-Identifier: Apache-2.0 */
#include "drm_internal.h"
#include <drm/drm_atomic_state_helper.h>
#include <linux/dma-fence.h>
#include <linux/export.h>
#include <linux/slab.h>

/** @brief Initialize the base of a zeroed crtc state. */
void __drm_atomic_helper_crtc_state_reset(struct drm_crtc_state *state, struct drm_crtc *crtc)
{
    state->crtc = crtc;
}
EXPORT_SYMBOL(__drm_atomic_helper_crtc_state_reset);

/** @brief Install the initial state supplied by a crtc driver. */
void __drm_atomic_helper_crtc_reset(struct drm_crtc *crtc, struct drm_crtc_state *state)
{
    if (state) __drm_atomic_helper_crtc_state_reset(state, crtc);
    crtc->state = state;
}
EXPORT_SYMBOL(__drm_atomic_helper_crtc_reset);

/** @brief Reset a crtc that uses the base state type. */
void drm_atomic_helper_crtc_reset(struct drm_crtc *crtc)
{
    if (crtc->state) crtc->funcs->atomic_destroy_state(crtc, crtc->state);
    __drm_atomic_helper_crtc_reset(crtc, kzalloc(sizeof(*crtc->state), GFP_KERNEL));
}
EXPORT_SYMBOL(drm_atomic_helper_crtc_reset);

/** @brief Copy persistent crtc properties and acquire their references. */
void __drm_atomic_helper_crtc_duplicate_state(struct drm_crtc *crtc, struct drm_crtc_state *state)
{
    *state = *crtc->state;
    state->state = NULL;
    state->commit = NULL;
    drm_property_blob_get(state->mode_blob);
    drm_property_blob_get(state->degamma_lut);
    drm_property_blob_get(state->ctm);
    drm_property_blob_get(state->gamma_lut);
    state->color_mgmt_changed = false;
    state->event = NULL;
    state->mode_changed = false;
    state->active_changed = false;
    state->planes_changed = false;
    state->connectors_changed = false;
}
EXPORT_SYMBOL(__drm_atomic_helper_crtc_duplicate_state);

/** @brief Duplicate the current crtc state for an atomic transaction. */
struct drm_crtc_state *drm_atomic_helper_crtc_duplicate_state(struct drm_crtc *crtc)
{
    if (!crtc->state) return NULL;
    struct drm_crtc_state *state = kmalloc(sizeof(*state), GFP_KERNEL);
    if (state) __drm_atomic_helper_crtc_duplicate_state(crtc, state);
    return state;
}
EXPORT_SYMBOL(drm_atomic_helper_crtc_duplicate_state);

/** @brief Drop references in a driver-embedded crtc state. */
void __drm_atomic_helper_crtc_destroy_state(struct drm_crtc_state *state)
{
    if (state->commit) drm_crtc_commit_put(state->commit);
    drm_property_blob_put(state->mode_blob);
    drm_property_blob_put(state->degamma_lut);
    drm_property_blob_put(state->ctm);
    drm_property_blob_put(state->gamma_lut);
}
EXPORT_SYMBOL(__drm_atomic_helper_crtc_destroy_state);

/** @brief Release a base crtc state after replacement or rollback. */
void drm_atomic_helper_crtc_destroy_state(struct drm_crtc *crtc, struct drm_crtc_state *state)
{
    (void)crtc;
    __drm_atomic_helper_crtc_destroy_state(state);
    kfree(state);
}
EXPORT_SYMBOL(drm_atomic_helper_crtc_destroy_state);

/** @brief Initialize the base of a zeroed plane state. */
void __drm_atomic_helper_plane_state_reset(struct drm_plane_state *state, struct drm_plane *plane)
{
    state->plane = plane;
    state->rotation = DRM_MODE_ROTATE_0;
}
EXPORT_SYMBOL(__drm_atomic_helper_plane_state_reset);

/** @brief Install the initial state supplied by a plane driver. */
void __drm_atomic_helper_plane_reset(struct drm_plane *plane, struct drm_plane_state *state)
{
    if (state) __drm_atomic_helper_plane_state_reset(state, plane);
    plane->state = state;
}
EXPORT_SYMBOL(__drm_atomic_helper_plane_reset);

/** @brief Reset a plane that uses the base state type. */
void drm_atomic_helper_plane_reset(struct drm_plane *plane)
{
    if (plane->state) plane->funcs->atomic_destroy_state(plane, plane->state);
    __drm_atomic_helper_plane_reset(plane, kzalloc(sizeof(*plane->state), GFP_KERNEL));
}
EXPORT_SYMBOL(drm_atomic_helper_plane_reset);

/** @brief Copy persistent plane properties and acquire their references. */
void __drm_atomic_helper_plane_duplicate_state(struct drm_plane *plane, struct drm_plane_state *state)
{
    *state = *plane->state;
    state->state = NULL;
    state->commit = NULL;
    if (state->fb) drm_framebuffer_get(state->fb);
    state->fence = NULL;
    state->fb_damage_clips = NULL;
    state->fb_changed = false;
}
EXPORT_SYMBOL(__drm_atomic_helper_plane_duplicate_state);

/** @brief Duplicate the current plane state for an atomic transaction. */
struct drm_plane_state *drm_atomic_helper_plane_duplicate_state(struct drm_plane *plane)
{
    if (!plane->state) return NULL;
    struct drm_plane_state *state = kmalloc(sizeof(*state), GFP_KERNEL);
    if (state) __drm_atomic_helper_plane_duplicate_state(plane, state);
    return state;
}
EXPORT_SYMBOL(drm_atomic_helper_plane_duplicate_state);

/** @brief Drop references in a driver-embedded plane state. */
void __drm_atomic_helper_plane_destroy_state(struct drm_plane_state *state)
{
    if (state->commit) drm_crtc_commit_put(state->commit);
    if (state->fb) drm_framebuffer_put(state->fb);
    dma_fence_put(state->fence);
    drm_property_blob_put(state->fb_damage_clips);
}
EXPORT_SYMBOL(__drm_atomic_helper_plane_destroy_state);

/** @brief Release a base plane state after replacement or rollback. */
void drm_atomic_helper_plane_destroy_state(struct drm_plane *plane, struct drm_plane_state *state)
{
    (void)plane;
    __drm_atomic_helper_plane_destroy_state(state);
    kfree(state);
}
EXPORT_SYMBOL(drm_atomic_helper_plane_destroy_state);

/** @brief Initialize the base of a zeroed connector state. */
void __drm_atomic_helper_connector_state_reset(struct drm_connector_state *state, struct drm_connector *connector)
{
    state->connector = connector;
}
EXPORT_SYMBOL(__drm_atomic_helper_connector_state_reset);

/** @brief Install the initial state supplied by a connector driver. */
void __drm_atomic_helper_connector_reset(struct drm_connector *connector, struct drm_connector_state *state)
{
    if (state) __drm_atomic_helper_connector_state_reset(state, connector);
    connector->state = state;
}
EXPORT_SYMBOL(__drm_atomic_helper_connector_reset);

/** @brief Reset a connector that uses the base state type. */
void drm_atomic_helper_connector_reset(struct drm_connector *connector)
{
    if (connector->state) connector->funcs->atomic_destroy_state(connector, connector->state);
    __drm_atomic_helper_connector_reset(connector, kzalloc(sizeof(*connector->state), GFP_KERNEL));
}
EXPORT_SYMBOL(drm_atomic_helper_connector_reset);

/** @brief Copy persistent connector properties and acquire their references. */
void __drm_atomic_helper_connector_duplicate_state(struct drm_connector *connector, struct drm_connector_state *state)
{
    *state = *connector->state;
    state->state = NULL;
    state->commit = NULL;
}
EXPORT_SYMBOL(__drm_atomic_helper_connector_duplicate_state);

/** @brief Duplicate the current connector state for an atomic transaction. */
struct drm_connector_state *drm_atomic_helper_connector_duplicate_state(struct drm_connector *connector)
{
    if (!connector->state) return NULL;
    struct drm_connector_state *state = kmalloc(sizeof(*state), GFP_KERNEL);
    if (state) __drm_atomic_helper_connector_duplicate_state(connector, state);
    return state;
}
EXPORT_SYMBOL(drm_atomic_helper_connector_duplicate_state);

/** @brief Drop references in a driver-embedded connector state. */
void __drm_atomic_helper_connector_destroy_state(struct drm_connector_state *state)
{
    if (state->commit) drm_crtc_commit_put(state->commit);
}
EXPORT_SYMBOL(__drm_atomic_helper_connector_destroy_state);

/** @brief Release a base connector state after replacement or rollback. */
void drm_atomic_helper_connector_destroy_state(struct drm_connector *connector, struct drm_connector_state *state)
{
    (void)connector;
    __drm_atomic_helper_connector_destroy_state(state);
    kfree(state);
}
EXPORT_SYMBOL(drm_atomic_helper_connector_destroy_state);

void __drm_atomic_helper_private_obj_duplicate_state(struct drm_private_obj *obj,
                                                      struct drm_private_state *state)
{
    *state = *obj->state;
}
EXPORT_SYMBOL(__drm_atomic_helper_private_obj_duplicate_state);
