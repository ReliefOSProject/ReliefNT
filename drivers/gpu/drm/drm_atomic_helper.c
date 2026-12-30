/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/export.h>
#include "drm_internal.h"
#include <drm/drm_atomic_helper.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_vblank.h>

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
EXPORT_SYMBOL(drm_atomic_helper_check_plane_state);

/** @brief Include unchanged planes whose visibility depends on this modeset. */
int drm_atomic_helper_check_crtc_primary_plane(struct drm_crtc_state *cs)
{
    struct drm_plane *plane;
    drm_for_each_plane(plane, cs->crtc->dev)
        if ((cs->plane_mask & drm_plane_mask(plane)) && plane->type == DRM_PLANE_TYPE_PRIMARY)
            return 0;
    return -EINVAL;
}
EXPORT_SYMBOL(drm_atomic_helper_check_crtc_primary_plane);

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
EXPORT_SYMBOL(drm_atomic_add_affected_planes);

int drm_atomic_add_affected_connectors(struct drm_atomic_state *state, struct drm_crtc *crtc)
{
    struct drm_connector *c;
    list_for_each_entry(c, &state->dev->mode_config.connector_list, head) {
        struct drm_crtc *current = c->state ? c->state->crtc : c->encoder ? c->encoder->crtc : NULL;
        if (current != crtc) continue;
        struct drm_connector_state *route = drm_atomic_get_connector_state(state, c);
        if (IS_ERR(route)) return PTR_ERR(route);
    }
    return 0;
}
EXPORT_SYMBOL(drm_atomic_add_affected_connectors);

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
        cs->no_vblank = !drm_dev_has_vblank(dev);
        cs->active_changed = old->active != cs->active;
        cs->mode_changed = old->enable != cs->enable || !drm_mode_equal(&old->mode, &cs->mode);
        cs->connectors_changed = old->connector_mask != cs->connector_mask;
        if (!drm_atomic_crtc_needs_modeset(cs)) continue;
        if (cs->enable && drm_mode_validate_driver(dev, &cs->mode) != MODE_OK) return -EINVAL;
        const struct drm_crtc_helper_funcs *helpers = crtc->helper_private;
        if (cs->enable && helpers && helpers->mode_valid &&
            helpers->mode_valid(crtc, &cs->mode) != MODE_OK) return -EINVAL;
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
EXPORT_SYMBOL(drm_atomic_helper_check_modeset);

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
EXPORT_SYMBOL(drm_atomic_helper_check_planes);

int drm_atomic_helper_check(struct drm_device *dev, struct drm_atomic_state *state)
{
    int ret = drm_atomic_helper_check_modeset(dev, state);
    return ret ? ret : drm_atomic_helper_check_planes(dev, state);
}
EXPORT_SYMBOL(drm_atomic_helper_check);

/** @brief Abort preparation in reverse order while the proposed buffers are still pinned. */
void drm_atomic_helper_unprepare_planes(struct drm_device *dev, struct drm_atomic_state *state)
{
    for (int i = (int)dev->mode_config.num_total_plane - 1; i >= 0; --i) {
        struct __drm_planes_state *slot = &state->planes[i];
        if (!slot->access_begun) continue;
        slot->access_begun = false;
        const struct drm_plane_helper_funcs *funcs = slot->ptr->helper_private;
        if (funcs && funcs->end_fb_access) funcs->end_fb_access(slot->ptr, slot->new_state);
    }
    for (int i = (int)dev->mode_config.num_total_plane - 1; i >= 0; --i) {
        struct __drm_planes_state *slot = &state->planes[i];
        if (!slot->prepared) continue;
        slot->prepared = false;
        const struct drm_plane_helper_funcs *funcs = slot->ptr->helper_private;
        if (funcs && funcs->cleanup_fb) funcs->cleanup_fb(slot->ptr, slot->new_state);
    }
}
EXPORT_SYMBOL(drm_atomic_helper_unprepare_planes);

int drm_atomic_helper_prepare_planes(struct drm_device *dev, struct drm_atomic_state *state)
{
    unsigned int i;
    struct drm_plane *plane;
    struct drm_plane_state *ps;
    for_each_new_plane_in_state(state, plane, ps, i) {
        const struct drm_plane_helper_funcs *funcs = plane->helper_private;
        if (state->planes[i].prepared) continue;
        int ret;
        if (funcs && funcs->prepare_fb) ret = funcs->prepare_fb(plane, ps);
        else if (drm_core_check_feature(dev, DRIVER_GEM))
            ret = drm_gem_plane_helper_prepare_fb(plane, ps);
        else continue;
        if (ret) {
            drm_atomic_helper_unprepare_planes(dev, state);
            return ret;
        }
        state->planes[i].prepared = true;
    }
    for_each_new_plane_in_state(state, plane, ps, i) {
        const struct drm_plane_helper_funcs *funcs = plane->helper_private;
        if (!funcs || !funcs->begin_fb_access || state->planes[i].access_begun) continue;
        int ret = funcs->begin_fb_access(plane, ps);
        if (ret) {
            drm_atomic_helper_unprepare_planes(dev, state);
            return ret;
        }
        state->planes[i].access_begun = true;
    }
    return 0;
}
EXPORT_SYMBOL(drm_atomic_helper_prepare_planes);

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
EXPORT_SYMBOL(drm_atomic_helper_cleanup_planes);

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
EXPORT_SYMBOL(drm_atomic_helper_commit_modeset_disables);

