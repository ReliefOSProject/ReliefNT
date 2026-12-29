/* SPDX-License-Identifier: Apache-2.0 */
#include "hd520.h"
#include <drm/drm_plane_helper.h>
#include <reliefnt/dma_resv.h>
#include <reliefnt/console.h>
#include <reliefnt/deferred.h>
#include <reliefnt/graphics_service.h>
#include <reliefnt/heap.h>
#include <reliefnt/time.h>
#include <reliefnt/usercopy.h>

#define HD520_CONNECTOR 1u
#define HD520_ENCODER 2u
#define HD520_CRTC 3u
#define HD520_MAX_FBS 32u

/* DRM's execution owner serializes legacy modesetting and file teardown.
 * Only private DMA scanouts reach the display plane. */
static struct {
    struct drm_file *owner;
    struct drm_framebuffer *fb;
    struct drm_property_blob *mode_blob;
    struct framebuffer_damage pending[2];
    struct drm_pending_vblank_event *event;
    bool dirty_queued, active;
} output;

static void fb_destroy(struct drm_framebuffer *fb)
{
    drm_gem_object_put(fb->obj[0]);
    kernel_free(fb);
}

static struct drm_framebuffer *fb_create(struct drm_device *dev, struct drm_file *file,
                                         const struct drm_mode_fb_cmd2 *cmd)
{
    static const struct drm_framebuffer_funcs funcs = {.destroy = fb_destroy};
    uint32_t pitch = cmd->pitches[0];
    if (cmd->offsets[0] || (pitch & 3) || pitch > hd520.display.pitch)
        return ERR_PTR(-EINVAL);
    if (file->fb_count >= HD520_MAX_FBS)
        return ERR_PTR(-ENOSPC);
    struct drm_gem_object *bo = drm_gem_object_lookup(file, cmd->handles[0]);
    if (!bo)
        return ERR_PTR(-ENOENT);
    uint64_t physical = drm_bo_page_physical(bo, 0);
    uint64_t bytes = (uint64_t)pitch * cmd->height;
    if (!physical || physical >= HD520_PHY_LIMIT || bytes > HD520_PHY_LIMIT - physical ||
        bytes > drm_bo_size(bo)) {
        drm_gem_object_put(bo);
        return ERR_PTR(-EINVAL);
    }
    struct drm_framebuffer *fb = kernel_malloc(sizeof(*fb));
    if (!fb) {
        drm_gem_object_put(bo);
        return ERR_PTR(-ENOMEM);
    }
    *fb = (struct drm_framebuffer){.obj = {bo}};
    drm_helper_mode_fill_fb_struct(dev, fb, cmd);
    int ret = drm_framebuffer_init(dev, fb, &funcs);
    if (ret) {
        fb_destroy(fb);
        return ERR_PTR(ret);
    }
    return fb;
}

/** @brief Deliver an accepted flip after observing its latch or retirement error. */
static void complete_flip(int error)
{
    struct drm_pending_vblank_event *event = output.event;
    if (!event)
        return;
    output.event = NULL;
    struct drm_file *owner = output.owner;
    if (error) {
        drm_event_cancel_free(owner->device, &event->base);
        owner->event_error = error;
        (void)kernel_wait_queue_wake_all(&owner->event_wait);
        return;
    }
    uint64_t now = time_uptime_us();
    event->event.vbl.tv_sec = now / 1000000;
    event->event.vbl.tv_usec = now % 1000000;
    event->event.vbl.sequence = hd520.display.latched_frame;
    drm_send_event(owner->device, &event->base);
}

/** @brief Restore the console and forget file pointers even on a hardware fault. */
static int release_output(void)
{
    int ret = hd520_present_cancel(&hd520);
    complete_flip(ret ? ret : -ECANCELED);
    output.owner = NULL;
    if (output.fb)
        drm_framebuffer_put(output.fb);
    output.fb = NULL;
    drm_property_replace_blob(&output.mode_blob, NULL);
    output.active = false;
    output.dirty_queued = false;
    if (ret) {
        hd520.fault = true;
        console_error("[intel-hd520] display handoff did not retire (%d)\n", ret);
    }
    return ret;
}

