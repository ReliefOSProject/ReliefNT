/* SPDX-License-Identifier: Apache-2.0 */
#include <asm/current.h>
#include "drm_internal.h"
#include <linux/slab.h>
#include <linux/sync_file.h>
#include <linux/uaccess.h>

static int set_plane_property(struct drm_plane_state *s, struct drm_property *p,
                              uint64_t v, struct drm_mode_object *ref)
{
    struct drm_mode_config *cfg = &s->plane->dev->mode_config;
    if (p == cfg->prop_crtc_id)
        return drm_atomic_set_crtc_for_plane(s, ref ? obj_to_crtc(ref) : NULL);
    if (p == cfg->prop_in_fence_fd) {
        if (s->fence) return -EINVAL;
        if ((s64)v == -1) return 0;
        s->fence = sync_file_get_fence((int)v);
        return s->fence ? 0 : -EINVAL;
    }
    if (p == cfg->prop_fb_id) {
        drm_atomic_set_fb_for_plane(s, ref ? obj_to_fb(ref) : NULL);
    } else if (p == cfg->prop_fb_damage_clips) {
        struct drm_property_blob *blob = ref ? obj_to_blob(ref) : NULL;
        if (blob && blob->length % sizeof(struct drm_mode_rect)) return -EINVAL;
        drm_property_replace_blob(&s->fb_damage_clips, blob);
    } else if (p == cfg->prop_src_x) s->src_x = v;
    else if (p == cfg->prop_src_y) s->src_y = v;
    else if (p == cfg->prop_src_w) s->src_w = v;
    else if (p == cfg->prop_src_h) s->src_h = v;
    else if (p == cfg->prop_crtc_x) s->crtc_x = (int32_t)v;
    else if (p == cfg->prop_crtc_y) s->crtc_y = (int32_t)v;
    else if (p == cfg->prop_crtc_w) s->crtc_w = v;
    else if (p == cfg->prop_crtc_h) s->crtc_h = v;
    else if (p == s->plane->hotspot_x_property) s->hotspot_x = (int32_t)v;
    else if (p == s->plane->hotspot_y_property) s->hotspot_y = (int32_t)v;
    else if (s->plane->funcs->atomic_set_property)
        return s->plane->funcs->atomic_set_property(s->plane, s, p, v);
    else return -EINVAL;
    return 0;
}

/* The temporary reference validates the property's declared type. The
 * typed state owns a separate reference even when a later write replaces it. */
