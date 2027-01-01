/* SPDX-License-Identifier: Apache-2.0 */
#include "hd520.h"
#include <reliefnt/console.h>
#include <reliefnt/deferred.h>
#include <reliefnt/graphics_service.h>
#include <reliefnt/heap.h>
#include <reliefnt/time.h>
#include <reliefnt/usercopy.h>

#define HD520_XRGB8888 0x34325258u
#define HD520_ARGB8888 0x34325241u
#define HD520_CONNECTOR 1u
#define HD520_ENCODER 2u
#define HD520_CRTC 3u
#define HD520_MAX_FBS 32u

struct hd520_fb {
    struct hd520_fb *next;
    struct drm_bo *bo;
    uint32_t id, width, height, pitch;
};

struct hd520_file {
    struct hd520_fb *fbs;
    uint32_t fb_count;
    struct drm_event_vblank flip;
    int flip_error;
    bool flip_ready;
};

/* DRM's execution owner serializes legacy modesetting and file teardown.
 * Only private DMA scanouts reach the display plane. */
static struct {
    struct drm_file *owner;
    struct hd520_fb *fb;
    struct framebuffer_damage pending[2];
    bool dirty_queued, notify;
} output;
static uint32_t next_id = 0x10000u;

static struct hd520_fb *find_fb(const struct drm_file *file, uint32_t id)
{
    for (struct hd520_fb *fb = file->hd520 ? file->hd520->fbs : NULL; fb; fb = fb->next)
        if (fb->id == id)
            return fb;
    return NULL;
}

static int add_fb(struct drm_file *file, uint32_t width, uint32_t height, uint32_t pitch,
                  uint32_t handle, uint32_t *id, uint32_t *created)
{
    const struct hd520_display *display = &hd520.display;
    if (!width || !height || width > display->mode.hdisplay || height > display->mode.vdisplay ||
        (pitch & 3) || pitch < width * 4 || pitch > display->pitch)
        return -EINVAL;
    if ((file->hd520 && file->hd520->fb_count == HD520_MAX_FBS) || !next_id)
        return -ENOSPC;
    struct drm_bo *bo = drm_bo_lookup_handle_get(file, handle);
    if (!bo)
        return -ENOENT;
    uint64_t physical = drm_bo_page_physical(bo, 0);
    uint64_t bytes = (uint64_t)pitch * height;
    if (!physical || physical >= HD520_PHY_LIMIT || bytes > HD520_PHY_LIMIT - physical ||
        bytes > drm_bo_size(bo)) {
        drm_bo_put(bo);
        return -EINVAL;
    }
    struct hd520_fb *fb = kernel_malloc(sizeof(*fb));
    if (!fb) {
        drm_bo_put(bo);
        return -ENOMEM;
    }
    if (!file->hd520) {
        file->hd520 = kernel_malloc(sizeof(*file->hd520));
        if (!file->hd520) {
            kernel_free(fb);
            drm_bo_put(bo);
            return -ENOMEM;
        }
        *file->hd520 = (struct hd520_file){0};
    }
    *fb = (struct hd520_fb){
        .next = file->hd520->fbs, .bo = bo, .id = next_id++,
        .width = width, .height = height, .pitch = pitch,
    };
    file->hd520->fbs = fb;
    ++file->hd520->fb_count;
    *id = *created = fb->id;
    return 0;
}

/** @brief Deliver an accepted flip after observing its latch or retirement error. */
static void complete_flip(int error)
{
    if (!output.notify)
        return;
    struct drm_file *owner = output.owner;
    struct hd520_file *file = owner->hd520;
    output.notify = false;
    file->flip_error = error;
    if (!error) {
        uint64_t now = time_uptime_us();
        file->flip.tv_sec = now / 1000000;
        file->flip.tv_usec = now % 1000000;
        file->flip.sequence = hd520.display.latched_frame;
        file->flip_ready = true;
    }
    (void)kernel_wait_queue_wake_all(&owner->event_wait);
}

/** @brief Restore the console and forget file pointers even on a hardware fault. */
static int release_output(void)
{
    int ret = hd520_present_cancel(&hd520);
    complete_flip(ret ? ret : -ECANCELED);
    output.owner = NULL;
    output.fb = NULL;
    output.dirty_queued = false;
    if (ret) {
        hd520.fault = true;
        console_error("[intel-hd520] display handoff did not retire (%d)\n", ret);
    }
    return ret;
}

