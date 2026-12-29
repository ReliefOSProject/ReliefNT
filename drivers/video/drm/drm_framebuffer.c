/* SPDX-License-Identifier: Apache-2.0 */
#include "drm_internal.h"
#include <linux/capability.h>
#include <reliefnt/user_namespace.h>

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

/* All current scanout engines support these two linear RGB layouts. */
const struct drm_format_info *drm_format_info(uint32_t format)
{
    static const struct drm_format_info formats[] = {
        {.format = DRM_FORMAT_XRGB8888, .depth = 24, .num_planes = 1, .cpp = {4}},
        {.format = DRM_FORMAT_ARGB8888, .depth = 32, .num_planes = 1, .cpp = {4}},
    };
    for (unsigned i = 0; i < sizeof(formats) / sizeof(formats[0]); ++i)
        if (formats[i].format == format)
            return &formats[i];
    return NULL;
}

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

static void framebuffer_free(struct drm_mode_object *obj)
{
    struct drm_framebuffer *fb = (struct drm_framebuffer *)obj;
    /* Plane readout is a borrowed snapshot. Scanout and pending commits
     * hold independent references until the hardware releases the FB. */
    struct drm_plane *plane;
    drm_for_each_plane(plane, fb->dev)
        if (plane->fb == fb)
            plane->fb = NULL;
    --fb->dev->mode_config.num_fb;
    fb->funcs->destroy(fb);
}

int drm_framebuffer_init(struct drm_device *dev, struct drm_framebuffer *fb,
                         const struct drm_framebuffer_funcs *funcs)
{
    if (!fb || !fb->format || !funcs || !funcs->destroy)
        return -EINVAL;
    int ret = drm_mode_object_register(dev, &fb->base, 0, DRM_MODE_OBJECT_FB, framebuffer_free);
    if (ret)
        return ret;
    fb->dev = dev;
    fb->funcs = funcs;
    ++dev->mode_config.num_fb;
    return 0;
}

struct drm_framebuffer *drm_framebuffer_lookup(struct drm_device *dev,
                                              struct drm_file *file, uint32_t id)
{
    return (struct drm_framebuffer *)drm_mode_object_find(dev, file, id, DRM_MODE_OBJECT_FB);
}

/* Borrowed under execution ownership. Legacy driver updates still require
 * the submitting file to own this framebuffer. */
struct drm_framebuffer *drm_kms_owned_fb(const struct drm_file *file, uint32_t id)
{
    for (struct drm_framebuffer *fb = file->fbs; fb; fb = fb->filp_head)
        if (fb->base.id == id)
            return fb;
    return NULL;
}

static int addfb2(struct drm_file *file, struct drm_mode_fb_cmd2 *arg, uint32_t *created)
{
    struct drm_device *dev = file->device;
    struct drm_mode_config *config = &dev->mode_config;
    if (!config->funcs->fb_create)
        return -EOPNOTSUPP;
    if (arg->flags || !arg->width || !arg->height || arg->width < config->min_width ||
        arg->width > config->max_width || arg->height < config->min_height ||
        arg->height > config->max_height || !arg->handles[0])
        return -EINVAL;
    const struct drm_format_info *info = drm_format_info(arg->pixel_format);
    if (!info)
        return -EINVAL;
    uint64_t min_pitch = (uint64_t)arg->width * info->cpp[0];
    if (min_pitch > UINT32_MAX || (uint64_t)arg->height * arg->pitches[0] + arg->offsets[0] > UINT32_MAX)
        return -ERANGE;
    if (arg->pitches[0] < min_pitch)
        return -EINVAL;
    /* Linux accepts legacy callers' unused handles, pitches and offsets
     * without FB_MODIFIERS, but always requires zero unused modifiers. */
    for (unsigned i = 0; i < 4; ++i)
        if (arg->modifier[i])
            return -EINVAL;
    struct drm_framebuffer *fb = config->funcs->fb_create(dev, file, arg);
    if (IS_ERR(fb))
        return PTR_ERR(fb);
    fb->filp_head = file->fbs;
    file->fbs = fb;
    ++file->fb_count;
    *created = arg->fb_id = fb->base.id;
    return 0;
}

