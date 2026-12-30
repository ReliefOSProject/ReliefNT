/* SPDX-License-Identifier: Apache-2.0 */
#include <asm/current.h>
#include <linux/export.h>
#include "drm_internal.h"
#include <drm/drm_client.h>
#include <linux/slab.h>
#include <drm/drm_plane_helper.h>
#include <linux/array_size.h>
#include <reliefnt/usercopy.h>

/* Formats, connector encoders and mode lists are all-or-nothing arrays.
 * Resource IDs, property values and enums instead accept a short prefix. */
int drm_kms_copy_array(struct task_struct *task, uint64_t address, uint32_t capacity,
                       const void *data, uint32_t count, uint32_t size)
{
    if (capacity < count || !count)
        return 0;
    uint64_t bytes = (uint64_t)count * size;
#ifdef CONFIG_SWAP
    int ret = drm_user_prepare(task, address, bytes, true);
    if (ret)
        return ret;
#endif
    return user_copy_to_task(task, address, data, bytes) < 0 ? -EFAULT : 0;
}

int drm_kms_copy_prefix(struct task_struct *task, uint64_t address, uint32_t capacity,
                        const void *data, uint32_t count, uint32_t size)
{
    return drm_kms_copy_array(task, address, capacity, data, count < capacity ? count : capacity, size);
}

static int put_id(struct task_struct *task, uint64_t address, uint32_t capacity,
                  uint32_t index, uint32_t id)
{
    if (index >= capacity)
        return 0;
    uint64_t offset = (uint64_t)index * sizeof(id);
    if (address > UINT64_MAX - offset)
        return -EFAULT;
    return drm_kms_copy_array(task, address + offset, 1, &id, 1, sizeof(id));
}

int drm_mode_getresources(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_MODESET)) return -EOPNOTSUPP;
    struct drm_mode_card_res *arg = data;
    const struct drm_mode_config *config = &dev->mode_config;
    uint32_t n = 0;
    int ret;
    struct drm_framebuffer *fb;
    mutex_lock(&file->fbs_lock);
    list_for_each_entry(fb, &file->fbs, filp_head) {
        ret = put_id(current, arg->fb_id_ptr, arg->count_fbs, n++, fb->base.id);
        if (ret) {
            mutex_unlock(&file->fbs_lock);
            return ret;
        }
    }
    mutex_unlock(&file->fbs_lock);
    arg->count_fbs = n;
    arg->min_width = config->min_width;
    arg->max_width = config->max_width;
    arg->min_height = config->min_height;
    arg->max_height = config->max_height;

    struct drm_crtc *crtc;
    n = 0;
    drm_for_each_crtc(crtc, dev) {
        if (!drm_lease_held(file, crtc->base.id)) continue;
        ret = put_id(current, arg->crtc_id_ptr, arg->count_crtcs, n++, crtc->base.id);
        if (ret)
            return ret;
    }
    arg->count_crtcs = n;
    struct drm_encoder *encoder;
    n = 0;
    drm_for_each_encoder(encoder, dev) {
        ret = put_id(current, arg->encoder_id_ptr, arg->count_encoders, n++, encoder->base.id);
        if (ret)
            return ret;
    }
    arg->count_encoders = n;
    n = 0;
    struct drm_connector *conn;
    list_for_each_entry(conn, &config->connector_list, head) {
        if (conn->connector_type == DRM_MODE_CONNECTOR_WRITEBACK && !file->writeback_connectors)
            continue;
        if (!drm_lease_held(file, conn->base.id)) continue;
        ret = put_id(current, arg->connector_id_ptr, arg->count_connectors, n++, conn->base.id);
        if (ret)
            return ret;
    }
    arg->count_connectors = n;
    return 0;
}