static int remove_fb(struct drm_file *file, uint32_t id)
{
    if (!file->hd520)
        return -ENOENT;
    struct hd520_fb **link = &file->hd520->fbs;
    while (*link && (*link)->id != id)
        link = &(*link)->next;
    struct hd520_fb *fb = *link;
    if (!fb)
        return -ENOENT;
    int ret = output.fb == fb ? release_output() : 0;
    *link = fb->next;
    --file->hd520->fb_count;
    drm_bo_put(fb->bo);
    kernel_free(fb);
    return ret;
}

static void remove_fb_for_rollback(struct drm_file *file, uint32_t id)
{
    (void)remove_fb(file, id);
}

static void file_release(struct drm_file *file)
{
    if (output.owner == file)
        (void)release_output();
    if (file->hd520) {
        while (file->hd520->fbs)
            (void)remove_fb(file, file->hd520->fbs->id);
        kernel_free(file->hd520);
        file->hd520 = NULL;
    }
}

static int resources(struct task *task, struct drm_file *file, struct drm_mode_card_res *arg)
{
    static const uint32_t ids[] = {HD520_CRTC, HD520_CONNECTOR, HD520_ENCODER};
    uint32_t fbs[HD520_MAX_FBS], count = 0;
    for (struct hd520_fb *fb = file->hd520 ? file->hd520->fbs : NULL; fb; fb = fb->next)
        fbs[count++] = fb->id;
    int ret = drm_kms_copy_array(task, arg->fb_id_ptr, arg->count_fbs, fbs, count, 4);
    if (!ret)
        ret = drm_kms_copy_array(task, arg->crtc_id_ptr, arg->count_crtcs, &ids[0], 1, 4);
    if (!ret)
        ret = drm_kms_copy_array(task, arg->connector_id_ptr, arg->count_connectors, &ids[1], 1, 4);
    if (!ret)
        ret = drm_kms_copy_array(task, arg->encoder_id_ptr, arg->count_encoders, &ids[2], 1, 4);
    arg->count_fbs = count;
    arg->count_crtcs = arg->count_connectors = arg->count_encoders = 1;
    arg->min_width = arg->min_height = 1;
    arg->max_width = hd520.display.mode.hdisplay;
    arg->max_height = hd520.display.mode.vdisplay;
    return ret;
}

static int connector(struct task *task, struct drm_mode_get_connector *arg)
{
    if (arg->connector_id != HD520_CONNECTOR)
        return -ENOENT;
    const uint32_t encoder = HD520_ENCODER;
    int ret = drm_kms_copy_array(task, arg->encoders_ptr, arg->count_encoders, &encoder, 1, 4);
    if (!ret)
        ret = drm_kms_copy_array(task, arg->modes_ptr, arg->count_modes,
                                 &hd520.display.mode, 1, sizeof(hd520.display.mode));
    arg->count_encoders = arg->count_modes = 1;
    arg->count_props = 0;
    arg->encoder_id = encoder;
    arg->connector_type = DRM_MODE_CONNECTOR_eDP;
    arg->connector_type_id = 1;
    arg->connection = 1; /* connected */
    arg->mm_width = arg->mm_height = 0;
    arg->subpixel = 1;
    arg->pad = 0;
    return ret;
}

static int connector_info(uint32_t index, struct graphics_connector_info *out)
{
    if (!hd520.ready || hd520.fault)
        return -ENODEV;
    if (index)
        return -ENOENT;
    *out = (struct graphics_connector_info){
        .connected = true, .enabled = true, .edp = true, .mode_count = 1,
        .widths = {hd520.display.mode.hdisplay}, .heights = {hd520.display.mode.vdisplay},
    };
    return 0;
}

static int import(struct task *task, void *buffer, uint64_t address, uint32_t size)
{
#ifdef CONFIG_SWAP
    return drm_user_import(task, buffer, address, size);
#else
    return user_copy_from_task(task, buffer, address, size) < 0 ? -EFAULT : 0;
#endif
}

static struct framebuffer_damage full_frame(void)
{
    return (struct framebuffer_damage){
        .x2 = hd520.display.mode.hdisplay, .y2 = hd520.display.mode.vdisplay,
    };
}

