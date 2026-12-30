/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/export.h>
#include "drm_internal.h"
#include <linux/slab.h>

/* The live object owns the other side of each exchange. In particular a
 * failed check must never destroy the state still used for scanout. */
void drm_atomic_clear_objects(struct drm_atomic_state *state)
{
    for (unsigned int i = 0; i < state->dev->mode_config.num_total_plane; ++i) {
        struct __drm_planes_state *slot = &state->planes[i];
        if (!slot->ptr) continue;
        slot->ptr->funcs->atomic_destroy_state(slot->ptr, slot->state);
        *slot = (struct __drm_planes_state){0};
    }
    for (unsigned int i = 0; i < state->dev->mode_config.num_crtc; ++i) {
        struct __drm_crtcs_state *slot = &state->crtcs[i];
        if (!slot->ptr) continue;
        drm_atomic_clear_commit(slot);
        slot->ptr->funcs->atomic_destroy_state(slot->ptr, slot->state);
        *slot = (struct __drm_crtcs_state){0};
    }
    for (unsigned int i = 0; i < state->num_connector; ++i) {
        struct __drm_connnectors_state *slot = &state->connectors[i];
        if (!slot->ptr) continue;
        slot->ptr->funcs->atomic_destroy_state(slot->ptr, slot->state);
        drm_mode_object_put(&slot->ptr->base);
        *slot = (struct __drm_connnectors_state){0};
    }
}

struct drm_crtc_state *drm_atomic_get_crtc_state(struct drm_atomic_state *state,
                                                  struct drm_crtc *crtc)
{
    if (!crtc || crtc->dev != state->dev || crtc->index >= state->dev->mode_config.num_crtc) return ERR_PTR(-EINVAL);
    struct __drm_crtcs_state *slot = &state->crtcs[crtc->index];
    if (slot->ptr) return slot->new_state;
    int ret = drm_modeset_lock(&crtc->mutex, state->acquire_ctx);
    if (ret) return ERR_PTR(ret);
    if (!crtc->funcs->atomic_duplicate_state) return ERR_PTR(-EINVAL);
    struct drm_crtc_state *next = crtc->funcs->atomic_duplicate_state(crtc);
    if (!next) return ERR_PTR(-ENOMEM);
    next->state = state;
    *slot = (struct __drm_crtcs_state){
        .ptr = crtc, .state = next, .old_state = crtc->state, .new_state = next,
    };
    return next;
}
EXPORT_SYMBOL(drm_atomic_get_crtc_state);

struct drm_plane_state *drm_atomic_get_plane_state(struct drm_atomic_state *state,
                                                  struct drm_plane *plane)
{
    if (!plane || plane->dev != state->dev || plane->index >= state->dev->mode_config.num_total_plane) return ERR_PTR(-EINVAL);
    struct __drm_planes_state *slot = &state->planes[plane->index];
    if (slot->ptr) return slot->new_state;
    int ret = drm_modeset_lock(&plane->mutex, state->acquire_ctx);
    if (ret) return ERR_PTR(ret);
    if (!plane->funcs->atomic_duplicate_state) return ERR_PTR(-EINVAL);
    struct drm_plane_state *next = plane->funcs->atomic_duplicate_state(plane);
    if (!next) return ERR_PTR(-ENOMEM);
    next->state = state;
    *slot = (struct __drm_planes_state){
        .ptr = plane, .state = next, .old_state = plane->state, .new_state = next,
    };
    if (next->crtc) {
        struct drm_crtc_state *cs = drm_atomic_get_crtc_state(state, next->crtc);
        if (IS_ERR(cs)) return ERR_PTR(PTR_ERR(cs));
        cs->planes_changed = true;
    }
    return next;
}
EXPORT_SYMBOL(drm_atomic_get_plane_state);

struct drm_connector_state *drm_atomic_get_connector_state(struct drm_atomic_state *state,
                                                  struct drm_connector *conn)
{
    if (!conn || conn->dev != state->dev) return ERR_PTR(-EINVAL);
    struct drm_mode_config *cfg = &state->dev->mode_config;
    int ret = drm_modeset_lock(&cfg->connection_mutex, state->acquire_ctx);
    if (ret) return ERR_PTR(ret);
    if (conn->index >= state->num_connector) {
        unsigned int size = cfg->num_connector;
        if (size <= conn->index) size = conn->index + 1;
        struct __drm_connnectors_state *slots = kcalloc(size, sizeof(*slots), GFP_KERNEL);
        if (!slots) return ERR_PTR(-ENOMEM);
        if (state->connectors)
            __builtin_memcpy(slots, state->connectors, state->num_connector * sizeof(*slots));
        kfree(state->connectors);
        state->connectors = slots;
        state->num_connector = size;
    }
    struct __drm_connnectors_state *slot = &state->connectors[conn->index];
    if (slot->ptr) return slot->new_state;
    if (!conn->funcs->atomic_duplicate_state) return ERR_PTR(-EINVAL);
    struct drm_connector_state *next = conn->funcs->atomic_duplicate_state(conn);
    if (!next) return ERR_PTR(-ENOMEM);
    next->state = state;
    drm_mode_object_get(&conn->base);
    *slot = (struct __drm_connnectors_state){
        .ptr = conn, .state = next, .old_state = conn->state, .new_state = next,
    };
    if (next->crtc) {
        struct drm_crtc_state *cs = drm_atomic_get_crtc_state(state, next->crtc);
        if (IS_ERR(cs)) return ERR_PTR(PTR_ERR(cs));
    }
    return next;
}
EXPORT_SYMBOL(drm_atomic_get_connector_state);