void drm_atomic_helper_commit_modeset_enables(struct drm_device *dev, struct drm_atomic_state *state)
{
    (void)dev;
    modeset_crtcs(state, true);
}
EXPORT_SYMBOL(drm_atomic_helper_commit_modeset_enables);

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
    for_each_old_plane_in_state(state, plane, old, i) {
        const struct drm_plane_helper_funcs *funcs = plane->helper_private;
        state->planes[i].access_begun = false;
        if (funcs && funcs->end_fb_access) funcs->end_fb_access(plane, old);
    }
}
EXPORT_SYMBOL(drm_atomic_helper_commit_planes);

static int disable_plane(struct drm_atomic_state *state, struct drm_plane *plane)
{
    struct drm_plane_state *ps = drm_atomic_get_plane_state(state, plane);
    if (IS_ERR(ps)) return PTR_ERR(ps);
    drm_atomic_set_fb_for_plane(ps, NULL);
    return drm_atomic_set_crtc_for_plane(ps, NULL);
}

/* Collect all routes before reassigning a connector. A CRTC losing its last
 * connector must not be left enabled with an orphaned scanout. */
int __drm_atomic_helper_set_config(struct drm_mode_set *set, struct drm_atomic_state *state)
{
    struct drm_crtc *crtc = set->crtc;
    struct drm_crtc_state *cs = drm_atomic_get_crtc_state(state, crtc);
    if (IS_ERR(cs)) return PTR_ERR(cs);
    int ret = drm_atomic_set_mode_for_crtc(cs, set->mode);
    if (ret) return ret;
    cs->active = !!set->mode;
    struct drm_connector *connector;
    list_for_each_entry(connector, &state->dev->mode_config.connector_list, head) {
        bool selected = false;
        for (size_t i = 0; i < set->num_connectors; ++i)
            if (set->connectors[i] == connector) selected = true;
        if (!selected && connector->state->crtc != crtc) continue;
        struct drm_connector_state *route = drm_atomic_get_connector_state(state, connector);
        if (IS_ERR(route)) return PTR_ERR(route);
        ret = drm_atomic_set_crtc_for_connector(route, selected ? crtc : NULL);
        if (ret) return ret;
    }
    if (set->mode) {
        struct drm_plane_state *ps = drm_atomic_get_plane_state(state, crtc->primary);
        if (IS_ERR(ps)) return PTR_ERR(ps);
        ret = drm_atomic_set_crtc_for_plane(ps, crtc);
        if (ret) return ret;
        drm_atomic_set_fb_for_plane(ps, set->fb);
        ps->crtc_x = ps->crtc_y = 0;
        ps->crtc_w = set->mode->hdisplay;
        ps->crtc_h = set->mode->vdisplay;
        ps->src_x = set->x << 16;
        ps->src_y = set->y << 16;
        ps->src_w = ps->crtc_w << 16;
        ps->src_h = ps->crtc_h << 16;
    }

    unsigned int i;
    struct drm_crtc *pipe;
    for_each_new_crtc_in_state(state, pipe, cs, i) {
        if (cs->connector_mask) continue;
        cs->active = false;
        ret = drm_atomic_set_mode_for_crtc(cs, NULL);
        if (ret) return ret;
        struct drm_plane *plane;
        drm_for_each_plane(plane, state->dev) {
            if (!(cs->plane_mask & drm_plane_mask(plane))) continue;
            ret = disable_plane(state, plane);
            if (ret) return ret;
        }
    }
    return 0;
}

EXPORT_SYMBOL(__drm_atomic_helper_set_config);

/** @brief Apply a legacy SETCRTC as one synchronous atomic transaction. */
int drm_atomic_helper_set_config(struct drm_mode_set *set, struct drm_modeset_acquire_ctx *ctx)
{
    if (!set || !set->crtc || !!set->mode != !!set->fb ||
        !!set->mode != !!set->num_connectors) return -EINVAL;
    struct drm_atomic_state *state = drm_atomic_state_alloc(set->crtc->dev);
    if (!state) return -ENOMEM;
    state->acquire_ctx = ctx;
    int ret = __drm_atomic_helper_set_config(set, state);
    if (!ret) ret = drm_atomic_commit(state);
    drm_atomic_state_put(state);
    return ret;
}
EXPORT_SYMBOL(drm_atomic_helper_set_config);

/** @brief Detach all connectors and planes in a single transaction. */
int drm_atomic_helper_disable_all(struct drm_device *dev, struct drm_modeset_acquire_ctx *ctx)
{
    struct drm_atomic_state *state = drm_atomic_state_alloc(dev);
    if (!state) return -ENOMEM;
    state->acquire_ctx = ctx;
    struct drm_crtc *crtc;
    int ret = 0;
    bool changed = false;
    drm_for_each_crtc(crtc, dev) {
        if (!crtc->state || !crtc->state->enable) continue;
        struct drm_mode_set set = { .crtc = crtc };
        ret = __drm_atomic_helper_set_config(&set, state);
        if (ret) break;
        changed = true;
    }
    if (!ret && changed) ret = drm_atomic_commit(state);
    drm_atomic_state_put(state);
    return ret;
}
EXPORT_SYMBOL(drm_atomic_helper_disable_all);

/** @brief Shut down active pipelines while the hardware is still available. */
void drm_atomic_helper_shutdown(struct drm_device *dev)
{
    struct drm_modeset_acquire_ctx ctx;
    int ret;
    if (!dev) return;
    DRM_MODESET_LOCK_ALL_BEGIN(dev, ctx, 0, ret);
    ret = drm_atomic_helper_disable_all(dev, &ctx);
    DRM_MODESET_LOCK_ALL_END(dev, ctx, ret);
}
EXPORT_SYMBOL(drm_atomic_helper_shutdown);