/** @brief Allow small framebuffer objects while restricting the scanout mode. */
static bool scanout_size(const struct hd520_fb *fb)
{
    return fb->width == hd520.display.mode.hdisplay && fb->height == hd520.display.mode.vdisplay;
}

static void record_damage(struct framebuffer_damage damage)
{
    for (unsigned i = 0; i < 2; ++i)
        framebuffer_damage_union(&output.pending[i], damage);
}

/** @brief Queue the accumulated changes for the selected back buffer. */
static int submit_frame(struct drm_file *file, struct hd520_fb *fb)
{
    unsigned back = hd520.front == 0 ? 1 : 0;
    int ret = hd520_present(&hd520, fb->bo, fb->pitch, back, output.pending[back]);
    if (!ret) {
        output.owner = file;
        output.fb = fb;
        output.pending[back] = (struct framebuffer_damage){0};
        output.dirty_queued = false;
    }
    return ret;
}

static int advance_present(void)
{
    int ret = hd520_present_poll(&hd520);
    if (ret != -EAGAIN)
        complete_flip(ret);
    return ret;
}

/** @brief Progress rendering from the shared graphics worker without a vblank wait. */
static uint32_t retire(uint32_t budget)
{
    if (!budget || !hd520.ready || hd520.fault)
        return 0;
    uint32_t done = 0;
    if (hd520.back >= 0) {
        if (advance_present())
            return 0;
        ++done;
    }
    if (done < budget && output.dirty_queued) {
        int ret = submit_frame(output.owner, output.fb);
        if (ret) {
            output.dirty_queued = false;
            if (!hd520.fault)
                console_warn("[intel-hd520] dirty framebuffer submission failed (%d)\n", ret);
        }
        ++done;
    }
    return done;
}

/** @brief Complete a legacy modeset before returning to its caller. */
static int wait_present(void)
{
    int ret;
    do {
        ret = advance_present();
    } while (ret == -EAGAIN);
    return ret;
}

static bool mode_matches(const struct drm_mode_modeinfo *mode)
{
    const struct drm_mode_modeinfo *known = &hd520.display.mode;
    return mode->clock == known->clock && mode->flags == known->flags &&
           mode->hdisplay == known->hdisplay && mode->hsync_start == known->hsync_start &&
           mode->hsync_end == known->hsync_end && mode->htotal == known->htotal &&
           mode->vdisplay == known->vdisplay && mode->vsync_start == known->vsync_start &&
           mode->vsync_end == known->vsync_end && mode->vtotal == known->vtotal &&
           mode->hskew == known->hskew && mode->vscan == known->vscan;
}

static int set_crtc(struct task *task, struct drm_file *file, const struct drm_mode_crtc *arg)
{
    if (arg->crtc_id != HD520_CRTC)
        return -ENOENT;
    if (!arg->mode_valid)
        return release_output();
    if (arg->mode_valid != 1 || arg->x || arg->y ||
        arg->count_connectors != 1 || !mode_matches(&arg->mode))
        return -EINVAL;
    uint32_t connector_id;
    int ret = import(task, &connector_id, arg->set_connectors_ptr, sizeof(connector_id));
    if (ret)
        return ret;
    if (connector_id != HD520_CONNECTOR)
        return -EINVAL;
    if (!arg->fb_id)
        return release_output();
    struct hd520_fb *fb = arg->fb_id == UINT32_MAX && output.owner == file
        ? output.fb : find_fb(file, arg->fb_id);
    if (!fb)
        return -ENOENT;
    if (!scanout_size(fb))
        return -EINVAL;
    ret = wait_present();
    if (ret)
        return ret;
    record_damage(full_frame());
    ret = submit_frame(file, fb);
    return ret ? ret : wait_present();
}

