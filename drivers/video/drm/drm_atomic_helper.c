/* SPDX-License-Identifier: Apache-2.0 */
#include "drm_internal.h"
#include <drm/drm_atomic_helper.h>

/** @brief Compute clipped coordinates without mutating the userspace properties. */
int drm_atomic_helper_check_plane_state(struct drm_plane_state *ps, const struct drm_crtc_state *cs,
                                        int min_scale, int max_scale, bool can_position,
                                        bool can_update_disabled)
{
    ps->visible = false;
    ps->src = drm_plane_state_src(ps);
    ps->dst = drm_plane_state_dest(ps);
    if (!ps->fb || !ps->crtc) return 0;
    if (!cs || ps->crtc != cs->crtc || (!cs->enable && !can_update_disabled)) return -EINVAL;
    if (ps->fb->width > INT32_MAX >> 16 || ps->fb->height > INT32_MAX >> 16 ||
        (uint64_t)ps->src_x + ps->src_w > INT32_MAX ||
        (uint64_t)ps->src_y + ps->src_h > INT32_MAX ||
        (int64_t)ps->crtc_x + ps->crtc_w > INT32_MAX ||
        (int64_t)ps->crtc_y + ps->crtc_h > INT32_MAX) return -ERANGE;
    int w = ps->fb->width << 16, h = ps->fb->height << 16;
    drm_rect_rotate(&ps->src, w, h, ps->rotation);
    if (drm_rect_calc_hscale(&ps->src, &ps->dst, min_scale, max_scale) < 0 ||
        drm_rect_calc_vscale(&ps->src, &ps->dst, min_scale, max_scale) < 0)
        return -ERANGE;
    struct drm_rect clip = {0};
    if (cs->enable) clip = DRM_RECT_INIT(0, 0, cs->mode.hdisplay, cs->mode.vdisplay);
    ps->visible = drm_rect_clip_scaled(&ps->src, &ps->dst, &clip);
    drm_rect_rotate_inv(&ps->src, w, h, ps->rotation);
    if (ps->visible && !can_position && !drm_rect_equals(&ps->dst, &clip)) return -EINVAL;
    return 0;
}

/** @brief Include unchanged planes whose visibility depends on this modeset. */
int drm_atomic_add_affected_planes(struct drm_atomic_state *state, struct drm_crtc *crtc)
{
    struct drm_plane *plane;
    drm_for_each_plane(plane, state->dev) {
        if ((plane->state ? plane->state->crtc : plane->crtc) != crtc) continue;
        struct drm_plane_state *ps = drm_atomic_get_plane_state(state, plane);
        if (IS_ERR(ps)) return PTR_ERR(ps);
    }
    return 0;
}

int drm_atomic_add_affected_connectors(struct drm_atomic_state *state, struct drm_crtc *crtc)
{
    for (struct drm_connector *c = state->dev->mode_config.connector_list; c; c = c->next) {
        struct drm_crtc *current = c->state ? c->state->crtc : c->encoder ? c->encoder->crtc : NULL;
        if (current != crtc) continue;
        struct drm_connector_state *route = drm_atomic_get_connector_state(state, c);
        if (IS_ERR(route)) return PTR_ERR(route);
    }
    return 0;
}

static struct drm_encoder *select_encoder(struct drm_connector *conn,
                                          struct drm_connector_state *route)
{
    const struct drm_connector_helper_funcs *funcs = conn->helper_private;
    if (funcs && funcs->atomic_best_encoder)
        return funcs->atomic_best_encoder(conn, route->state);
    struct drm_encoder *enc;
    drm_for_each_encoder(enc, conn->dev) {
        if ((conn->possible_encoders & drm_encoder_mask(enc)) &&
            (enc->possible_crtcs & drm_crtc_mask(route->crtc))) return enc;
    }
    return NULL;
}