int drm_atomic_set_property(struct drm_atomic_state *state, struct drm_file *file,
                            struct drm_mode_object *obj,
                            struct drm_property *p, uint64_t value, bool async_flip)
{
    struct drm_mode_config *cfg = &state->dev->mode_config;
    struct drm_mode_object *ref;
    if (async_flip && p != cfg->prop_fb_id) return -EINVAL;
    if (!drm_property_change_valid_get(p, value, &ref)) return -EINVAL;
    if (ref && drm_mode_object_lease_required(ref->type) &&
        !drm_lease_held(file, ref->id)) {
        drm_property_change_valid_put(p, ref);
        return -EACCES;
    }
    int ret = -EINVAL;
    switch (obj->type) {
    case DRM_MODE_OBJECT_CRTC: {
        struct drm_crtc *crtc = obj_to_crtc(obj);
        struct drm_crtc_state *s = drm_atomic_get_crtc_state(state, crtc);
        if (IS_ERR(s)) {
            ret = PTR_ERR(s);
            break;
        }
        if (p == cfg->prop_mode_id)
            ret = drm_atomic_set_mode_prop_for_crtc(s, ref ? obj_to_blob(ref) : NULL);
        else if (p == cfg->prop_out_fence_ptr) {
            s32 __user *ptr = u64_to_user_ptr(value);
            ret = 0;
            if (ptr) {
                ret = put_user(-1, ptr);
                if (!ret) state->crtcs[drm_crtc_index(crtc)].out_fence_ptr = ptr;
            }
        } else if (p == cfg->prop_active) {
            s->active = value;
            s->active_changed = s->active != drm_atomic_get_old_crtc_state(state, crtc)->active;
            ret = 0;
        } else if (p == cfg->gamma_lut_property || p == cfg->degamma_lut_property ||
                   p == cfg->ctm_property) {
            struct drm_property_blob *blob = ref ? obj_to_blob(ref) : NULL;
            struct drm_property_blob **slot;
            if (p == cfg->ctm_property) {
                if (blob && blob->length != sizeof(struct drm_color_ctm)) break;
                slot = &s->ctm;
            } else {
                if (blob && blob->length % sizeof(struct drm_color_lut)) break;
                slot = p == cfg->gamma_lut_property ? &s->gamma_lut : &s->degamma_lut;
            }
            s->color_mgmt_changed |= drm_property_replace_blob(slot, blob);
            ret = 0;
        } else if (crtc->funcs->atomic_set_property) {
            ret = crtc->funcs->atomic_set_property(crtc, s, p, value);
        }
        break;
    }
    case DRM_MODE_OBJECT_PLANE: {
        struct drm_plane_state *s = drm_atomic_get_plane_state(state, obj_to_plane(obj));
        ret = IS_ERR(s) ? PTR_ERR(s) : set_plane_property(s, p, value, ref);
        break;
    }
    case DRM_MODE_OBJECT_CONNECTOR: {
        struct drm_connector *conn = obj_to_connector(obj);
        struct drm_connector_state *s = drm_atomic_get_connector_state(state, conn);
        if (IS_ERR(s)) ret = PTR_ERR(s);
        else if (p == cfg->prop_crtc_id)
            ret = drm_atomic_set_crtc_for_connector(s, ref ? obj_to_crtc(ref) : NULL);
        else if (p == cfg->link_status_property) {
            if (s->link_status != DRM_MODE_LINK_STATUS_GOOD) s->link_status = value;
            ret = 0;
        } else if (conn->funcs->atomic_set_property)
            ret = conn->funcs->atomic_set_property(conn, s, p, value);
        break;
    }
    }
    drm_property_change_valid_put(p, ref);
    return ret;
}

static u32 blob_id(const struct drm_property_blob *blob)
{
    return blob ? blob->base.id : 0;
}

/** @brief Read mutable properties from the live state under the object's modeset lock. */
int drm_atomic_get_property(struct drm_mode_object *obj, struct drm_property *p, u64 *value)
{
    const struct drm_mode_config *cfg = &p->dev->mode_config;
    switch (obj->type) {
    case DRM_MODE_OBJECT_CRTC: {
        struct drm_crtc *crtc = obj_to_crtc(obj);
        const struct drm_crtc_state *s = crtc->state;
        if (!s) return -EINVAL;
        if (p == cfg->prop_active) *value = s->active;
        else if (p == cfg->prop_mode_id) *value = blob_id(s->mode_blob);
        else if (p == cfg->prop_out_fence_ptr) *value = 0;
        else if (p == cfg->degamma_lut_property) *value = blob_id(s->degamma_lut);
        else if (p == cfg->ctm_property) *value = blob_id(s->ctm);
        else if (p == cfg->gamma_lut_property) *value = blob_id(s->gamma_lut);
        else if (crtc->funcs->atomic_get_property)
            return crtc->funcs->atomic_get_property(crtc, s, p, value);
        else return -EINVAL;
        return 0;
    }
    case DRM_MODE_OBJECT_CONNECTOR: {
        struct drm_connector *conn = obj_to_connector(obj);
        const struct drm_connector_state *s = conn->state;
        if (!s) return -EINVAL;
        if (p == cfg->dpms_property) *value = conn->dpms;
        else if (p == cfg->prop_crtc_id) *value = s->crtc ? s->crtc->base.id : 0;
        else if (p == cfg->link_status_property) *value = s->link_status;
        else if (conn->funcs->atomic_get_property)
            return conn->funcs->atomic_get_property(conn, s, p, value);
        else return -EINVAL;
        return 0;
    }
    case DRM_MODE_OBJECT_PLANE: {
        struct drm_plane *plane = obj_to_plane(obj);
        const struct drm_plane_state *s = plane->state;
        if (!s) return -EINVAL;
        if (p == cfg->prop_crtc_id) *value = s->crtc ? s->crtc->base.id : 0;
        else if (p == cfg->prop_fb_id) *value = s->fb ? s->fb->base.id : 0;
        else if (p == cfg->prop_in_fence_fd) *value = (u64)-1;
        else if (p == cfg->prop_fb_damage_clips) *value = blob_id(s->fb_damage_clips);
        else if (p == cfg->prop_src_x) *value = s->src_x;
        else if (p == cfg->prop_src_y) *value = s->src_y;
        else if (p == cfg->prop_src_w) *value = s->src_w;
        else if (p == cfg->prop_src_h) *value = s->src_h;
        else if (p == cfg->prop_crtc_x) *value = (s64)s->crtc_x;
        else if (p == cfg->prop_crtc_y) *value = (s64)s->crtc_y;
        else if (p == cfg->prop_crtc_w) *value = s->crtc_w;
        else if (p == cfg->prop_crtc_h) *value = s->crtc_h;
        else if (p == plane->hotspot_x_property) *value = (s64)s->hotspot_x;
        else if (p == plane->hotspot_y_property) *value = (s64)s->hotspot_y;
        else if (plane->funcs->atomic_get_property)
            return plane->funcs->atomic_get_property(plane, s, p, value);
        else return -EINVAL;
        return 0;
    }
    default:
        return -EINVAL;
    }
}

