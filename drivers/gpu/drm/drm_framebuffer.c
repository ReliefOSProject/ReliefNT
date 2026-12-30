/* SPDX-License-Identifier: Apache-2.0 */
#include <asm/current.h>
#include "drm_internal.h"
#include <linux/capability.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/export.h>
#include <linux/user_namespace.h>

/* Keep the fractional part of 16.16 source coordinates through the check. */
int drm_framebuffer_check_src_coords(uint32_t src_x, uint32_t src_y,
                                     uint32_t src_w, uint32_t src_h,
                                     const struct drm_framebuffer *fb)
{
    if ((uint64_t)src_x + src_w > (uint64_t)fb->width << 16 ||
        (uint64_t)src_y + src_h > (uint64_t)fb->height << 16)
        return -ENOSPC;
    return 0;
}

/* Each plane advertises its supported subset of these pixel layouts. */
const struct drm_format_info *drm_format_info(uint32_t format)
{
    static const struct drm_format_info formats[] = {
        {.format = DRM_FORMAT_XBGR8888, .depth = 24, .num_planes = 1, .cpp = {4}},
        {.format = DRM_FORMAT_RGB888, .depth = 24, .num_planes = 1, .cpp = {3}},
        {.format = DRM_FORMAT_RGB565, .depth = 16, .num_planes = 1, .cpp = {2}},
        {.format = DRM_FORMAT_XRGB1555, .depth = 15, .num_planes = 1, .cpp = {2}},
        {.format = DRM_FORMAT_XRGB2101010, .depth = 30, .num_planes = 1, .cpp = {4}},
        {.format = DRM_FORMAT_XRGB8888, .depth = 24, .num_planes = 1, .cpp = {4}},
        {.format = DRM_FORMAT_BGRX8888, .depth = 24, .num_planes = 1, .cpp = {4}},
        {.format = DRM_FORMAT_ARGB8888, .depth = 32, .num_planes = 1, .cpp = {4}},
    };
    for (unsigned i = 0; i < sizeof(formats) / sizeof(formats[0]); ++i)
        if (formats[i].format == format)
            return &formats[i];
    return NULL;
}
EXPORT_SYMBOL(drm_format_info);

void drm_helper_mode_fill_fb_struct(struct drm_device *dev, struct drm_framebuffer *fb,
                                    const struct drm_mode_fb_cmd2 *cmd)
{
    fb->dev = dev;
    fb->width = cmd->width;
    fb->height = cmd->height;
    fb->format = drm_format_info(cmd->pixel_format);
    fb->flags = cmd->flags;
    fb->modifier = cmd->modifier[0];
    for (unsigned i = 0; i < fb->format->num_planes; ++i) {
        fb->pitches[i] = cmd->pitches[i];
        fb->offsets[i] = cmd->offsets[i];
    }
}
EXPORT_SYMBOL(drm_helper_mode_fill_fb_struct);

static void framebuffer_free(struct kref *ref)
{
    struct drm_framebuffer *fb = container_of(ref, struct drm_framebuffer, base.refcount);
    drm_mode_object_unregister(fb->dev, &fb->base);
    /* Plane readout is a borrowed snapshot. Scanout and pending commits
     * hold independent references until the hardware releases the FB. */
    struct drm_plane *plane;
    drm_for_each_plane(plane, fb->dev)
        if (plane->fb == fb)
            plane->fb = NULL;
    fb->funcs->destroy(fb);
}

int drm_framebuffer_init(struct drm_device *dev, struct drm_framebuffer *fb,
                         const struct drm_framebuffer_funcs *funcs)
{
    if (!fb || !fb->format || !funcs || !funcs->destroy)
        return -EINVAL;
    int ret = __drm_mode_object_add(dev, &fb->base, DRM_MODE_OBJECT_FB, false, framebuffer_free);
    if (ret)
        return ret;
    fb->dev = dev;
    fb->funcs = funcs;
    INIT_LIST_HEAD(&fb->filp_head);
    mutex_lock(&dev->mode_config.fb_lock);
    list_add(&fb->head, &dev->mode_config.fb_list);
    ++dev->mode_config.num_fb;
    mutex_unlock(&dev->mode_config.fb_lock);
    drm_mode_object_register(dev, &fb->base);
    return 0;
}
EXPORT_SYMBOL(drm_framebuffer_init);

void drm_framebuffer_unregister_private(struct drm_framebuffer *fb)
{
    drm_mode_object_unregister(fb->dev, &fb->base);
}
EXPORT_SYMBOL(drm_framebuffer_unregister_private);

void drm_framebuffer_cleanup(struct drm_framebuffer *fb)
{
    if (!fb->head.next || list_empty(&fb->head)) return;
    struct drm_mode_config *config = &fb->dev->mode_config;
    mutex_lock(&config->fb_lock);
    list_del_init(&fb->head);
    --config->num_fb;
    mutex_unlock(&config->fb_lock);
}
EXPORT_SYMBOL(drm_framebuffer_cleanup);

