/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/export.h>
#include "drm_internal.h"
#include <drm/drm_atomic_helper.h>
#include <linux/slab.h>

int drm_atomic_state_init(struct drm_device *dev, struct drm_atomic_state *state)
{
    *state = (struct drm_atomic_state){.dev = dev, .ref = KREF_INIT(1), .allow_modeset = true};
    struct drm_mode_config *cfg = &dev->mode_config;
    state->crtcs = kcalloc(cfg->num_crtc, sizeof(*state->crtcs), GFP_KERNEL);
    state->planes = kcalloc(cfg->num_total_plane, sizeof(*state->planes), GFP_KERNEL);
    if ((cfg->num_crtc && !state->crtcs) || (cfg->num_total_plane && !state->planes)) {
        drm_atomic_state_default_release(state);
        return -ENOMEM;
    }
    return 0;
}
EXPORT_SYMBOL(drm_atomic_state_init);

struct drm_atomic_state *drm_atomic_state_alloc(struct drm_device *dev)
{
    const struct drm_mode_config_funcs *funcs = dev->mode_config.funcs;
    if (funcs->atomic_state_alloc)
        return funcs->atomic_state_alloc(dev);
    struct drm_atomic_state *state = kzalloc(sizeof(*state), GFP_KERNEL);
    if (state && drm_atomic_state_init(dev, state)) {
        kfree(state);
        return NULL;
    }
    return state;
}
EXPORT_SYMBOL(drm_atomic_state_alloc);

struct drm_atomic_state *drm_atomic_state_get(struct drm_atomic_state *state)
{
    kref_get(&state->ref);
    return state;
}

void drm_atomic_state_default_clear(struct drm_atomic_state *state)
{
    drm_atomic_clear_objects(state);
    for (int i = 0; i < state->num_private_objs; ++i) {
        struct __drm_private_objs_state *slot = &state->private_objs[i];
        slot->ptr->funcs->atomic_destroy_state(slot->ptr, slot->state);
    }
    state->num_private_objs = 0;
    if (state->fake_commit) {
        drm_crtc_commit_put(state->fake_commit);
        state->fake_commit = NULL;
    }
    state->legacy_cursor_update = false;
}
EXPORT_SYMBOL(drm_atomic_state_default_clear);

void drm_atomic_state_default_release(struct drm_atomic_state *state)
{
    kfree(state->private_objs);
    state->private_objs = NULL;
    kfree(state->planes);
    kfree(state->crtcs);
    kfree(state->connectors);
    state->planes = NULL;
    state->crtcs = NULL;
    state->connectors = NULL;
    state->num_connector = 0;
}
EXPORT_SYMBOL(drm_atomic_state_default_release);

void drm_atomic_state_clear(struct drm_atomic_state *state)
{
    const struct drm_mode_config_funcs *funcs = state->dev->mode_config.funcs;
    if (funcs->atomic_state_clear)
        funcs->atomic_state_clear(state);
    else
        drm_atomic_state_default_clear(state);
}
EXPORT_SYMBOL(drm_atomic_state_clear);

static void atomic_state_release(struct kref *ref)
{
    struct drm_atomic_state *state = container_of(ref, struct drm_atomic_state, ref);
    const struct drm_mode_config_funcs *funcs = state->dev->mode_config.funcs;
    drm_atomic_state_clear(state);
    if (funcs->atomic_state_free) {
        funcs->atomic_state_free(state);
    } else {
        drm_atomic_state_default_release(state);
        kfree(state);
    }
}

void drm_atomic_state_put(struct drm_atomic_state *state)
{
    kref_put(&state->ref, atomic_state_release);
}