/** @brief Resolve routes and mode dependencies before driver plane checks. */
int drm_atomic_helper_check_modeset(struct drm_device *dev, struct drm_atomic_state *state)
{
    struct drm_crtc *crtc;
    struct drm_crtc_state *old, *cs;
    unsigned int i;
    for_each_oldnew_crtc_in_state(state, crtc, old, cs, i) {
        cs->active_changed = old->active != cs->active;
        cs->mode_changed = old->enable != cs->enable || !drm_mode_equal(&old->mode, &cs->mode);
        cs->connectors_changed = old->connector_mask != cs->connector_mask;
        if (!drm_atomic_crtc_needs_modeset(cs)) continue;
        if (cs->enable && drm_mode_validate_driver(dev, &cs->mode) != MODE_OK) return -EINVAL;
        cs->adjusted_mode = cs->mode;
        cs->encoder_mask = 0;
        int ret = drm_atomic_add_affected_connectors(state, crtc);
        if (!ret) ret = drm_atomic_add_affected_planes(state, crtc);
        if (ret) return ret;
    }
    struct drm_connector *conn;
    struct drm_connector_state *route;
    uint32_t used = 0;
    for_each_new_connector_in_state(state, conn, route, i) {
        const struct drm_connector_helper_funcs *funcs = conn->helper_private;
        if (route->crtc) {
            cs = drm_atomic_get_new_crtc_state(state, route->crtc);
            struct drm_encoder *enc = select_encoder(conn, route);
            if (!cs || !cs->enable || !enc || enc->dev != dev ||
                !(conn->possible_encoders & drm_encoder_mask(enc)) ||
                !(enc->possible_crtcs & drm_crtc_mask(route->crtc)) ||
                (used & drm_encoder_mask(enc))) return -EINVAL;
            used |= drm_encoder_mask(enc);
            cs->encoder_mask |= drm_encoder_mask(enc);
            route->best_encoder = enc;
            if (funcs && funcs->mode_valid && funcs->mode_valid(conn, &cs->mode) != MODE_OK)
                return -EINVAL;
        } else {
            route->best_encoder = NULL;
        }
        if (funcs && funcs->atomic_check) {
            int ret = funcs->atomic_check(conn, state);
            if (ret) return ret;
        }
    }
    for_each_new_crtc_in_state(state, crtc, cs, i) {
        if (cs->enable != !!cs->connector_mask || (cs->active && !cs->enable)) return -EINVAL;
    }
    return 0;
}

/** @brief All plane checks precede CRTC checks, including unchanged planes added above. */
int drm_atomic_helper_check_planes(struct drm_device *dev, struct drm_atomic_state *state)
{
    (void)dev;
    struct drm_crtc *crtc;
    struct drm_crtc_state *cs;
    struct drm_plane *plane;
    struct drm_plane_state *ps;
    unsigned int i;
    for_each_new_plane_in_state(state, plane, ps, i) {
        const struct drm_plane_helper_funcs *funcs = plane->helper_private;
        if (funcs && funcs->atomic_check) {
            int ret = funcs->atomic_check(plane, state);
            if (ret) return ret;
        }
    }
    for_each_new_crtc_in_state(state, crtc, cs, i) {
        const struct drm_crtc_helper_funcs *funcs = crtc->helper_private;
        if (funcs && funcs->atomic_check) {
            int ret = funcs->atomic_check(crtc, state);
            if (ret) return ret;
        }
    }
    return 0;
}

int drm_atomic_helper_check(struct drm_device *dev, struct drm_atomic_state *state)
{
    int ret = drm_atomic_helper_check_modeset(dev, state);
    return ret ? ret : drm_atomic_helper_check_planes(dev, state);
}

/** @brief Abort preparation in reverse order while the proposed buffers are still pinned. */
void drm_atomic_helper_unprepare_planes(struct drm_device *dev, struct drm_atomic_state *state)
{
    (void)dev;
    for (int i = 31; i >= 0; --i) {
        struct __drm_planes_state *slot = &state->planes[i];
        if (!slot->prepared) continue;
        slot->prepared = false;
        const struct drm_plane_helper_funcs *funcs = slot->ptr->helper_private;
        if (funcs && funcs->cleanup_fb) funcs->cleanup_fb(slot->ptr, slot->new_state);
    }
}