struct drm_out_fence_state {
    s32 __user *ptr;
    int fd;
    struct sync_file *sync;
};

static struct drm_crtc *fence_crtc(struct dma_fence *fence)
{
    return container_of(fence->lock, struct drm_crtc, fence_lock);
}

static const char *crtc_driver_name(struct dma_fence *fence)
{
    return fence_crtc(fence)->dev->driver->name;
}

static const char *crtc_timeline_name(struct dma_fence *fence)
{
    return fence_crtc(fence)->timeline_name;
}

static void crtc_fence_release(struct dma_fence *fence)
{
    drm_dev_put(fence_crtc(fence)->dev);
    kfree(fence);
}

/* A sync_file may outlive both the DRM file and PCI removal. */
static struct dma_fence *drm_crtc_create_fence(struct drm_crtc *crtc)
{
    static const struct dma_fence_ops ops = {
        .get_driver_name = crtc_driver_name,
        .get_timeline_name = crtc_timeline_name,
        .release = crtc_fence_release,
    };
    struct dma_fence *fence = kmalloc(sizeof(*fence), GFP_KERNEL);
    if (!fence) return NULL;
    drm_dev_get(crtc->dev);
    spin_lock(&crtc->fence_lock);
    dma_fence_init(fence, &ops, &crtc->fence_lock, crtc->fence_context, ++crtc->fence_seqno);
    spin_unlock(&crtc->fence_lock);
    return fence;
}

/* Reserve descriptors and validate output addresses before hardware submission.
 * Until fd_install each sync_file belongs exclusively to this syscall. */
static int prepare_signaling(struct drm_atomic_state *state, struct drm_file *file,
                             const struct drm_mode_atomic *arg,
                             struct drm_out_fence_state **out, unsigned int *count)
{
    struct drm_crtc *crtc;
    struct drm_crtc_state *cs;
    unsigned int i;
    bool affected = false;
    for_each_new_crtc_in_state(state, crtc, cs, i) {
        affected = true;
        s32 __user *ptr = state->crtcs[i].out_fence_ptr;
        state->crtcs[i].out_fence_ptr = NULL;
        if (!(arg->flags & DRM_MODE_PAGE_FLIP_EVENT) && !ptr) continue;
        struct drm_pending_vblank_event *event;
        if (arg->flags & DRM_MODE_PAGE_FLIP_EVENT) {
            event = drm_kms_reserve_flip(file, crtc, arg->user_data);
            if (IS_ERR(event)) return PTR_ERR(event);
        } else {
            event = kzalloc(sizeof(*event), GFP_KERNEL);
            if (!event) return -ENOMEM;
            event->pipe = drm_crtc_index(crtc);
        }
        cs->event = event;
        if (!ptr) continue;
        if (!*out) {
            *out = kcalloc(state->dev->mode_config.num_crtc, sizeof(**out), GFP_KERNEL);
            if (!*out) return -ENOMEM;
        }
        event->base.fence = drm_crtc_create_fence(crtc);
        if (!event->base.fence) return -ENOMEM;
        int fd = get_unused_fd_flags(O_CLOEXEC);
        if (fd < 0) return fd;
        struct drm_out_fence_state *slot = &(*out)[(*count)++];
        slot->fd = fd;
        slot->ptr = ptr;
        slot->sync = sync_file_create(event->base.fence);
        if (!slot->sync) return -ENOMEM;
        if (put_user(fd, ptr)) return -EFAULT;
    }
    if (!affected && (arg->flags & DRM_MODE_PAGE_FLIP_EVENT)) return -EINVAL;
    return 0;
}