static int remove_fb(struct drm_framebuffer *fb)
{
    return output.fb == fb ? release_output() : 0;
}

static void file_release(struct drm_file *file)
{
    if (output.owner == file)
        (void)release_output();
}

static enum drm_connector_status detect_output(struct drm_connector *conn, bool force)
{
    (void)conn;
    (void)force;
    return connector_status_connected;
}

static int get_modes(struct drm_connector *conn)
{
    struct drm_display_mode mode;
    int ret = drm_mode_convert_umode(conn->dev, &mode, &hd520.display.mode);
    return ret ? ret : drm_kms_add_modes(conn, &mode, 1);
}

static int prepare(struct drm_device *dev, uint32_t command)
{
    (void)dev;
    if (command == DRM_IOCTL_MODE_RMFB || command == DRM_IOCTL_MODE_CLOSEFB)
        return 0;
    return hd520.ready && !hd520.fault ? 0 : -EIO;
}

static void readout(struct drm_device *dev)
{
    struct drm_kms_output *out = dev->mode_config.outputs;
    out->crtc.enabled = true;
    (void)drm_mode_convert_umode(dev, &out->crtc.mode, &hd520.display.mode);
    out->primary.fb = output.fb;
    out->primary.crtc = output.fb ? &out->crtc : NULL;
    out->encoder.crtc = &out->crtc;
    out->connector.encoder = &out->encoder;
    out->connector.status = connector_status_connected;
    drm_kms_readout_single(out, output.mode_blob, output.active, output.fb, 0, 0);
    drm_atomic_readout_properties(dev);
}

static const struct drm_crtc_funcs hd520_crtc_funcs;
static int hd520_check_pipe(struct drm_crtc *crtc, struct drm_atomic_state *state);
static int hd520_program_pipe(struct drm_crtc *crtc, struct drm_atomic_state *state);

static int modeset_init(struct drm_device *dev)
{
    static const struct drm_plane_funcs plane_funcs = {
        .update_plane = drm_plane_helper_update_primary,
        .disable_plane = drm_plane_helper_disable_primary,
        .destroy = drm_plane_cleanup,
    };
    static const struct drm_mode_config_funcs funcs = {
        .fb_create = fb_create, .remove_fb = remove_fb, .prepare = prepare, .readout = readout,
        .atomic_check = drm_kms_check_single, .atomic_commit = drm_kms_commit_single,
    };
    static const struct drm_connector_funcs connector_funcs = {
        .fill_modes = drm_helper_probe_single_connector_modes,
        .detect = detect_output, .destroy = drm_connector_cleanup,
    };
    static const struct drm_connector_helper_funcs helpers = {
        .get_modes = get_modes,
    };
    dev->mode_config.funcs = &funcs;
    dev->mode_config.max_width = hd520.display.mode.hdisplay;
    dev->mode_config.max_height = hd520.display.mode.vdisplay;
    int ret = drm_kms_init_outputs(dev, &(const struct drm_kms_layout){
        .count = 1, .crtc_id = HD520_CRTC, .encoder_id = HD520_ENCODER,
        .connector_id = HD520_CONNECTOR, .primary_id = 4, .type_id = 5,
        .connector_type = DRM_MODE_CONNECTOR_eDP, .encoder_type = DRM_MODE_ENCODER_TMDS,
        .connector_funcs = &connector_funcs,
        .connector_helpers = &helpers, .crtc_funcs = &hd520_crtc_funcs,
        .primary_funcs = &plane_funcs,
    });
    if (ret) return ret;
    static const struct drm_crtc_helper_funcs crtc_helpers = { .atomic_check = hd520_check_pipe };
    struct drm_kms_output *out = dev->mode_config.outputs;
    drm_crtc_helper_add(&out->crtc, &crtc_helpers);
    out->program = hd520_program_pipe;
    return drm_kms_atomic_properties_init(dev, 20);
}