int drm_mode_getplane_res(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_MODESET)) return -EOPNOTSUPP;
    struct drm_mode_get_plane_res *arg = data;
    struct drm_plane *plane;
    uint32_t n = 0;
    drm_for_each_plane(plane, dev) {
        if (plane->type != DRM_PLANE_TYPE_OVERLAY && !file->universal_planes)
            continue;
        if (plane->type == DRM_PLANE_TYPE_CURSOR && drm_core_check_feature(dev, DRIVER_CURSOR_HOTSPOT) &&
            file->atomic && !file->supports_virtualized_cursor_plane)
            continue;
        if (!drm_lease_held(file, plane->base.id)) continue;
        int ret = put_id(current, arg->plane_id_ptr, arg->count_planes, n++, plane->base.id);
        if (ret)
            return ret;
    }
    arg->count_planes = n;
    return 0;
}

int drm_mode_getplane(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_MODESET)) return -EOPNOTSUPP;
    struct drm_mode_get_plane *arg = data;
    struct drm_plane *plane = drm_plane_find(dev, file, arg->plane_id);
    if (!plane)
        return -ENOENT;
    arg->crtc_id = plane->crtc && drm_lease_held(file, plane->crtc->base.id) ?
                   plane->crtc->base.id : 0;
    arg->fb_id = plane->fb ? plane->fb->base.id : 0;
    arg->possible_crtcs = drm_lease_filter_crtcs(file, plane->possible_crtcs);
    arg->gamma_size = 0;
    int ret = drm_kms_copy_array(current, arg->format_type_ptr, arg->count_format_types,
                                 plane->format_types, plane->format_count, sizeof(uint32_t));
    if (!ret)
        arg->count_format_types = plane->format_count;
    return ret;
}

int drm_mode_getcrtc(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_MODESET)) return -EOPNOTSUPP;
    struct drm_mode_crtc *arg = data;
    struct drm_crtc *crtc = drm_crtc_find(dev, file, arg->crtc_id);
    if (!crtc)
        return -ENOENT;
    arg->fb_id = crtc->primary && crtc->primary->fb ? crtc->primary->fb->base.id : 0;
    arg->gamma_size = crtc->gamma_size;
    arg->x = crtc->x;
    arg->y = crtc->y;
    arg->mode_valid = crtc->enabled;
    if (crtc->enabled)
        drm_mode_convert_to_umode(&arg->mode, &crtc->mode);
    if (!file->aspect_ratio_allowed)
        arg->mode.flags &= ~DRM_MODE_FLAG_PIC_AR_MASK;
    return 0;
}

int drm_mode_getencoder(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_MODESET)) return -EOPNOTSUPP;
    struct drm_mode_get_encoder *arg = data;
    struct drm_encoder *encoder = drm_encoder_find(dev, file, arg->encoder_id);
    if (!encoder)
        return -ENOENT;
    arg->encoder_type = encoder->encoder_type;
    arg->possible_crtcs = drm_lease_filter_crtcs(file, encoder->possible_crtcs);
    arg->possible_clones = encoder->possible_clones;
    arg->crtc_id = encoder->crtc && drm_lease_held(file, encoder->crtc->base.id) ?
                   encoder->crtc->base.id : 0;
    return 0;
}

static bool expose_mode(const struct drm_file *file, const struct drm_connector *conn,
                        const struct drm_display_mode *mode)
{
    if (!file->stereo_allowed && (mode->flags & DRM_MODE_FLAG_3D_MASK)) return false;
    if (file->aspect_ratio_allowed) return true;
    /* After the aspect bits are removed, otherwise identical timings must
     * be exposed only once. Never modify the cached modes for a client. */
    const struct drm_display_mode *prior;
    list_for_each_entry(prior, &conn->modes, head) {
        if (prior == mode) break;
        if (drm_mode_match(prior, mode, DRM_MODE_MATCH_TIMINGS | DRM_MODE_MATCH_CLOCK |
                          DRM_MODE_MATCH_FLAGS | DRM_MODE_MATCH_3D_FLAGS))
            return false;
    }
    return true;
}