int drm_atomic_helper_prepare_planes(struct drm_device *dev, struct drm_atomic_state *state)
{
    unsigned int i;
    struct drm_plane *plane;
    struct drm_plane_state *ps;
    for_each_new_plane_in_state(state, plane, ps, i) {
        const struct drm_plane_helper_funcs *funcs = plane->helper_private;
        if (!funcs || !funcs->prepare_fb || state->planes[i].prepared) continue;
        int ret = funcs->prepare_fb(plane, ps);
        if (ret) {
            drm_atomic_helper_unprepare_planes(dev, state);
            return ret;
        }
        state->planes[i].prepared = true;
    }
    return 0;
}

void drm_atomic_helper_cleanup_planes(struct drm_device *dev, struct drm_atomic_state *state)
{
    (void)dev;
    unsigned int i;
    struct drm_plane *plane;
    struct drm_plane_state *old;
    for_each_old_plane_in_state(state, plane, old, i) {
        const struct drm_plane_helper_funcs *funcs = plane->helper_private;
        state->planes[i].prepared = false;
        if (funcs && funcs->cleanup_fb) funcs->cleanup_fb(plane, old);
    }
}

static void modeset_crtcs(struct drm_atomic_state *state, bool enable)
{
    struct drm_crtc *crtc;
    struct drm_crtc_state *old, *cs;
    unsigned int i;
    for_each_oldnew_crtc_in_state(state, crtc, old, cs, i) {
        const struct drm_crtc_helper_funcs *funcs = crtc->helper_private;
        if (!funcs || !drm_atomic_crtc_needs_modeset(cs)) continue;
        if (enable && cs->active && funcs->atomic_enable) funcs->atomic_enable(crtc, state);
        if (!enable && old->active && funcs->atomic_disable) funcs->atomic_disable(crtc, state);
    }
}

void drm_atomic_helper_commit_modeset_disables(struct drm_device *dev, struct drm_atomic_state *state)
{
    (void)dev;
    modeset_crtcs(state, false);
}

void drm_atomic_helper_commit_modeset_enables(struct drm_device *dev, struct drm_atomic_state *state)
{
    (void)dev;
    modeset_crtcs(state, true);
}

/** @brief Bracket all plane updates with per-CRTC begin/flush callbacks. */
void drm_atomic_helper_commit_planes(struct drm_device *dev, struct drm_atomic_state *state, uint32_t flags)
{
    (void)dev;
    bool active_only = flags & DRM_PLANE_COMMIT_ACTIVE_ONLY;
    struct drm_crtc *crtc;
    struct drm_crtc_state *cs;
    struct drm_plane *plane;
    struct drm_plane_state *old, *ps;
    unsigned int i;
    for_each_new_crtc_in_state(state, crtc, cs, i) {
        const struct drm_crtc_helper_funcs *funcs = crtc->helper_private;
        if ((!active_only || cs->active) && funcs && funcs->atomic_begin)
            funcs->atomic_begin(crtc, state);
    }
    for_each_oldnew_plane_in_state(state, plane, old, ps, i) {
        const struct drm_plane_helper_funcs *funcs = plane->helper_private;
        crtc = ps->crtc ? ps->crtc : old->crtc;
        if (!funcs || !crtc) continue;
        cs = drm_atomic_get_new_crtc_state(state, crtc);
        if (!cs || (active_only && !cs->active)) continue;
        if (!ps->crtc && funcs->atomic_disable) {
            if (!(flags & DRM_PLANE_COMMIT_NO_DISABLE_AFTER_MODESET) ||
                !drm_atomic_crtc_needs_modeset(cs)) funcs->atomic_disable(plane, state);
        } else if (funcs->atomic_update) {
            funcs->atomic_update(plane, state);
        }
    }
    for_each_new_crtc_in_state(state, crtc, cs, i) {
        const struct drm_crtc_helper_funcs *funcs = crtc->helper_private;
        if ((!active_only || cs->active) && funcs && funcs->atomic_flush)
            funcs->atomic_flush(crtc, state);
    }
}