static int flip(struct drm_file *file, const struct drm_mode_crtc_page_flip *arg)
{
    if (arg->crtc_id != HD520_CRTC)
        return -ENOENT;
    if (arg->reserved || (arg->flags & ~DRM_MODE_PAGE_FLIP_EVENT) || output.owner != file)
        return -EINVAL;
    struct hd520_fb *fb = find_fb(file, arg->fb_id);
    if (!fb)
        return -ENOENT;
    if (!scanout_size(fb))
        return -EINVAL;
    bool notify = (arg->flags & DRM_MODE_PAGE_FLIP_EVENT) != 0;
    if (hd520.back >= 0 || (notify && (file->hd520->flip_ready || file->hd520->flip_error)))
        return -EBUSY;
    record_damage(full_frame());
    int ret = submit_frame(file, fb);
    if (!ret)
        kernel_deferred_schedule(DEFERRED_GRAPHICS);
    if (ret || !notify)
        return ret;
    file->hd520->flip = (struct drm_event_vblank){
        .base = {DRM_EVENT_FLIP_COMPLETE, sizeof(struct drm_event_vblank)},
        .user_data = arg->user_data, .crtc_id = HD520_CRTC,
    };
    output.notify = true;
    return 0;
}

static int dirty(struct task *task, struct drm_file *file, const struct drm_mode_fb_dirty_cmd *arg)
{
    struct hd520_fb *fb = find_fb(file, arg->fb_id);
    if (!fb)
        return -ENOENT;
    if (arg->flags || arg->num_clips > DRM_MODE_FB_DIRTY_MAX_CLIPS)
        return -EINVAL;
    if (output.fb != fb || output.owner != file)
        return 0; /* The next activation will copy the complete framebuffer. */
    struct framebuffer_damage merged = {0};
    if (arg->num_clips) {
        struct drm_clip_rect clips[DRM_MODE_FB_DIRTY_MAX_CLIPS];
        int ret = import(task, clips, arg->clips_ptr, arg->num_clips * sizeof(*clips));
        if (ret)
            return ret;
        const struct drm_mode_modeinfo *mode = &hd520.display.mode;
        for (unsigned i = 0; i < arg->num_clips; ++i) {
            const struct drm_clip_rect *clip = &clips[i];
            if (clip->x1 >= clip->x2 || clip->y1 >= clip->y2 ||
                clip->x2 > mode->hdisplay || clip->y2 > mode->vdisplay)
                return -EINVAL;
            framebuffer_damage_union(&merged, (struct framebuffer_damage){
                clip->x1, clip->y1, clip->x2, clip->y2,
            });
        }
    } else {
        merged = full_frame();
    }
    record_damage(merged);
    output.dirty_queued = true;
    kernel_deferred_schedule(DEFERRED_GRAPHICS);
    return 0;
}

static bool events_pending(const struct drm_file *file)
{
    return file->hd520 && (file->hd520->flip_ready || file->hd520->flip_error);
}

static int events_read(struct task *task, struct drm_file *file, uint64_t address, uint32_t length)
{
    if (!events_pending(file))
        return 0;
    if (file->hd520->flip_error) {
        int error = file->hd520->flip_error;
        file->hd520->flip_error = 0;
        return error;
    }
    uint32_t bytes = sizeof(file->hd520->flip);
    if (length < bytes)
        return -EINVAL;
#ifdef CONFIG_SWAP
    int ret = drm_user_prepare(task, address, bytes, true);
    if (ret)
        return ret;
#endif
    if (user_copy_to_task(task, address, &file->hd520->flip, bytes) < 0)
        return -EFAULT;
    file->hd520->flip_ready = false;
    return (int)bytes;
}

