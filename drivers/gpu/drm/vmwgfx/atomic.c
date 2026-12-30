/* SPDX-License-Identifier: Apache-2.0 */
#include "kms.h"
#include "render.h"
#include <drm/drm_atomic_helper.h>
#include <reliefnt/console.h>
#include <linux/slab.h>

#include <drm/drm_managed.h>

struct vmw_topology_state {
    struct drm_private_state base;
    struct drm_crtc_commit *commit;
    unsigned int scanouts, cursors, num_outputs;
    bool pinned;
    struct svga_scanout outputs[];
};

static struct vmw_topology_state *to_topology(struct drm_private_state *state)
{
    return container_of(state, struct vmw_topology_state, base);
}

static struct vmw_topology_state *alloc_topology(unsigned int count)
{
    struct vmw_topology_state *t = kzalloc(sizeof(*t) + count * sizeof(*t->outputs), GFP_KERNEL);
    if (t) t->num_outputs = count;
    return t;
}

static struct drm_private_state *duplicate_topology(struct drm_private_obj *obj)
{
    struct vmw_topology_state *t = alloc_topology(to_topology(obj->state)->num_outputs);
    if (!t) return NULL;
    __drm_atomic_helper_private_obj_duplicate_state(obj, &t->base);
    return &t->base;
}

static void unpin_topology(struct vmw_topology_state *t)
{
    if (t->pinned) {
        for (unsigned int i = 0; i < t->num_outputs; ++i)
            svga_scanout_put(&t->outputs[i]);
        t->pinned = false;
    }
}

static void destroy_topology(struct drm_private_obj *obj, struct drm_private_state *state)
{
    (void)obj;
    struct vmw_topology_state *t = to_topology(state);
    if (t->commit) drm_crtc_commit_put(t->commit);
    unpin_topology(t);
    kfree(t);
}

static void release_topology(struct drm_device *dev, void *data)
{
    (void)dev;
    drm_atomic_private_obj_fini(data);
}

int vmw_topology_init(struct drm_device *dev)
{
    static const struct drm_private_state_funcs funcs = {
        .atomic_duplicate_state = duplicate_topology,
        .atomic_destroy_state = destroy_topology,
    };
    struct drm_private_obj *obj = drmm_kzalloc(dev, sizeof(*obj), GFP_KERNEL);
    if (!obj) return -ENOMEM;
    struct vmw_topology_state *t = alloc_topology(svga_num_outputs);
    if (!t) return -ENOMEM;
    drm_atomic_private_obj_init(dev, obj, &t->base, &funcs);
    svga.topology = obj;
    return drmm_add_action_or_reset(dev, release_topology, obj);
}

/* All outputs share the host display topology. Any CRTC from this transaction
 * signals hardware completion only after the full layout has been programmed. */
int vmw_atomic_commit_setup(struct drm_atomic_state *state)
{
    struct drm_private_state *next = drm_atomic_get_new_private_obj_state(state, svga.topology);
    if (!next) return 0;
    struct drm_crtc *crtc;
    struct drm_crtc_state *cs;
    unsigned int i;
    for_each_new_crtc_in_state(state, crtc, cs, i) {
        to_topology(next)->commit = drm_crtc_commit_get(cs->commit);
        return 0;
    }
    if (state->fake_commit) to_topology(next)->commit = drm_crtc_commit_get(state->fake_commit);
    return 0;
}

static bool needs_modeset(const struct svga_scanout *old, const struct svga_scanout *state)
{
    return old->active != state->active || old->connector_routed != state->connector_routed ||
        old->root_x != state->root_x || old->root_y != state->root_y ||
        !drm_mode_equal(&old->mode, &state->mode);
}