int drm_atomic_set_crtc_for_plane(struct drm_plane_state *plane, struct drm_crtc *crtc)
{
    if (plane->crtc == crtc) return 0;
    struct drm_atomic_state *state = plane->state;
    struct drm_crtc_state *to = crtc ? drm_atomic_get_crtc_state(state, crtc) : NULL;
    if (IS_ERR(to)) return PTR_ERR(to);
    uint32_t mask = drm_plane_mask(plane->plane);
    if (plane->crtc) {
        struct drm_crtc_state *from = drm_atomic_get_crtc_state(state, plane->crtc);
        if (IS_ERR(from)) return PTR_ERR(from);
        from->plane_mask &= ~mask;
        from->planes_changed = true;
    }
    if (to) {
        to->plane_mask |= mask;
        to->planes_changed = true;
    }
    plane->crtc = crtc;
    return 0;
}
EXPORT_SYMBOL(drm_atomic_set_crtc_for_plane);

int drm_atomic_set_crtc_for_connector(struct drm_connector_state *conn, struct drm_crtc *crtc)
{
    if (conn->crtc == crtc) return 0;
    struct drm_atomic_state *state = conn->state;
    struct drm_crtc_state *to = crtc ? drm_atomic_get_crtc_state(state, crtc) : NULL;
    if (IS_ERR(to)) return PTR_ERR(to);
    uint32_t mask = drm_connector_mask(conn->connector);
    if (conn->crtc) {
        struct drm_crtc_state *from = drm_atomic_get_crtc_state(state, conn->crtc);
        if (IS_ERR(from)) return PTR_ERR(from);
        from->connector_mask &= ~mask;
        from->connectors_changed = true;
    }
    if (to) {
        to->connector_mask |= mask;
        to->connectors_changed = true;
    }
    conn->crtc = crtc;
    conn->best_encoder = NULL;
    return 0;
}
EXPORT_SYMBOL(drm_atomic_set_crtc_for_connector);

void drm_atomic_set_fb_for_plane(struct drm_plane_state *plane, struct drm_framebuffer *fb)
{
    if (fb) drm_framebuffer_get(fb);
    if (plane->fb) drm_framebuffer_put(plane->fb);
    plane->fb = fb;
    plane->fb_changed = true;
}
EXPORT_SYMBOL(drm_atomic_set_fb_for_plane);

int drm_atomic_set_mode_prop_for_crtc(struct drm_crtc_state *state, struct drm_property_blob *blob)
{
    if (state->mode_blob == blob) return 0;
    struct drm_display_mode mode = {0};
    if (blob) {
        if (blob->length != sizeof(struct drm_mode_modeinfo)) return -EINVAL;
        int ret = drm_mode_convert_umode(state->crtc->dev, &mode, blob->data);
        if (ret) return ret;
    }
    drm_property_blob_get(blob);
    drm_property_blob_put(state->mode_blob);
    state->mode_blob = blob;
    state->mode = state->adjusted_mode = mode;
    state->enable = blob != NULL;
    state->mode_changed = true;
    return 0;
}
EXPORT_SYMBOL(drm_atomic_set_mode_prop_for_crtc);

int drm_atomic_set_mode_for_crtc(struct drm_crtc_state *state, const struct drm_display_mode *mode)
{
    if (!mode) return drm_atomic_set_mode_prop_for_crtc(state, NULL);
    struct drm_mode_modeinfo u;
    drm_mode_convert_to_umode(&u, mode);
    struct drm_property_blob *blob = drm_property_create_blob(state->crtc->dev, sizeof(u), &u);
    if (IS_ERR(blob)) return PTR_ERR(blob);
    int ret = drm_atomic_set_mode_prop_for_crtc(state, blob);
    drm_property_blob_put(blob);
    return ret;
}
EXPORT_SYMBOL(drm_atomic_set_mode_for_crtc);