/* Legacy SETPLANE and atomic commits use the same coordinate spaces. */
int drm_kms_check_plane(const struct drm_plane_state *s)
{
    struct drm_framebuffer *fb = s->fb;
    if (!s->crtc) return fb ? -EINVAL : 0;
    if (!fb || !(s->plane->possible_crtcs & drm_crtc_mask(s->crtc)) ||
        !drm_plane_has_format(s->plane, fb->format->format, fb->modifier))
        return -EINVAL;
    if (s->crtc_w > INT32_MAX || s->crtc_h > INT32_MAX ||
        s->crtc_x > INT32_MAX - (int32_t)s->crtc_w ||
        s->crtc_y > INT32_MAX - (int32_t)s->crtc_h)
        return -ERANGE;
    int ret = drm_framebuffer_check_src_coords(s->src_x, s->src_y, s->src_w, s->src_h, fb);
    if (ret || !s->fb_damage_clips) return ret;
    const struct drm_mode_rect *clips = s->fb_damage_clips->data;
    if (s->fb_damage_clips->length % sizeof(*clips)) return -EINVAL;
    for (unsigned i = 0; i < s->fb_damage_clips->length / sizeof(*clips); ++i) {
        const struct drm_mode_rect *r = &clips[i];
        if (r->x1 < 0 || r->y1 < 0 || r->x1 >= r->x2 || r->y1 >= r->y2 ||
            (uint32_t)r->x2 > fb->width || (uint32_t)r->y2 > fb->height)
            return -EINVAL;
    }
    return 0;
}

int drm_atomic_check_only(struct drm_atomic_state *state)
{
    const struct drm_mode_config_funcs *funcs = state->dev->mode_config.funcs;
    struct drm_plane *plane;
    struct drm_plane_state *old, *next;
    struct drm_crtc *crtc;
    struct drm_crtc_state *cs;
    unsigned i;
    for_each_oldnew_plane_in_state(state, plane, old, next, i) {
        if (old->crtc && next->crtc && old->crtc != next->crtc) return -EINVAL;
        int ret = drm_kms_check_plane(next);
        if (ret) return ret;
    }
    for_each_new_crtc_in_state(state, crtc, cs, i) {
        if ((cs->active && !cs->enable) || cs->enable != !!cs->mode_blob) return -EINVAL;
    }
    if (!funcs->atomic_check) return -EOPNOTSUPP;
    int ret = funcs->atomic_check(state->dev, state);
    if (ret) return ret;
    if (!state->allow_modeset) {
        for_each_new_crtc_in_state(state, crtc, cs, i) {
            if (drm_atomic_crtc_needs_modeset(cs)) return -EINVAL;
        }
    }
    return 0;
}
EXPORT_SYMBOL(drm_atomic_check_only);

static int commit(struct drm_atomic_state *state, bool nonblock)
{
    const struct drm_mode_config_funcs *funcs = state->dev->mode_config.funcs;
    if (!funcs->atomic_commit)
        return -EOPNOTSUPP;
    int ret = drm_atomic_check_only(state);
    return ret ? ret : funcs->atomic_commit(state->dev, state, nonblock);
}

int drm_atomic_commit(struct drm_atomic_state *state)
{
    return commit(state, false);
}
EXPORT_SYMBOL(drm_atomic_commit);

int drm_atomic_nonblocking_commit(struct drm_atomic_state *state)
{
    return commit(state, true);
}
EXPORT_SYMBOL(drm_atomic_nonblocking_commit);

/* SETPLANE runs after the normal drain and readout. Keep the old FB pinned
 * through driver validation, submission, and all failure paths. */
static int commit_legacy_plane(struct drm_plane *plane, const struct drm_plane_state *target,
                               struct drm_modeset_acquire_ctx *ctx)
{
    struct drm_atomic_state *state = drm_atomic_state_alloc(plane->dev);
    if (!state) return -ENOMEM;
    state->acquire_ctx = ctx;
    struct drm_plane_state *next = drm_atomic_get_plane_state(state, plane);
    int ret;
    if (IS_ERR(next)) {
        ret = PTR_ERR(next);
        goto out;
    }
    struct drm_crtc *route = target->crtc ? target->crtc : next->crtc;
    state->legacy_cursor_update = route && plane == route->cursor;
    ret = drm_atomic_set_crtc_for_plane(next, target->crtc);
    if (ret) goto out;
    drm_atomic_set_fb_for_plane(next, target->fb);
    next->crtc_x = target->crtc_x;
    next->crtc_y = target->crtc_y;
    next->crtc_w = target->crtc_w;
    next->crtc_h = target->crtc_h;
    next->src_x = target->src_x;
    next->src_y = target->src_y;
    next->src_w = target->src_w;
    next->src_h = target->src_h;
    ret = drm_atomic_commit(state);
out:
    drm_atomic_state_put(state);
    return ret;
}

