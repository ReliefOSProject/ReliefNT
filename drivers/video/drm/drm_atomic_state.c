/* SPDX-License-Identifier: Apache-2.0 */
#include "drm_internal.h"
#include <linux/slab.h>

/* Display objects are static under execution ownership. A framebuffer or
 * blob, however, can outlive its creating file and must be pinned by each
 * old/new snapshot independently, including during a failed transaction. */
void drm_atomic_clear_objects(struct drm_atomic_state *state)
{
    for (unsigned i = 0; i < 32; ++i) {
        struct __drm_planes_state *p = &state->planes[i];
        struct __drm_crtcs_state *c = &state->crtcs[i];
        if (p->ptr) {
            if (p->old_state->fb) drm_framebuffer_put(p->old_state->fb);
            if (p->new_state->fb) drm_framebuffer_put(p->new_state->fb);
            drm_property_blob_put(p->old_state->fb_damage_clips);
            drm_property_blob_put(p->new_state->fb_damage_clips);
            kfree(p->old_state);
            *p = (struct __drm_planes_state){0};
        }
        if (c->ptr) {
            drm_property_blob_put(c->old_state->mode_blob);
            drm_property_blob_put(c->new_state->mode_blob);
            kfree(c->old_state);
            *c = (struct __drm_crtcs_state){0};
        }
        kfree(state->connectors[i].old_state);
        state->connectors[i] = (struct __drm_connnectors_state){0};
    }
}

struct drm_crtc_state *drm_atomic_get_crtc_state(struct drm_atomic_state *state,
                                                  struct drm_crtc *crtc)
{
    if (!crtc || crtc->dev != state->dev || crtc->index >= 32) return ERR_PTR(-EINVAL);
    struct __drm_crtcs_state *slot = &state->crtcs[crtc->index];
    if (slot->ptr) return slot->new_state;
    struct drm_crtc_state *old = kcalloc(2, sizeof(*old), GFP_KERNEL);
    if (!old) return ERR_PTR(-ENOMEM);
    *old = crtc->state ? *crtc->state : (struct drm_crtc_state){
        .crtc = crtc, .active = crtc->enabled, .enable = crtc->enabled,
        .mode = crtc->mode, .adjusted_mode = crtc->mode,
    };
    old->state = state;
    drm_property_blob_get(old->mode_blob);
    struct drm_crtc_state *next = old + 1;
    *next = *old;
    next->event = NULL;
    next->mode_changed = next->active_changed = false;
    next->planes_changed = next->connectors_changed = false;
    drm_property_blob_get(next->mode_blob);
    *slot = (struct __drm_crtcs_state){
        .ptr = crtc, .state = next, .old_state = old, .new_state = next,
    };
    return next;
}

struct drm_plane_state *drm_atomic_get_plane_state(struct drm_atomic_state *state,
                                                    struct drm_plane *plane)
{
    if (!plane || plane->dev != state->dev || plane->index >= 32) return ERR_PTR(-EINVAL);
    struct __drm_planes_state *slot = &state->planes[plane->index];
    if (slot->ptr) return slot->new_state;
    struct drm_plane_state *old = kcalloc(2, sizeof(*old), GFP_KERNEL);
    if (!old) return ERR_PTR(-ENOMEM);
    *old = plane->state ? *plane->state : (struct drm_plane_state){
        .plane = plane, .crtc = plane->crtc, .fb = plane->fb,
    };
    old->state = state;
    if (old->crtc) {
        struct drm_crtc_state *crtc = drm_atomic_get_crtc_state(state, old->crtc);
        if (IS_ERR(crtc)) {
            kfree(old);
            return ERR_PTR(PTR_ERR(crtc));
        }
        crtc->planes_changed = true;
    }
    if (old->fb) drm_framebuffer_get(old->fb);
    drm_property_blob_get(old->fb_damage_clips);
    struct drm_plane_state *next = old + 1;
    *next = *old;
    if (next->fb) drm_framebuffer_get(next->fb);
    next->fb_changed = false;
    next->fb_damage_clips = NULL;
    *slot = (struct __drm_planes_state){
        .ptr = plane, .state = next, .old_state = old, .new_state = next,
    };
    return next;
}

struct drm_connector_state *drm_atomic_get_connector_state(struct drm_atomic_state *state,
                                                            struct drm_connector *conn)
{
    if (!conn || conn->dev != state->dev || conn->index >= 32) return ERR_PTR(-EINVAL);
    struct __drm_connnectors_state *slot = &state->connectors[conn->index];
    if (slot->ptr) return slot->new_state;
    struct drm_connector_state *old = kcalloc(2, sizeof(*old), GFP_KERNEL);
    if (!old) return ERR_PTR(-ENOMEM);
    *old = conn->state ? *conn->state : (struct drm_connector_state){
        .connector = conn, .crtc = conn->encoder ? conn->encoder->crtc : NULL,
        .best_encoder = conn->encoder,
    };
    old->state = state;
    if (old->crtc) {
        struct drm_crtc_state *crtc = drm_atomic_get_crtc_state(state, old->crtc);
        if (IS_ERR(crtc)) {
            kfree(old);
            return ERR_PTR(PTR_ERR(crtc));
        }
    }
    struct drm_connector_state *next = old + 1;
    *next = *old;
    *slot = (struct __drm_connnectors_state){
        .ptr = conn, .state = next, .old_state = old, .new_state = next,
    };
    return next;
}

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

void drm_atomic_set_fb_for_plane(struct drm_plane_state *plane, struct drm_framebuffer *fb)
{
    if (fb) drm_framebuffer_get(fb);
    if (plane->fb) drm_framebuffer_put(plane->fb);
    plane->fb = fb;
    plane->fb_changed = true;
}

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