int drm_mode_getconnector(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_MODESET)) return -EOPNOTSUPP;
    struct drm_mode_get_connector *arg = data;
    struct drm_connector *conn = drm_connector_lookup(dev, file, arg->connector_id);
    if (!conn)
        return -ENOENT;
    struct drm_encoder *encoder;
    uint32_t encoders[32], n = 0;
    drm_for_each_encoder(encoder, dev)
        if (conn->possible_encoders & drm_encoder_mask(encoder))
            encoders[n++] = encoder->base.id;
    int ret = drm_kms_copy_array(current, arg->encoders_ptr, arg->count_encoders,
                                 encoders, n, sizeof(*encoders));
    if (ret)
        return ret;
    arg->count_encoders = n;
    arg->connector_type = conn->connector_type;
    arg->connector_type_id = conn->connector_type_id;
    if (!arg->count_modes && drm_is_current_master(file)) {
        ret = conn->funcs->fill_modes(conn, dev->mode_config.max_width, dev->mode_config.max_height);
        if (ret < 0) return ret;
    }
    arg->mm_width = conn->display_info.width_mm;
    arg->mm_height = conn->display_info.height_mm;
    arg->subpixel = conn->display_info.subpixel_order;
    arg->connection = conn->status;

    n = 0;
    const struct drm_display_mode *mode;
    list_for_each_entry(mode, &conn->modes, head)
        if (expose_mode(file, conn, mode)) ++n;
    if (arg->count_modes >= n) {
        uint64_t offset = 0;
        list_for_each_entry(mode, &conn->modes, head) {
            if (!expose_mode(file, conn, mode)) continue;
            struct drm_mode_modeinfo u;
            drm_mode_convert_to_umode(&u, mode);
            if (!file->aspect_ratio_allowed) u.flags &= ~DRM_MODE_FLAG_PIC_AR_MASK;
            if (arg->modes_ptr > UINT64_MAX - offset) return -EFAULT;
            ret = drm_kms_copy_array(current, arg->modes_ptr + offset, 1, &u, 1, sizeof(u));
            if (ret) return ret;
            offset += sizeof(u);
        }
    }
    arg->count_modes = n;
    arg->encoder_id = conn->encoder ? conn->encoder->base.id : 0;
    return drm_kms_get_properties(current, file, &conn->base, arg->props_ptr,
                                  arg->prop_values_ptr, &arg->count_props);
}

int drm_mode_obj_get_properties_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_MODESET)) return -EOPNOTSUPP;
    struct drm_mode_obj_get_properties *arg = data;
    struct drm_mode_object *obj = drm_mode_object_find(dev, file, arg->obj_id, arg->obj_type);
    if (!obj)
        return -ENOENT;
    int ret = drm_kms_get_properties(current, file, obj, arg->props_ptr, arg->prop_values_ptr,
                                     &arg->count_props);
    drm_mode_object_put(obj);
    return ret;
}

/* New-style legacy drivers can let the core own the active FB reference.
 * Backends with hardware readout pin their own leases across DMA, recovery
 * and deferred commits. Never reassign those references behind their back. */
static void update_plane_binding(struct drm_plane *plane, struct drm_crtc *crtc,
                                 struct drm_framebuffer *fb)
{
    if (plane->dev->mode_config.funcs->atomic_commit)
        return;
    if (fb) drm_framebuffer_get(fb);
    if (plane->fb && plane->owns_fb) drm_framebuffer_put(plane->fb);
    plane->fb = fb;
    plane->owns_fb = fb != NULL;
    plane->crtc = fb ? crtc : NULL;
}

/* A fixed primary plane reuses the enabled CRTC's mode and connector routes.
 * The legacy set_config callback is responsible for scanout restrictions. */