struct drm_framebuffer *drm_framebuffer_lookup(struct drm_device *dev,
                                              struct drm_file *file, uint32_t id)
{
    struct drm_mode_object *obj = drm_mode_object_find(dev, file, id, DRM_MODE_OBJECT_FB);
    return obj ? obj_to_fb(obj) : NULL;
}
EXPORT_SYMBOL(drm_framebuffer_lookup);

/* Borrowed under execution ownership. Legacy driver updates still require
 * the submitting file to own this framebuffer. */
static struct drm_framebuffer *owned_fb(const struct drm_file *file, uint32_t id)
{
    struct drm_framebuffer *fb;
    list_for_each_entry(fb, &file->fbs, filp_head)
        if (fb->base.id == id)
            return fb;
    return NULL;
}

struct drm_framebuffer *drm_internal_framebuffer_create(struct drm_device *dev,
                                                        const struct drm_mode_fb_cmd2 *arg,
                                                        struct drm_file *file)
{
    struct drm_mode_config *config = &dev->mode_config;
    if (!config->funcs->fb_create)
        return ERR_PTR(-EOPNOTSUPP);
    if (arg->flags || !arg->width || !arg->height || arg->width < config->min_width ||
        arg->width > config->max_width || arg->height < config->min_height ||
        arg->height > config->max_height || !arg->handles[0])
        return ERR_PTR(-EINVAL);
    const struct drm_format_info *info = drm_format_info(arg->pixel_format);
    if (!info)
        return ERR_PTR(-EINVAL);
    uint64_t min_pitch = (uint64_t)arg->width * info->cpp[0];
    if (min_pitch > UINT32_MAX || (uint64_t)arg->height * arg->pitches[0] + arg->offsets[0] > UINT32_MAX)
        return ERR_PTR(-ERANGE);
    if (arg->pitches[0] < min_pitch)
        return ERR_PTR(-EINVAL);
    /* Linux accepts legacy callers' unused handles, pitches and offsets
     * without FB_MODIFIERS, but always requires zero unused modifiers. */
    for (unsigned i = 0; i < 4; ++i)
        if (arg->modifier[i])
            return ERR_PTR(-EINVAL);
    return config->funcs->fb_create(dev, file, arg);
}

int drm_mode_addfb2_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_MODESET)) return -EOPNOTSUPP;
    struct drm_mode_fb_cmd2 *arg = data;
    struct drm_framebuffer *fb = drm_internal_framebuffer_create(dev, arg, file);
    if (IS_ERR(fb))
        return PTR_ERR(fb);
    mutex_lock(&file->fbs_lock);
    list_add(&fb->filp_head, &file->fbs);
    mutex_unlock(&file->fbs_lock);
    arg->fb_id = fb->base.id;
    return 0;
}

int drm_mode_addfb_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_MODESET)) return -EOPNOTSUPP;
    struct drm_mode_fb_cmd *arg = data;
    if (arg->bpp != 32 || (arg->depth != 24 && arg->depth != 32))
        return -EINVAL;
    struct drm_mode_fb_cmd2 cmd = {
        .width = arg->width, .height = arg->height, .pitches = {arg->pitch},
        .pixel_format = arg->depth == 24 ? DRM_FORMAT_XRGB8888 : DRM_FORMAT_ARGB8888,
        .handles = {arg->handle},
    };
    int ret = drm_mode_addfb2_ioctl(dev, &cmd, file);
    if (!ret)
        arg->fb_id = cmd.fb_id;
    return ret;
}

static int getfb(struct drm_file *file, void *data, bool extended)
{
    struct drm_mode_fb_cmd *legacy = data;
    struct drm_mode_fb_cmd2 *arg = data;
    uint32_t id = extended ? arg->fb_id : legacy->fb_id;
    struct drm_framebuffer *fb = drm_framebuffer_lookup(file->minor->dev, file, id);
    if (!fb)
        return -ENOENT;
    int ret = 0;
    if (!fb->obj[0] && !fb->funcs->create_handle) {
        ret = -ENODEV;
        goto out;
    }
    uint32_t *handle;
    if (extended) {
        *arg = (struct drm_mode_fb_cmd2){
            .fb_id = id, .width = fb->width, .height = fb->height,
            .pixel_format = fb->format->format, .pitches = {fb->pitches[0]},
            .offsets = {fb->offsets[0]},
        };
        if (!file->minor->dev->mode_config.fb_modifiers_not_supported) {
            arg->flags = DRM_MODE_FB_MODIFIERS;
            arg->modifier[0] = fb->modifier;
        }
        handle = &arg->handles[0];
    } else {
        *legacy = (struct drm_mode_fb_cmd){
            .fb_id = id, .width = fb->width, .height = fb->height, .pitch = fb->pitches[0],
            .bpp = fb->format->cpp[0] * 8, .depth = fb->format->depth,
        };
        handle = &legacy->handle;
    }
    /* A dropped master retains its master pointer, but loses authority. */
    if (drm_is_current_master(file) ||
        (task_initial_capabilities(current) & (1ULL << CAP_SYS_ADMIN))) {
        if (fb->obj[0])
            ret = drm_gem_handle_create(file, fb->obj[0], handle);
        else
            ret = fb->funcs->create_handle(fb, file, handle);
    }
out:
    drm_framebuffer_put(fb);
    return ret;
}

