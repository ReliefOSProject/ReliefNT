/* SPDX-License-Identifier: Apache-2.0 */
#include "drm_internal.h"
#include <drm/drm_atomic_helper.h>
#include <linux/slab.h>
#include <reliefnt/usercopy.h>

/* Bound staging memory independently of the physical output count. Clients
 * can legitimately repeat objects and assignments in a single transaction. */
#define DRM_ATOMIC_MAX_OBJECTS 256u
#define DRM_ATOMIC_MAX_CHANGES 4096u

int drm_atomic_state_init(struct drm_device *dev, struct drm_atomic_state *state)
{
    *state = (struct drm_atomic_state){.dev = dev, .ref = KREF_INIT(1), .allow_modeset = true};
    return 0;
}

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

struct drm_atomic_state *drm_atomic_state_get(struct drm_atomic_state *state)
{
    kref_get(&state->ref);
    return state;
}

void drm_atomic_state_default_clear(struct drm_atomic_state *state)
{
    drm_atomic_clear_objects(state);
    state->explicit_crtcs = 0;
    state->legacy_cursor_update = false;
}

void drm_atomic_state_default_release(struct drm_atomic_state *state)
{
    /* Slots are embedded. Per-object snapshots were dropped by clear. */
    (void)state;
}

void drm_atomic_state_clear(struct drm_atomic_state *state)
{
    const struct drm_mode_config_funcs *funcs = state->dev->mode_config.funcs;
    if (funcs->atomic_state_clear)
        funcs->atomic_state_clear(state);
    else
        drm_atomic_state_default_clear(state);
}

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

int drm_atomic_nonblocking_commit(struct drm_atomic_state *state)
{
    return commit(state, true);
}

/* SETPLANE runs after the normal drain and readout. Keep the old FB pinned
 * through driver validation, submission, and all failure paths. */
static int commit_legacy_plane(struct drm_plane *plane, const struct drm_plane_state *target,
                               struct drm_modeset_acquire_ctx *ctx)
{
    struct drm_atomic_state *state = drm_atomic_state_alloc(plane->dev);
    if (!state) return -ENOMEM;
    state->acquire_ctx = ctx;
    state->file_priv = ctx ? ctx->file_priv : NULL;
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

int drm_atomic_helper_disable_plane(struct drm_plane *plane, struct drm_modeset_acquire_ctx *ctx)
{
    return commit_legacy_plane(plane, &(const struct drm_plane_state){0}, ctx);
}

static int import_array(struct task *task, void *dst, uint64_t src, uint32_t bytes)
{
#ifdef CONFIG_SWAP
    return drm_user_import(task, dst, src, bytes);
#else
    return user_copy_from_task(task, dst, src, bytes) < 0 ? -EFAULT : 0;
#endif
}

/* All four UAPI arrays are copied before the driver sees a state. No
 * partial import can submit hardware work, including on swap replay. */
static int import_changes(struct task *task, struct drm_atomic_state *state,
                          const struct drm_mode_atomic *arg, bool *changed)
{
    unsigned int n = arg->count_objs;
    if (!n)
        return 0;
    if (n > DRM_ATOMIC_MAX_OBJECTS)
        return -E2BIG;
    uint32_t *objects = kmalloc_array(2 * n, sizeof(*objects), GFP_KERNEL);
    if (!objects)
        return -ENOMEM;
    uint32_t *counts = objects + n;
    uint64_t *values = NULL;
    int ret = import_array(task, objects, arg->objs_ptr, n * sizeof(*objects));
    if (!ret)
        ret = import_array(task, counts, arg->count_props_ptr, n * sizeof(*counts));
    if (ret)
        goto out;
    unsigned int total = 0;
    for (unsigned int i = 0; i < n; ++i) {
        struct drm_mode_object *obj = drm_kms_lookup(state->dev, state->file_priv, objects[i],
                                                      DRM_MODE_OBJECT_ANY);
        if (!obj || !obj->properties) {
            ret = -ENOENT;
            goto out;
        }
        if (counts[i] > DRM_ATOMIC_MAX_CHANGES - total) {
            ret = -E2BIG;
            goto out;
        }
        total += counts[i];
    }
    if (!total)
        goto out;
    values = kmalloc_array(total, sizeof(*values) + sizeof(uint32_t), GFP_KERNEL);
    if (!values) {
        ret = -ENOMEM;
        goto out;
    }
    uint32_t *props = (void *)(values + total);
    ret = import_array(task, props, arg->props_ptr, total * sizeof(*props));
    if (!ret)
        ret = import_array(task, values, arg->prop_values_ptr, total * sizeof(*values));
    if (ret)
        goto out;
    const struct drm_mode_config_funcs *funcs = state->dev->mode_config.funcs;
    if (state->dev->mode_config.pending) {
        if (state->flags & (DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_ATOMIC_TEST_ONLY)) {
            ret = -EBUSY;
            goto out;
        }
        drm_kms_drain_commit(state->dev);
    }
    if (funcs->atomic_prepare) {
        ret = funcs->atomic_prepare(state->dev, state);
        if (ret) goto out;
    }
    if (funcs->readout) funcs->readout(state->dev);
    unsigned int k = 0;
    for (unsigned int i = 0; i < n; ++i) {
        struct drm_mode_object *obj = drm_kms_lookup(state->dev, state->file_priv, objects[i],
                                                      DRM_MODE_OBJECT_ANY);
        if (!obj || !obj->properties) {
            ret = -ENOENT;
            goto out;
        }
        for (unsigned int j = 0; j < counts[i]; ++j, ++k) {
            struct drm_property *prop = drm_mode_obj_find_prop_id(obj, props[k]);
            if (!prop) {
                ret = -ENOENT;
                goto out;
            }
            ret = drm_atomic_import_property(state, obj, prop, values[k]);
            if (ret) goto out;
        }
    }
    *changed = true;
out:
    kfree(values);
    kfree(objects);
    return ret;
}

int drm_kms_atomic_ioctl(struct task *task, struct drm_file *file, const struct drm_mode_atomic *arg)
{
    struct drm_device *dev = file->device;
    if (!drm_core_check_feature(dev, DRIVER_ATOMIC))
        return -EOPNOTSUPP;
    if (!file->atomic || arg->reserved || (arg->flags & ~DRM_MODE_ATOMIC_FLAGS) ||
        (arg->flags & DRM_MODE_PAGE_FLIP_ASYNC) ||
        ((arg->flags & DRM_MODE_ATOMIC_TEST_ONLY) && (arg->flags & DRM_MODE_PAGE_FLIP_EVENT)))
        return -EINVAL;

    struct drm_atomic_state *state = drm_atomic_state_alloc(dev);
    if (!state)
        return -ENOMEM;
    state->allow_modeset = !!(arg->flags & DRM_MODE_ATOMIC_ALLOW_MODESET);
    state->file_priv = file;
    state->flags = arg->flags;
    state->user_data = arg->user_data;
    bool changed = false;
    int ret = import_changes(task, state, arg, &changed);
    if (!ret) {
        if (!changed)
            ret = arg->flags & DRM_MODE_PAGE_FLIP_EVENT ? -EINVAL : 0;
        else if (arg->flags & DRM_MODE_ATOMIC_TEST_ONLY)
            ret = drm_atomic_check_only(state);
        else if (arg->flags & DRM_MODE_ATOMIC_NONBLOCK)
            ret = drm_atomic_nonblocking_commit(state);
        else
            ret = drm_atomic_commit(state);
    }
    drm_atomic_state_put(state);
    return ret;
}