static int connector_info(struct drm_device *device, uint32_t index, struct graphics_connector_info *out)
{
    (void)device;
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
static bool scanout_size(const struct drm_framebuffer *fb)
{
    return fb->width == hd520.display.mode.hdisplay && fb->height == hd520.display.mode.vdisplay;
}

static void record_damage(struct framebuffer_damage damage)
{
    for (unsigned i = 0; i < 2; ++i)
        framebuffer_damage_union(&output.pending[i], damage);
}

/** @brief Queue the accumulated changes for the selected back buffer. */
static int submit_frame(struct drm_file *file, struct drm_framebuffer *fb)
{
    if (fb->obj[0]->resv && !dma_resv_imports_signaled(fb->obj[0]->resv, DMA_RESV_USAGE_WRITE))
        return -EAGAIN;
    unsigned back = hd520.front == 0 ? 1 : 0;
    int ret = hd520_present(&hd520, fb->obj[0], fb->pitches[0], back, output.pending[back]);
    if (!ret) {
        output.owner = file;
        if (output.fb != fb) {
            drm_framebuffer_get(fb);
            if (output.fb)
                drm_framebuffer_put(output.fb);
            output.fb = fb;
        }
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
static uint32_t retire(struct drm_device *device, uint32_t budget)
{
    (void)device;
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

/** @brief Only the firmware-selected eDP timing and full-size scanout are supported. */
static int hd520_check_pipe(struct drm_crtc *crtc, struct drm_atomic_state *state)
{
    struct drm_crtc_state *cs = drm_atomic_get_new_crtc_state(state, crtc);
    struct drm_plane_state *ps = drm_atomic_get_new_plane_state(state, crtc->primary);
    if (output.owner && output.owner != state->file_priv) return -EACCES;
    if (cs->enable && !mode_matches(cs->mode_blob->data)) return -EINVAL;
    if (ps->fb && (ps->src_x || ps->src_y || !scanout_size(ps->fb))) return -EINVAL;
    return 0;
}

static int program_frame(struct drm_file *file, struct drm_framebuffer *fb,
                         struct drm_property_blob *mode)
{
    int ret = wait_present();
    if (ret) return ret;
    record_damage(full_frame());
    ret = submit_frame(file, fb);
    if (ret) return ret;
    drm_property_replace_blob(&output.mode_blob, mode);
    output.active = true;
    return wait_present();
}

/** @brief Retire the private scanout before signaling the atomic flip event. */
static int hd520_program_pipe(struct drm_crtc *crtc, struct drm_atomic_state *state)
{
    struct drm_crtc_state *cs = drm_atomic_get_new_crtc_state(state, crtc);
    struct drm_plane_state *ps = drm_atomic_get_new_plane_state(state, crtc->primary);
    int ret;
    if (cs->active) {
        ret = program_frame(state->file_priv, ps->fb, cs->mode_blob);
    } else {
        ret = release_output();
        if (!ret && cs->enable) {
            output.owner = state->file_priv;
            output.fb = ps->fb;
            if (output.fb) drm_framebuffer_get(output.fb);
            drm_property_replace_blob(&output.mode_blob, cs->mode_blob);
        }
    }
    if (!ret && cs->event) {
        uint64_t now = time_uptime_us();
        cs->event->event.vbl.tv_sec = now / 1000000;
        cs->event->event.vbl.tv_usec = now % 1000000;
        cs->event->event.vbl.sequence = hd520.display.latched_frame;
    }
    return ret;
}

static int hd520_set_config(struct drm_mode_set *set, struct drm_modeset_acquire_ctx *ctx)
{
    if (!set->mode) return release_output();
    struct drm_mode_modeinfo mode;
    drm_mode_convert_to_umode(&mode, set->mode);
    if (set->x || set->y || set->num_connectors != 1 ||
        drm_connector_index(set->connectors[0]) != 0 || !mode_matches(&mode) ||
        !scanout_size(set->fb))
        return -EINVAL;
    struct drm_property_blob *blob = drm_property_create_blob(set->crtc->dev, sizeof(mode), &mode);
    if (IS_ERR(blob)) return PTR_ERR(blob);
    int ret = program_frame(ctx->file_priv, set->fb, blob);
    drm_property_blob_put(blob);
    return ret;
}

static int hd520_page_flip(struct drm_crtc *crtc, struct drm_framebuffer *fb,
                           struct drm_pending_vblank_event *event, uint32_t flags,
                           struct drm_modeset_acquire_ctx *ctx)
{
    (void)crtc;
    (void)flags;
    if (!output.active || output.owner != ctx->file_priv || !scanout_size(fb)) return -EINVAL;
    if (hd520.back >= 0 || output.event || (event && ctx->file_priv->event_error))
        return -EBUSY;
    record_damage(full_frame());
    int ret = submit_frame(ctx->file_priv, fb);
    if (ret) return ret;
    output.event = event;
    kernel_deferred_schedule(DEFERRED_GRAPHICS);
    return 0;
}

static const struct drm_crtc_funcs hd520_crtc_funcs = {
    .destroy = drm_crtc_cleanup, .set_config = hd520_set_config, .page_flip = hd520_page_flip,
};

static int dirty(struct task *task, struct drm_file *file, const struct drm_mode_fb_dirty_cmd *arg)
{
    struct drm_framebuffer *fb = drm_kms_owned_fb(file, arg->fb_id);
    if (!fb)
        return -ENOENT;
    if (arg->flags || arg->num_clips > DRM_MODE_FB_DIRTY_MAX_CLIPS)
        return -EINVAL;
    if (!output.active || output.fb != fb || output.owner != file)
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

static int kms_ioctl(struct task *task, struct drm_file *file, uint32_t command,
                     void *data, uint32_t *created)
{
    (void)created;
    switch (command) {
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

static int dumb_init(struct drm_gem_object *bo, uint32_t width, uint32_t height, uint32_t bpp,
                      uint32_t pitch)
{
    if (bpp != 32 || width > hd520.display.mode.hdisplay ||
        height > hd520.display.mode.vdisplay || pitch > hd520.display.pitch)
        return -EINVAL;
    uint64_t physical = drm_bo_page_physical(bo, 0);
    return physical && physical < HD520_PHY_LIMIT &&
           drm_bo_size(bo) <= HD520_PHY_LIMIT - physical ? 0 : -ERANGE;
}

static bool kms_active(struct drm_device *device)
{
    (void)device;
    return hd520.front >= 0 || hd520.display.flip_pending;
}

static void vt_release(struct drm_device *device)
{
    (void)device;
    (void)release_output();
}

static const struct pci_device_id hd520_pci_ids[] = {
    {PCI_DEVICE(0x8086, 0x1916), .class = 0x030000, .class_mask = 0xff0000}, {0},
};
MODULE_DEVICE_TABLE(pci, hd520_pci_ids);

static void intel_stop(struct drm_device *dev)
{
    (void)dev;
    hd520_device_stop();
}

const struct drm_driver intel_hd520_driver = {
    .name = "intel_hd520", .desc = "Intel HD Graphics 520 DRM/KMS", .major = 1,
    .stop = intel_stop,
    .prime_bo = true, .dumb_init = dumb_init, .get_cap = get_cap,
    .kms_ioctl = kms_ioctl, .kms_file_release = file_release, .modeset_init = modeset_init,
    .driver_features = DRIVER_GEM | DRIVER_MODESET | DRIVER_ATOMIC | DRIVER_SYNCOBJ | DRIVER_SYNCOBJ_TIMELINE,
    .kms_active = kms_active, .kms_vt_release = vt_release, .retire = retire, .connector_info = connector_info,
};

/** @brief Bind a matched PCI function before publishing its primary node. */
static int intel_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    return drm_pci_single_probe(pdev, id, &intel_hd520_driver, hd520_device_probe);
}

const struct pci_driver intel_hd520_pci_driver = {
    .name = "intel_hd520", .id_table = hd520_pci_ids, .probe = intel_probe,
};