int svga_atomic_check(struct drm_device *dev, struct drm_atomic_state *base)
{
    if (svga.fifo.fault) return -EIO;
    int ret = drm_atomic_helper_check(dev, base);
    if (ret) return ret;
    struct drm_private_state *next = drm_atomic_get_private_obj_state(base, svga.topology);
    if (IS_ERR(next)) return PTR_ERR(next);
    struct vmw_topology_state *transaction = to_topology(next);
    const struct vmw_topology_state *previous = to_topology(svga.topology->state);
    struct svga_scanout *state = transaction->outputs;
    unpin_topology(transaction);
    __builtin_memcpy(state, previous->outputs, transaction->num_outputs * sizeof(*state));
    for (unsigned i = 0; i < transaction->num_outputs; ++i)
        state[i].cursor.refresh = false;
    unsigned scanouts = 0, cursors = 0;
    unsigned index;
    struct drm_crtc *crtc;
    struct drm_crtc_state *cs;
    for_each_new_crtc_in_state(base, crtc, cs, index) {
        if (index >= svga_num_outputs) return -EINVAL;
        scanouts |= drm_crtc_mask(crtc);
        state[index].active = cs->active;
        state[index].enable = cs->enable;
        state[index].mode = cs->mode;
    }
    struct drm_connector *conn;
    struct drm_connector_state *route;
    for_each_new_connector_in_state(base, conn, route, index) {
        if (index >= svga_num_outputs ||
            (route->crtc && route->crtc != &svga.units[index].crtc))
            return -EINVAL;
        state[index].connector_routed = route->crtc != NULL;
        scanouts |= 1u << drm_connector_index(conn);
    }
    struct drm_plane *plane;
    struct drm_plane_state *ps;
    unsigned damage = 0;
    for_each_new_plane_in_state(base, plane, ps, index) {
        if (!plane->possible_crtcs) return -EINVAL;
        unsigned unit = __builtin_ctz(plane->possible_crtcs);
        if (unit >= svga_num_outputs) return -EINVAL;
        uint32_t bit = 1u << unit;
        if ((ps->src_x | ps->src_y) & 0xffff) return -EINVAL;
        struct svga_scanout *s = &state[unit];
        if (plane->type == DRM_PLANE_TYPE_CURSOR) {
            if (ps->fb && !svga_cursor_limit()) return -ENOENT;
            if ((ps->src_w | ps->src_h) & 0xffff) return -EINVAL;
            s->cursor = (struct svga_cursor_plane){
                .routed = ps->crtc != NULL, .fb = (struct svga_fb *)ps->fb,
                .src_x = ps->src_x, .src_y = ps->src_y, .src_w = ps->src_w, .src_h = ps->src_h,
                .x = ps->crtc_x, .y = ps->crtc_y, .width = ps->crtc_w, .height = ps->crtc_h,
                .hot_x = ps->hotspot_x, .hot_y = ps->hotspot_y, .refresh = ps->fb_changed,
            };
            cursors |= bit;
        } else {
            s->plane_routed = ps->crtc != NULL;
            s->fb = (struct svga_fb *)ps->fb;
            s->x = ps->src_x >> 16;
            s->y = ps->src_y >> 16;
            s->src_w = ps->src_w;
            s->src_h = ps->src_h;
            s->dst_x = ps->crtc_x;
            s->dst_y = ps->crtc_y;
            s->dst_w = ps->crtc_w;
            s->dst_h = ps->crtc_h;
            s->damage_blob = ps->fb_damage_clips;
            if (s->damage_blob) damage |= bit;
            scanouts |= bit;
        }
    }
    for (unsigned i = 0; i < svga_num_outputs; ++i) {
        unsigned bit = 1u << i;
        if (!((scanouts | cursors) & bit))
            continue;
        struct svga_scanout *s = &state[i];
        const struct svga_scanout *old = &previous->outputs[i];
        if (scanouts & bit) {
            if (!(damage & bit)) s->damage_blob = NULL;
            s->root_x = s->enable ? svga_layout[i].x : 0;
            s->root_y = s->enable ? svga_layout[i].y : 0;
            if (needs_modeset(old, s)) {
                if (!base->allow_modeset)
                    return -EINVAL;
                s->damage_blob = NULL;
            }
        }
    }
    transaction->scanouts = scanouts;
    transaction->cursors = cursors;
    ret = svga_kms_check(state);
    if (ret) return ret;
    for (unsigned i = 0; i < transaction->num_outputs; ++i)
        svga_scanout_get(&state[i]);
    transaction->pinned = true;
    return 0;
}

/** @brief Program the whole host topology before arming per-output retraces. */
void vmw_atomic_commit_tail(struct drm_atomic_state *state)
{
    struct vmw_topology_state *transaction =
        to_topology(drm_atomic_get_new_private_obj_state(state, svga.topology));
    struct vmw_topology_state *previous =
        to_topology(drm_atomic_get_old_private_obj_state(state, svga.topology));
    int ret = drm_crtc_commit_wait(previous->commit);
    if (!ret)
        ret = svga_kms_commit(transaction->outputs, transaction->scanouts, transaction->cursors);
    if (ret) console_warn("[vmwgfx] display commit failed (%d)\n", ret);
    struct drm_crtc *crtc;
    struct drm_crtc_state *cs;
    unsigned int i;
    for_each_new_crtc_in_state(state, crtc, cs, i) {
        if (!cs->event) continue;
        vmw_vkms_flip(crtc, cs->event, ret != 0);
        cs->event = NULL;
    }
    drm_atomic_helper_commit_hw_done(state);
    drm_atomic_helper_wait_for_flip_done(state->dev, state);
    drm_atomic_helper_cleanup_planes(state->dev, state);
}