int drm_plane_helper_update_primary(struct drm_plane *plane, struct drm_crtc *crtc,
                                    struct drm_framebuffer *fb, int crtc_x, int crtc_y,
                                    unsigned int crtc_w, unsigned int crtc_h,
                                    uint32_t src_x, uint32_t src_y, uint32_t src_w, uint32_t src_h,
                                    struct drm_modeset_acquire_ctx *ctx)
{
    if (crtc->primary != plane || !crtc->enabled || !crtc->funcs->set_config ||
        crtc_x || crtc_y || crtc_w != crtc->mode.hdisplay || crtc_h != crtc->mode.vdisplay ||
        ((src_x | src_y) & 0xffff) || src_w != crtc_w << 16 || src_h != crtc_h << 16)
        return -EINVAL;
    struct drm_connector *connectors[32];
    struct drm_mode_set set = {
        .crtc = crtc, .mode = &crtc->mode, .fb = fb,
        .x = src_x >> 16, .y = src_y >> 16, .connectors = connectors,
    };
    struct drm_connector *conn;
    list_for_each_entry(conn, &crtc->dev->mode_config.connector_list, head) {
        if (!conn->encoder || conn->encoder->crtc != crtc) continue;
        if (set.num_connectors == ARRAY_SIZE(connectors)) return -E2BIG;
        connectors[set.num_connectors++] = conn;
    }
    return set.num_connectors ? crtc->funcs->set_config(&set, ctx) : -EINVAL;
}
EXPORT_SYMBOL(drm_plane_helper_update_primary);

int drm_plane_helper_disable_primary(struct drm_plane *plane, struct drm_modeset_acquire_ctx *ctx)
{
    (void)plane;
    (void)ctx;
    return -EINVAL;
}
EXPORT_SYMBOL(drm_plane_helper_disable_primary);

static int setplane(struct drm_device *dev, void *data, struct drm_file *file,
                       struct drm_modeset_acquire_ctx *ctx)
{
    const struct drm_mode_set_plane *arg = data;
    struct drm_plane *plane = drm_plane_find(dev, file, arg->plane_id);
    if (!plane) return -ENOENT;
    if (!arg->fb_id) {
        if (!plane->funcs->disable_plane) return -EOPNOTSUPP;
        int ret = plane->funcs->disable_plane(plane, ctx);
        if (!ret) update_plane_binding(plane, NULL, NULL);
        return ret;
    }
    struct drm_framebuffer *fb = drm_framebuffer_lookup(dev, file, arg->fb_id);
    if (!fb) return -ENOENT;
    struct drm_crtc *crtc = drm_crtc_find(dev, file, arg->crtc_id);
    int ret = -ENOENT;
    if (!crtc) goto out;
    struct drm_plane_state proposed = {
        .plane = plane, .fb = fb, .crtc = crtc,
        .crtc_x = arg->crtc_x, .crtc_y = arg->crtc_y, .crtc_w = arg->crtc_w, .crtc_h = arg->crtc_h,
        .src_x = arg->src_x, .src_y = arg->src_y, .src_w = arg->src_w, .src_h = arg->src_h,
    };
    ret = drm_kms_check_plane(&proposed);
    if (ret) goto out;
    ret = -EOPNOTSUPP;
    if (!plane->funcs->update_plane) goto out;
    ret = plane->funcs->update_plane(plane, crtc, fb, arg->crtc_x, arg->crtc_y,
                                     arg->crtc_w, arg->crtc_h, arg->src_x, arg->src_y,
                                     arg->src_w, arg->src_h, ctx);
    if (!ret) update_plane_binding(plane, crtc, fb);
out:
    drm_framebuffer_put(fb);
    return ret;
}

int drm_mode_setplane(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_MODESET)) return -EOPNOTSUPP;
    struct drm_modeset_acquire_ctx ctx;
    int ret;
    DRM_MODESET_LOCK_ALL_BEGIN(dev, ctx, DRM_MODESET_ACQUIRE_INTERRUPTIBLE, ret);
    ret = setplane(dev, data, file, &ctx);
    DRM_MODESET_LOCK_ALL_END(dev, ctx, ret);
    return ret;
}