static int kms_ioctl(struct task *task, struct drm_file *file, uint32_t command,
                     void *data, uint32_t *created)
{
    if (command == DRM_IOCTL_MODE_RMFB)
        return remove_fb(file, *(const uint32_t *)data);
    if (!hd520.ready || hd520.fault)
        return -EIO;
    switch (command) {
    case DRM_IOCTL_MODE_GETRESOURCES:
        return resources(task, file, data);
    case DRM_IOCTL_MODE_GETCONNECTOR:
        return connector(task, data);
    case DRM_IOCTL_MODE_GETENCODER: {
        struct drm_mode_get_encoder *arg = data;
        if (arg->encoder_id != HD520_ENCODER)
            return -ENOENT;
        *arg = (struct drm_mode_get_encoder){
            .encoder_id = HD520_ENCODER, .crtc_id = HD520_CRTC,
            .encoder_type = DRM_MODE_ENCODER_TMDS, .possible_crtcs = 1,
        };
        return 0;
    }
    case DRM_IOCTL_MODE_GETCRTC: {
        struct drm_mode_crtc *arg = data;
        if (arg->crtc_id != HD520_CRTC)
            return -ENOENT;
        *arg = (struct drm_mode_crtc){
            .crtc_id = HD520_CRTC, .mode_valid = 1, .mode = hd520.display.mode,
            .fb_id = output.owner == file && output.fb ? output.fb->id : 0,
        };
        return 0;
    }
    case DRM_IOCTL_MODE_OBJ_GETPROPERTIES: {
        struct drm_mode_obj_get_properties *arg = data;
        if ((arg->obj_type != DRM_MODE_OBJECT_CRTC || arg->obj_id != HD520_CRTC) &&
            (arg->obj_type != DRM_MODE_OBJECT_CONNECTOR || arg->obj_id != HD520_CONNECTOR))
            return -ENOENT;
        arg->count_props = 0;
        return 0;
    }
    case DRM_IOCTL_MODE_ADDFB: {
        struct drm_mode_fb_cmd *arg = data;
        if (arg->bpp != 32 || (arg->depth != 24 && arg->depth != 32))
            return -EINVAL;
        return add_fb(file, arg->width, arg->height, arg->pitch, arg->handle, &arg->fb_id, created);
    }
    case DRM_IOCTL_MODE_ADDFB2: {
        struct drm_mode_fb_cmd2 *arg = data;
        if (arg->flags || arg->offsets[0] || arg->modifier[0] ||
            (arg->pixel_format != HD520_XRGB8888 && arg->pixel_format != HD520_ARGB8888))
            return -EINVAL;
        for (unsigned i = 1; i < 4; ++i)
            if (arg->handles[i] || arg->pitches[i] || arg->offsets[i] || arg->modifier[i])
                return -EINVAL;
        return add_fb(file, arg->width, arg->height, arg->pitches[0], arg->handles[0],
                      &arg->fb_id, created);
    }
    case DRM_IOCTL_MODE_SETCRTC:
        return set_crtc(task, file, data);
    case DRM_IOCTL_MODE_PAGE_FLIP:
        return flip(file, data);
    case DRM_IOCTL_MODE_DIRTYFB:
        return dirty(task, file, data);
    default:
        return -EOPNOTSUPP;
    }
}

static int get_cap(struct drm_get_cap *cap)
{
    switch (cap->capability) {
    case DRM_CAP_DUMB_PREFERRED_DEPTH:
        cap->value = 24;
        return 0;
    case DRM_CAP_DUMB_PREFER_SHADOW:
    case DRM_CAP_CRTC_IN_VBLANK_EVENT:
        cap->value = 1;
        return 0;
    case DRM_CAP_ASYNC_PAGE_FLIP:
    case DRM_CAP_ADDFB2_MODIFIERS:
        cap->value = 0;
        return 0;
    default:
        return -EOPNOTSUPP;
    }
}

static int dumb_init(struct drm_bo *bo, uint32_t width, uint32_t height, uint32_t bpp,
                      uint32_t pitch)
{
    if (bpp != 32 || width > hd520.display.mode.hdisplay ||
        height > hd520.display.mode.vdisplay || pitch > hd520.display.pitch)
        return -EINVAL;
    uint64_t physical = drm_bo_page_physical(bo, 0);
    return physical && physical < HD520_PHY_LIMIT &&
           drm_bo_size(bo) <= HD520_PHY_LIMIT - physical ? 0 : -ERANGE;
}

static bool kms_active(void)
{
    return hd520.front >= 0 || hd520.display.flip_pending;
}

static void vt_release(void)
{
    (void)release_output();
}

const struct drm_driver intel_hd520_driver = {
    .name = "intel_hd520", .description = "Intel HD Graphics 520 DRM/KMS", .major = 1,
    .start = hd520_device_start, .stop = hd520_device_stop,
    .prime_bo = true, .dumb_init = dumb_init, .get_cap = get_cap,
    .events_read = events_read, .events_pending = events_pending,
    .kms_ioctl = kms_ioctl, .kms_file_release = file_release, .kms_remove_fb = remove_fb_for_rollback,
    .kms_active = kms_active, .kms_vt_release = vt_release, .retire = retire, .connector_info = connector_info,
};