static void complete_signaling(struct drm_out_fence_state *out, unsigned int count, bool success)
{
    for (unsigned int i = 0; i < count; ++i) {
        if (success) {
            fd_install(out[i].fd, out[i].sync->file);
        } else {
            if (out[i].sync) fput(out[i].sync->file);
            put_unused_fd(out[i].fd);
            (void)put_user(-1, out[i].ptr);
        }
    }
    kfree(out);
}

/* UAPI object IDs and counts form parallel arrays. Property IDs and values
 * are indexed continuously across objects, including repeated object IDs. */
static int import_properties(struct drm_atomic_state *state, struct drm_file *file,
                             const struct drm_mode_atomic *arg)
{
    u32 __user *ids = u64_to_user_ptr(arg->objs_ptr);
    u32 __user *counts = u64_to_user_ptr(arg->count_props_ptr);
    u32 __user *props = u64_to_user_ptr(arg->props_ptr);
    u64 __user *values = u64_to_user_ptr(arg->prop_values_ptr);
    size_t pos = 0;
    for (u32 i = 0; i < arg->count_objs; i++) {
        u32 id, count;
        if (get_user(id, ids + i)) return -EFAULT;
        struct drm_mode_object *obj = drm_mode_object_find(state->dev, file, id, DRM_MODE_OBJECT_ANY);
        if (!obj) return -ENOENT;
        int ret = 0;
        if (!obj->properties) ret = -ENOENT;
        else if (get_user(count, counts + i)) ret = -EFAULT;
        for (u32 j = 0; !ret && j < count; ++j, ++pos) {
            u32 prop_id;
            u64 value;
            if (get_user(prop_id, props + pos)) {
                ret = -EFAULT;
                break;
            }
            struct drm_property *prop = drm_mode_obj_find_prop_id(obj, prop_id);
            if (!prop) ret = -ENOENT;
            else if (get_user(value, values + pos)) ret = -EFAULT;
            else ret = drm_atomic_set_property(state, file, obj, prop, value,
                                               arg->flags & DRM_MODE_PAGE_FLIP_ASYNC);
        }
        drm_mode_object_put(obj);
        if (ret) return ret;
    }
    return 0;
}

int drm_mode_atomic_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    const struct drm_mode_atomic *arg = data;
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
    struct drm_modeset_acquire_ctx ctx;
    drm_modeset_acquire_init(&ctx, DRM_MODESET_ACQUIRE_INTERRUPTIBLE);
    state->acquire_ctx = &ctx;
    int ret;
    for (;;) {
        struct drm_out_fence_state *fences = NULL;
        unsigned int num_fences = 0;
        ret = import_properties(state, file, arg);
        if (!ret && !(arg->flags & DRM_MODE_ATOMIC_TEST_ONLY))
            ret = prepare_signaling(state, file, arg, &fences, &num_fences);
        if (!ret) {
            if (arg->flags & DRM_MODE_ATOMIC_TEST_ONLY)
                ret = drm_atomic_check_only(state);
            else if (arg->flags & DRM_MODE_ATOMIC_NONBLOCK)
                ret = drm_atomic_nonblocking_commit(state);
            else
                ret = drm_atomic_commit(state);
        }
        complete_signaling(fences, num_fences, !ret);
        if (ret != -EDEADLK) break;
        drm_atomic_state_clear(state);
        ret = drm_modeset_backoff(&ctx);
        if (ret) break;
    }
    drm_atomic_state_put(state);
    drm_modeset_drop_locks(&ctx);
    drm_modeset_acquire_fini(&ctx);
    return ret;
}