static int check_viewport(struct drm_crtc *crtc, struct drm_framebuffer *fb,
                          const struct drm_display_mode *mode, uint32_t x, uint32_t y)
{
    if (!drm_plane_has_format(crtc->primary, fb->format->format, fb->modifier))
        return -EINVAL;
    if (x > fb->width || y > fb->height || mode->hdisplay > fb->width - x ||
        mode->vdisplay > fb->height - y)
        return -ENOSPC;
    return 0;
}

/* Import all connector IDs before invoking hardware. A storage fault may
 * suspend the operation, in which case this attempt publishes no changes. */
static int setcrtc(struct drm_device *dev, void *data, struct drm_file *file,
                       struct drm_modeset_acquire_ctx *ctx)
{
    const struct drm_mode_crtc *arg = data;
    if (arg->x > UINT16_MAX || arg->y > UINT16_MAX) return -ERANGE;
    struct drm_crtc *crtc = drm_crtc_find(dev, file, arg->crtc_id);
    if (!crtc) return -ENOENT;
    if (!crtc->primary || !crtc->funcs->set_config) return -EINVAL;
    if (arg->mode_valid && !drm_lease_held(file, crtc->primary->base.id)) return -EACCES;
    struct drm_connector *connectors[32];
    struct drm_mode_set set = {
        .crtc = crtc, .x = arg->x, .y = arg->y, .num_connectors = arg->count_connectors,
    };
    struct drm_display_mode mode;
    int ret = 0;
    if (arg->mode_valid) {
        if (arg->fb_id == UINT32_MAX) {
            set.fb = crtc->primary->fb;
            if (!set.fb) return -EINVAL;
            drm_framebuffer_get(set.fb);
        } else {
            set.fb = drm_framebuffer_lookup(dev, file, arg->fb_id);
            if (!set.fb) return -ENOENT;
        }
        ret = -EINVAL;
        if (!file->aspect_ratio_allowed && (arg->mode.flags & DRM_MODE_FLAG_PIC_AR_MASK))
            goto out;
        ret = drm_mode_convert_umode(dev, &mode, &arg->mode);
        if (ret) goto out;
        ret = check_viewport(crtc, set.fb, &mode, arg->x, arg->y);
        if (ret) goto out;
        set.mode = &mode;
    }
    ret = -EINVAL;
    if (!!set.num_connectors != !!set.mode || set.num_connectors > dev->mode_config.num_connector ||
        set.num_connectors > ARRAY_SIZE(connectors))
        goto out;
    if (set.num_connectors) {
        uint32_t ids[32];
        size_t bytes = set.num_connectors * sizeof(*ids);
#ifdef CONFIG_SWAP
        ret = drm_user_import(current, ids, arg->set_connectors_ptr, bytes);
#else
        ret = user_copy_from_task(current, ids, arg->set_connectors_ptr, bytes) < 0 ? -EFAULT : 0;
#endif
        if (ret) goto out;
        for (unsigned int i = 0; i < set.num_connectors; ++i) {
            connectors[i] = drm_connector_lookup(dev, file, ids[i]);
            if (!connectors[i]) {
                ret = -ENOENT;
                goto out;
            }
        }
        set.connectors = connectors;
    }
    ret = crtc->funcs->set_config(&set, ctx);
    if (!ret) {
        update_plane_binding(crtc->primary, crtc, set.fb);
        crtc->enabled = set.mode != NULL;
        crtc->x = set.x;
        crtc->y = set.y;
        if (set.mode) crtc->mode = *set.mode;
    }
out:
    if (set.fb) drm_framebuffer_put(set.fb);
    return ret;
}