static int addfb(struct drm_file *file, struct drm_mode_fb_cmd *arg, uint32_t *created)
{
    if (arg->bpp != 32 || (arg->depth != 24 && arg->depth != 32))
        return -EINVAL;
    struct drm_mode_fb_cmd2 cmd = {
        .width = arg->width, .height = arg->height, .pitches = {arg->pitch},
        .pixel_format = arg->depth == 24 ? DRM_FORMAT_XRGB8888 : DRM_FORMAT_ARGB8888,
        .handles = {arg->handle},
    };
    int ret = addfb2(file, &cmd, created);
    if (!ret)
        arg->fb_id = cmd.fb_id;
    return ret;
}

static int getfb(struct task *task, struct drm_file *file, uint32_t command,
                 void *data, uint32_t *created)
{
    struct drm_mode_fb_cmd *legacy = data;
    struct drm_mode_fb_cmd2 *arg = data;
    bool extended = command == DRM_IOCTL_MODE_GETFB2;
    uint32_t id = extended ? arg->fb_id : legacy->fb_id;
    struct drm_framebuffer *fb = drm_framebuffer_lookup(file->device, file, id);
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
        if (!file->device->mode_config.fb_modifiers_not_supported) {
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
    if ((file->is_master && file->master && file->master == file->device->master) ||
        (task_initial_capabilities(task) & (1ULL << CAP_SYS_ADMIN))) {
        if (fb->obj[0])
            ret = drm_gem_handle_create(file, fb->obj[0], handle);
        else
            ret = fb->funcs->create_handle(fb, file, handle);
        if (!ret)
            *created = *handle;
    }
out:
    drm_framebuffer_put(fb);
    return ret;
}

/* File, scanouts and pending commits own distinct references. CLOSEFB only
 * drops the file's reference. RMFB additionally disables attached planes. */
static int closefb(struct drm_file *file, uint32_t id, bool remove)
{
    struct drm_framebuffer **link = &file->fbs;
    while (*link && (*link)->base.id != id)
        link = &(*link)->filp_head;
    struct drm_framebuffer *fb = *link;
    if (!fb)
        return -ENOENT;
    *link = fb->filp_head;
    fb->filp_head = NULL;
    --file->fb_count;
    const struct drm_mode_config_funcs *funcs = file->device->mode_config.funcs;
    int ret = remove && funcs->remove_fb ? funcs->remove_fb(fb) : 0;
    drm_framebuffer_put(fb);
    return ret;
}

void drm_kms_remove_fb(struct drm_file *file, uint32_t id)
{
    if (file && id)
        (void)closefb(file, id, true);
}

void drm_kms_fbs_release(struct drm_file *file)
{
    while (file->fbs)
        (void)closefb(file, file->fbs->base.id, true);
}

int drm_kms_fb_ioctl(struct task *task, struct drm_file *file, uint32_t command, void *data,
                     uint32_t *created_fb, uint32_t *created_handle)
{
    switch (command) {
    case DRM_IOCTL_MODE_ADDFB:
        return addfb(file, data, created_fb);
    case DRM_IOCTL_MODE_ADDFB2:
        return addfb2(file, data, created_fb);
    case DRM_IOCTL_MODE_GETFB:
    case DRM_IOCTL_MODE_GETFB2:
        return getfb(task, file, command, data, created_handle);
    case DRM_IOCTL_MODE_RMFB:
        return closefb(file, *(uint32_t *)data, true);
    case DRM_IOCTL_MODE_CLOSEFB: {
        const struct drm_mode_closefb *arg = data;
        return arg->pad ? -EINVAL : closefb(file, arg->fb_id, false);
    }
    default:
        return -EOPNOTSUPP;
    }
}