/** @brief Detach a framebuffer from every scanout before dropping the caller's reference. */
static int disable_fb(struct drm_framebuffer *fb, struct drm_modeset_acquire_ctx *ctx)
{
    int ret = 0;
    struct drm_plane *plane;
    drm_for_each_plane(plane, fb->dev) {
        struct drm_framebuffer *bound = plane->state ? plane->state->fb : plane->fb;
        if (bound != fb) continue;
        struct drm_crtc *crtc = plane->state ? plane->state->crtc : plane->crtc;
        if (crtc && plane == crtc->primary && crtc->funcs->set_config) {
            struct drm_mode_set set = {.crtc = crtc};
            ret = crtc->funcs->set_config(&set, ctx);
        } else if (plane->funcs->disable_plane) {
            ret = plane->funcs->disable_plane(plane, ctx);
        }
        if (ret) break;
    }
    return ret;
}

void drm_framebuffer_remove(struct drm_framebuffer *fb)
{
    if (!fb) return;
    struct drm_modeset_acquire_ctx ctx;
    struct drm_device *dev = fb->dev;
    int ret;
    DRM_MODESET_LOCK_ALL_BEGIN(dev, ctx, 0, ret);
    ret = disable_fb(fb, &ctx);
    DRM_MODESET_LOCK_ALL_END(dev, ctx, ret);
    drm_framebuffer_put(fb);
}
EXPORT_SYMBOL(drm_framebuffer_remove);

static int closefb(struct drm_file *file, uint32_t id, bool remove)
{
    mutex_lock(&file->fbs_lock);
    struct drm_framebuffer *fb = owned_fb(file, id);
    if (fb) list_del_init(&fb->filp_head);
    mutex_unlock(&file->fbs_lock);
    if (!fb) return -ENOENT;
    if (remove && drm_framebuffer_read_refcount(fb) > 1) drm_framebuffer_remove(fb);
    else drm_framebuffer_put(fb);
    return 0;
}

void drm_kms_fbs_release(struct drm_file *file)
{
    while (!list_empty(&file->fbs)) {
        struct drm_framebuffer *fb = list_first_entry(&file->fbs, struct drm_framebuffer, filp_head);
        list_del_init(&fb->filp_head);
        drm_framebuffer_remove(fb);
    }
}

/** @brief Snapshot damage once, retaining the framebuffer through the driver call. */
int drm_mode_dirtyfb_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_MODESET)) return -EOPNOTSUPP;
    struct drm_mode_fb_dirty_cmd *arg = data;
    struct drm_framebuffer *fb = drm_framebuffer_lookup(dev, file, arg->fb_id);
    if (!fb) return -ENOENT;
    unsigned int flags = arg->flags & DRM_MODE_FB_DIRTY_FLAGS;
    unsigned int count = arg->num_clips;
    struct drm_clip_rect *clips = NULL;
    int ret = -EINVAL;
    if (!!count != !!arg->clips_ptr || count > DRM_MODE_FB_DIRTY_MAX_CLIPS ||
        ((flags & DRM_MODE_FB_DIRTY_ANNOTATE_COPY) && (count & 1))) goto done;
    if (count) {
        clips = kcalloc(count, sizeof(*clips), GFP_KERNEL);
        if (!clips) {
            ret = -ENOMEM;
            goto done;
        }
#ifdef CONFIG_SWAP
        ret = drm_user_import(current, clips, arg->clips_ptr, count * sizeof(*clips));
#else
        ret = copy_from_user(clips, (void __user *)(uintptr_t)arg->clips_ptr,
                             count * sizeof(*clips)) ? -EFAULT : 0;
#endif
        if (ret) goto done;
    }
    ret = fb->funcs->dirty ? fb->funcs->dirty(fb, file, flags, arg->color, clips, count) : -ENOSYS;
done:
    kfree(clips);
    drm_framebuffer_put(fb);
    return ret;
}

int drm_mode_getfb(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_MODESET)) return -EOPNOTSUPP;
    return getfb(file, data, false);
}

int drm_mode_getfb2_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_MODESET)) return -EOPNOTSUPP;
    return getfb(file, data, true);
}

int drm_mode_rmfb_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_MODESET)) return -EOPNOTSUPP;
    return closefb(file, *(u32 *)data, true);
}

int drm_mode_closefb_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_MODESET)) return -EOPNOTSUPP;
    const struct drm_mode_closefb *arg = data;
    return arg->pad ? -EINVAL : closefb(file, arg->fb_id, false);
}