int drm_atomic_helper_update_plane(struct drm_plane *plane, struct drm_crtc *crtc,
                                   struct drm_framebuffer *fb, int crtc_x, int crtc_y,
                                   unsigned int crtc_w, unsigned int crtc_h,
                                   uint32_t src_x, uint32_t src_y, uint32_t src_w, uint32_t src_h,
                                   struct drm_modeset_acquire_ctx *ctx)
{
    return commit_legacy_plane(plane, &(const struct drm_plane_state){
        .crtc = crtc, .fb = fb,
        .crtc_x = crtc_x, .crtc_y = crtc_y, .crtc_w = crtc_w, .crtc_h = crtc_h,
        .src_x = src_x, .src_y = src_y, .src_w = src_w, .src_h = src_h,
    }, ctx);
}
EXPORT_SYMBOL(drm_atomic_helper_update_plane);

int drm_atomic_helper_disable_plane(struct drm_plane *plane, struct drm_modeset_acquire_ctx *ctx)
{
    return commit_legacy_plane(plane, &(const struct drm_plane_state){0}, ctx);
}
EXPORT_SYMBOL(drm_atomic_helper_disable_plane);

/** @brief Register a shared resource before device publication. */
void drm_atomic_private_obj_init(struct drm_device *dev, struct drm_private_obj *obj,
                                 struct drm_private_state *initial,
                                 const struct drm_private_state_funcs *funcs)
{
    obj->state = initial;
    obj->funcs = funcs;
    initial->obj = obj;
    initial->state = NULL;
    drm_modeset_lock_init(&obj->lock);
    list_add_tail(&obj->head, &dev->mode_config.privobj_list);
}
EXPORT_SYMBOL(drm_atomic_private_obj_init);

void drm_atomic_private_obj_fini(struct drm_private_obj *obj)
{
    list_del_init(&obj->head);
    obj->funcs->atomic_destroy_state(obj, obj->state);
    obj->state = NULL;
    drm_modeset_lock_fini(&obj->lock);
}
EXPORT_SYMBOL(drm_atomic_private_obj_fini);

static struct __drm_private_objs_state *find_private(const struct drm_atomic_state *state,
                                                      struct drm_private_obj *obj)
{
    for (int i = 0; i < state->num_private_objs; ++i)
        if (state->private_objs[i].ptr == obj) return &state->private_objs[i];
    return NULL;
}

struct drm_private_state *drm_atomic_get_old_private_obj_state(const struct drm_atomic_state *state,
                                                               struct drm_private_obj *obj)
{
    struct __drm_private_objs_state *slot = find_private(state, obj);
    return slot ? slot->old_state : NULL;
}
EXPORT_SYMBOL(drm_atomic_get_old_private_obj_state);

struct drm_private_state *drm_atomic_get_new_private_obj_state(const struct drm_atomic_state *state,
                                                               struct drm_private_obj *obj)
{
    struct __drm_private_objs_state *slot = find_private(state, obj);
    return slot ? slot->new_state : NULL;
}
EXPORT_SYMBOL(drm_atomic_get_new_private_obj_state);

/** @brief Duplicate exactly once per transaction, with backoff delegated to its owner. */
struct drm_private_state *drm_atomic_get_private_obj_state(struct drm_atomic_state *state,
                                                           struct drm_private_obj *obj)
{
    struct __drm_private_objs_state *slot = find_private(state, obj);
    if (slot) return slot->new_state;
    int ret = drm_modeset_lock(&obj->lock, state->acquire_ctx);
    if (ret) return ERR_PTR(ret);
    size_t n = state->num_private_objs;
    struct __drm_private_objs_state *entries = kmalloc_array(n + 1, sizeof(*entries), GFP_KERNEL);
    if (!entries) return ERR_PTR(-ENOMEM);
    struct drm_private_state *next = obj->funcs->atomic_duplicate_state(obj);
    if (!next) {
        kfree(entries);
        return ERR_PTR(-ENOMEM);
    }
    if (n) __builtin_memcpy(entries, state->private_objs, n * sizeof(*entries));
    kfree(state->private_objs);
    state->private_objs = entries;
    next->obj = obj;
    next->state = state;
    entries[n] = (struct __drm_private_objs_state){
        .ptr = obj, .state = next, .old_state = obj->state, .new_state = next,
    };
    state->num_private_objs++;
    return next;
}
EXPORT_SYMBOL(drm_atomic_get_private_obj_state);