int drm_mode_setcrtc(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_MODESET)) return -EOPNOTSUPP;
    struct drm_modeset_acquire_ctx ctx;
    int ret;
    DRM_MODESET_LOCK_ALL_BEGIN(dev, ctx, DRM_MODESET_ACQUIRE_INTERRUPTIBLE, ret);
    ret = setcrtc(dev, data, file, &ctx);
    DRM_MODESET_LOCK_ALL_END(dev, ctx, ret);
    return ret;
}

/** @brief Reserve queue capacity before either legacy or atomic programming. */
struct drm_pending_vblank_event *drm_kms_reserve_flip(struct drm_file *file, struct drm_crtc *crtc,
                                                      uint64_t user_data)
{
    struct drm_pending_vblank_event *event = kzalloc(sizeof(*event), GFP_KERNEL);
    if (!event) return ERR_PTR(-ENOMEM);
    *event = (struct drm_pending_vblank_event){
        .pipe = crtc->index,
        .event.vbl = {.base = {DRM_EVENT_FLIP_COMPLETE, sizeof(event->event.vbl)},
                      .user_data = user_data, .crtc_id = crtc->base.id},
    };
    int ret = drm_event_reserve_init(crtc->dev, file, &event->base, &event->event.base);
    if (ret) {
        kfree(event);
        return ERR_PTR(ret);
    }
    return event;
}

/* The driver takes the reserved event only on success. It can deliver it
 * inline, retain it for a fence, or cancel it on a later hardware fault. */
static int page_flip(struct drm_device *dev, void *data, struct drm_file *file,
                       struct drm_modeset_acquire_ctx *ctx)
{
    const struct drm_mode_crtc_page_flip *arg = data;
    if (arg->reserved || (arg->flags & ~DRM_MODE_PAGE_FLIP_EVENT)) return -EINVAL;
    struct drm_crtc *crtc = drm_crtc_find(dev, file, arg->crtc_id);
    if (!crtc) return -ENOENT;
    if (!crtc->primary || !crtc->funcs->page_flip) return -EINVAL;
    if (!drm_lease_held(file, crtc->primary->base.id)) return -EACCES;
    struct drm_framebuffer *old = crtc->primary->fb;
    if (!old) return -EBUSY;
    struct drm_framebuffer *fb = drm_framebuffer_lookup(dev, file, arg->fb_id);
    if (!fb) return -ENOENT;
    int ret = check_viewport(crtc, fb, &crtc->mode, crtc->x, crtc->y);
    if (ret) goto out;
    if (old->format->format != fb->format->format) {
        ret = -EINVAL;
        goto out;
    }
    struct drm_pending_vblank_event *event = NULL;
    if (arg->flags & DRM_MODE_PAGE_FLIP_EVENT) {
        event = drm_kms_reserve_flip(file, crtc, arg->user_data);
        if (IS_ERR(event)) {
            ret = PTR_ERR(event);
            goto out;
        }
    }
    ret = crtc->funcs->page_flip(crtc, fb, event, arg->flags, ctx);
    if (ret && event) drm_event_cancel_free(dev, &event->base);
    if (!ret) update_plane_binding(crtc->primary, crtc, fb);
out:
    drm_framebuffer_put(fb);
    return ret;
}

int drm_mode_page_flip_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_MODESET)) return -EOPNOTSUPP;
    struct drm_modeset_acquire_ctx ctx;
    int ret;
    DRM_MODESET_LOCK_ALL_BEGIN(dev, ctx, DRM_MODESET_ACQUIRE_INTERRUPTIBLE, ret);
    ret = page_flip(dev, data, file, &ctx);
    DRM_MODESET_LOCK_ALL_END(dev, ctx, ret);
    return ret;
}

void drm_kms_file_release(struct drm_file *file)
{
    if (!file)
        return;
    drm_kms_fbs_release(file);
    drm_property_destroy_user_blobs(file->minor->dev, file);
}
