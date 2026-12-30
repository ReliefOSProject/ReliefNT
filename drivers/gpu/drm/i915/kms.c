/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/mm.h>
#include <linux/err.h>
#include "hd520.h"
#include "i915_gem_object.h"
#include <drm/drm_managed.h>
#include <drm/drm_atomic_helper.h>
#include <linux/dma-resv.h>
#include <reliefnt/console.h>
#include <reliefnt/heap.h>
#include <reliefnt/time.h>

/* Back buffers retain their framebuffer until the display engine retires it. */
static struct {
    struct drm_framebuffer *fb;
    struct framebuffer_damage pending[2];
    bool dirty_queued, active;
} output;

static int dirty(struct drm_framebuffer *fb, struct drm_file *file, unsigned int flags,
                unsigned int color, struct drm_clip_rect *clips, unsigned int count);

static void fb_destroy(struct drm_framebuffer *fb)
{
    drm_framebuffer_cleanup(fb);
    drm_gem_object_put(fb->obj[0]);
    kernel_free(fb);
}

static struct drm_framebuffer *fb_create(struct drm_device *dev, struct drm_file *file,
                                         const struct drm_mode_fb_cmd2 *cmd)
{
    static const struct drm_framebuffer_funcs funcs = {.destroy = fb_destroy, .dirty = dirty};
    uint32_t pitch = cmd->pitches[0];
    if (cmd->offsets[0] || (pitch & 3) || pitch > hd520.display.pitch)
        return ERR_PTR(-EINVAL);
    struct drm_gem_object *bo = drm_gem_object_lookup(file, cmd->handles[0]);
    if (!bo)
        return ERR_PTR(-ENOENT);
    dma_addr_t physical = to_intel_bo(bo)->dma_addr;
    uint64_t bytes = (uint64_t)pitch * cmd->height;
    if (!physical || physical >= HD520_PHY_LIMIT || bytes > HD520_PHY_LIMIT - physical ||
        bytes > bo->size) {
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

/** @brief Restore the console and release the scanout even on a hardware fault. */
static int release_output(void)
{
    int ret = hd520_present_cancel(&hd520);
    if (output.fb)
        drm_framebuffer_put(output.fb);
    output.fb = NULL;
    output.active = false;
    output.dirty_queued = false;
    if (ret) {
        hd520.fault = true;
        console_error("[intel-hd520] display handoff did not retire (%d)\n", ret);
    }
    return ret;
}

static enum drm_connector_status detect_output(struct drm_connector *conn, bool force)
{
    (void)conn;
    (void)force;
    return connector_status_connected;
}

static int get_modes(struct drm_connector *conn)
{
    struct drm_display_mode *mode = drm_mode_duplicate(conn->dev, &hd520.display.mode);
    if (!mode) return 0;
    drm_mode_probed_add(conn, mode);
    return 1;
}

static const struct drm_crtc_funcs hd520_crtc_funcs;
static int hd520_check_pipe(struct drm_crtc *crtc, struct drm_atomic_state *state);
static void intel_crtc_atomic_flush(struct drm_crtc *crtc, struct drm_atomic_state *state);

int intel_modeset_init(struct drm_device *dev)
{
    static const struct drm_plane_funcs plane_funcs = {
        .reset = drm_atomic_helper_plane_reset,
        .atomic_duplicate_state = drm_atomic_helper_plane_duplicate_state,
        .atomic_destroy_state = drm_atomic_helper_plane_destroy_state,
        .update_plane = drm_atomic_helper_update_plane,
        .disable_plane = drm_atomic_helper_disable_plane,
        .destroy = drm_plane_cleanup,
    };
    static const struct drm_mode_config_funcs funcs = {
        .fb_create = fb_create,
        .atomic_check = drm_atomic_helper_check, .atomic_commit = drm_atomic_helper_commit,
    };
    static const struct drm_connector_funcs connector_funcs = {
        .reset = drm_atomic_helper_connector_reset,
        .atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
        .atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
        .fill_modes = drm_helper_probe_single_connector_modes,
        .detect = detect_output, .destroy = drm_connector_cleanup,
    };
    static const struct drm_connector_helper_funcs helpers = {
        .get_modes = get_modes,
    };
    dev->mode_config.funcs = &funcs;
    dev->mode_config.preferred_depth = 24;
    dev->mode_config.prefer_shadow = 1;
    dev->mode_config.max_width = hd520.display.mode.hdisplay;
    dev->mode_config.max_height = hd520.display.mode.vdisplay;
    struct intel_crtc *pipe = dev->dev_private;
    static const struct drm_encoder_funcs encoder_funcs = { .destroy = drm_encoder_cleanup };
    static const u32 formats[] = { DRM_FORMAT_XRGB8888, DRM_FORMAT_ARGB8888 };
    int ret = drm_universal_plane_init(dev, &pipe->primary, 0, &plane_funcs, formats, 2,
                                       NULL, DRM_PLANE_TYPE_PRIMARY, NULL);
    if (ret) return ret;
    ret = drm_crtc_init_with_planes(dev, &pipe->base, &pipe->primary, NULL, &hd520_crtc_funcs, NULL);
    if (ret) return ret;
    ret = drm_encoder_init(dev, &pipe->encoder, &encoder_funcs, DRM_MODE_ENCODER_TMDS, NULL);
    if (ret) return ret;
    pipe->encoder.possible_crtcs = drm_crtc_mask(&pipe->base);
    ret = drm_connector_init(dev, &pipe->connector, &connector_funcs, DRM_MODE_CONNECTOR_eDP);
    if (ret) return ret;
    drm_connector_helper_add(&pipe->connector, &helpers);
    ret = drm_connector_attach_encoder(&pipe->connector, &pipe->encoder);
    if (ret) return ret;
    static const struct drm_crtc_helper_funcs crtc_helpers = {
        .atomic_check = hd520_check_pipe, .atomic_flush = intel_crtc_atomic_flush,
    };
    drm_crtc_helper_add(&pipe->base, &crtc_helpers);
    drm_mode_config_reset(dev);
    return 0;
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
static int submit_frame(struct drm_framebuffer *fb)
{
    struct dma_resv_iter it;
    dma_resv_iter_begin(&it, fb->obj[0]->resv, DMA_RESV_USAGE_WRITE);
    bool pending = dma_resv_iter_first_unlocked(&it) != NULL;
    dma_resv_iter_end(&it);
    if (pending) return -EAGAIN;
    unsigned back = hd520.front == 0 ? 1 : 0;
    int ret = hd520_present(&hd520, fb->obj[0], fb->pitches[0], back, output.pending[back]);
    if (!ret) {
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

/** @brief Progress rendering from the display worker without a vblank wait. */
static uint32_t retire(struct drm_device *device, uint32_t budget)
{
    (void)device;
    if (!budget || !hd520.ready || hd520.fault)
        return 0;
    uint32_t done = 0;
    if (hd520.back >= 0) {
        if (hd520_present_poll(&hd520))
            return 0;
        ++done;
    }
    if (done < budget && output.dirty_queued) {
        int ret = submit_frame(output.fb);
        if (ret) {
            output.dirty_queued = false;
            if (!hd520.fault)
                console_warn("[intel-hd520] dirty framebuffer submission failed (%d)\n", ret);
        }
        ++done;
    }
    return done;
}

static void intel_display_work(struct work_struct *work)
{
    struct hd520_device *device = container_of(to_delayed_work(work), struct hd520_device, retire_work);
    retire(pci_get_drvdata(device->pdev), 2);
    if (device->ready && !device->fault && (device->back >= 0 || output.dirty_queued))
        schedule_delayed_work(&device->retire_work, 1);
}

/** @brief Complete a legacy modeset before returning to its caller. */
static int wait_present(void)
{
    int ret;
    do {
        ret = hd520_present_poll(&hd520);
    } while (ret == -EAGAIN);
    return ret;
}

/** @brief Only the firmware-selected eDP timing and full-size scanout are supported. */
static int hd520_check_pipe(struct drm_crtc *crtc, struct drm_atomic_state *state)
{
    struct drm_crtc_state *cs = drm_atomic_get_new_crtc_state(state, crtc);
    struct drm_plane_state *ps = drm_atomic_get_new_plane_state(state, crtc->primary);
    if (hd520.fault) return -EIO;
    struct drm_plane_state unchanged;
    if (!ps) {
        unchanged = *crtc->primary->state;
        ps = &unchanged;
    }
    if (cs->enable && !drm_mode_equal(&cs->mode, &hd520.display.mode)) return -EINVAL;
    if (cs->active && (!ps->fb || ps->crtc != crtc)) return -EINVAL;
    if (ps->fb && (ps->src_x || ps->src_y || !scanout_size(ps->fb))) return -EINVAL;
    return drm_atomic_helper_check_plane_state(ps, cs, DRM_PLANE_NO_SCALING,
                                               DRM_PLANE_NO_SCALING, false, false);
}

static int program_frame(struct drm_framebuffer *fb)
{
    int ret = wait_present();
    if (ret) return ret;
    record_damage(full_frame());
    ret = submit_frame(fb);
    if (ret) return ret;
    output.active = true;
    return wait_present();
}

/** @brief Retire the private scanout before signaling the atomic flip event. */
static void intel_crtc_atomic_flush(struct drm_crtc *crtc, struct drm_atomic_state *state)
{
    struct drm_crtc_state *cs = drm_atomic_get_new_crtc_state(state, crtc);
    struct drm_plane_state *ps = drm_atomic_get_new_plane_state(state, crtc->primary);
    int ret;
    if (!ps) ps = crtc->primary->state;
    if (cs->active) {
        ret = program_frame(ps->fb);
    } else {
        ret = release_output();
        if (!ret && cs->enable) {
            output.fb = ps->fb;
            if (output.fb) drm_framebuffer_get(output.fb);
        }
    }
    if (ret) console_warn("[i915] display commit failed (%d)\n", ret);
    if (cs->event) {
        uint64_t now = time_uptime_us();
        cs->event->event.vbl.tv_sec = now / 1000000;
        cs->event->event.vbl.tv_usec = now % 1000000;
        cs->event->event.vbl.sequence = hd520.display.latched_frame;
        drm_send_event(crtc->dev, &cs->event->base);
        cs->event = NULL;
    }
}

static const struct drm_crtc_funcs hd520_crtc_funcs = {
    .reset = drm_atomic_helper_crtc_reset,
    .atomic_duplicate_state = drm_atomic_helper_crtc_duplicate_state,
    .atomic_destroy_state = drm_atomic_helper_crtc_destroy_state,
    .destroy = drm_crtc_cleanup, .set_config = drm_atomic_helper_set_config, .page_flip = drm_atomic_helper_page_flip,
};

static int dirty(struct drm_framebuffer *fb, struct drm_file *file, unsigned int flags,
                unsigned int color, struct drm_clip_rect *clips, unsigned int count)
{
    (void)flags;
    (void)color;
    (void)file;
    if (!output.active || output.fb != fb)
        return 0; /* The next activation will copy the complete framebuffer. */
    struct framebuffer_damage merged = {0};
    if (count) {
        const struct drm_display_mode *mode = &hd520.display.mode;
        for (unsigned i = 0; i < count; ++i) {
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
    schedule_delayed_work(&hd520.retire_work, 0);
    return 0;
}

static int i915_gem_dumb_create(struct drm_file *file, struct drm_device *dev,
                                struct drm_mode_create_dumb *args)
{
    u32 cpp = (args->bpp + 7) / 8;
    if (cpp != 1 && cpp != 2 && cpp != 4) return -EINVAL;
    u64 pitch = ((u64)args->width * cpp + 63) & ~63ULL;
    /* Skylake linear remapping needs a page stride beyond the plane limit. */
    if (pitch > 8192 * cpp) pitch = PAGE_ALIGN(pitch);
    if (pitch > UINT32_MAX) return -EINVAL;
    args->pitch = pitch;
    args->size = PAGE_ALIGN(pitch * args->height);
    return i915_gem_create_dumb(file, dev, args);
}

static const struct pci_device_id hd520_pci_ids[] = {
    {PCI_DEVICE(0x8086, 0x1916), .class = 0x030000, .class_mask = 0xff0000}, {0},
};
MODULE_DEVICE_TABLE(pci, hd520_pci_ids);

static int intel_client_restore(struct drm_client_dev *client)
{
    drm_atomic_helper_shutdown(client->dev);
    return release_output();
}

static const struct drm_client_funcs intel_client_funcs = {
    .owner = THIS_MODULE,
    .restore = intel_client_restore,
    .unregister = drm_client_release,
};

DEFINE_DRM_GEM_FOPS(i915_driver_fops);

const struct drm_driver intel_hd520_driver = {
    .fops = &i915_driver_fops,
    .name = "intel_hd520", .desc = "Intel HD Graphics 520 DRM/KMS", .major = 1,
    .dumb_create = i915_gem_dumb_create,
    .driver_features = DRIVER_GEM | DRIVER_MODESET | DRIVER_ATOMIC | DRIVER_SYNCOBJ | DRIVER_SYNCOBJ_TIMELINE,
};

/** @brief Bind a matched PCI function before publishing its primary node. */
static int intel_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    struct drm_device *dev = drm_dev_alloc(&intel_hd520_driver, &pdev->dev);
    if (IS_ERR(dev)) return PTR_ERR(dev);
    int rc = hd520_device_probe(pdev, id);
    if (rc) goto put;
    INIT_DELAYED_WORK(&hd520.retire_work, intel_display_work);
    dev->dev_private = drmm_kzalloc(dev, sizeof(struct intel_crtc), GFP_KERNEL);
    rc = dev->dev_private ? drmm_mode_config_init(dev) : -ENOMEM;
    if (!rc) rc = intel_modeset_init(dev);
    if (!rc) rc = drm_dev_register(dev, 0);
    if (!rc) {
        pci_set_drvdata(pdev, dev);
        rc = drm_client_init(dev, &hd520.client, "fbdev", &intel_client_funcs);
        if (!rc) {
            drm_client_register(&hd520.client);
            return 0;
        }
        drm_dev_unregister(dev);
        pci_set_drvdata(pdev, NULL);
    }
    hd520_device_stop();
put:
    drm_dev_put(dev);
    return rc;
}

static void intel_hd520_pci_remove(struct pci_dev *pdev)
{
    struct drm_device *dev = pci_get_drvdata(pdev);
    pci_set_drvdata(pdev, NULL);
    drm_dev_unregister(dev);
    drm_atomic_helper_shutdown(dev);
    cancel_delayed_work_sync(&hd520.retire_work);
    (void)release_output();
    hd520_device_stop();
    drm_dev_put(dev);
}

static struct pci_driver intel_hd520_pci_driver = {
    .name = "i915", .id_table = hd520_pci_ids,
    .probe = intel_probe, .remove = intel_hd520_pci_remove,
};
module_pci_driver(intel_hd520_pci_driver);
MODULE_ALIAS("pci:v00008086d00001916sv*sd*bc03sc*i*");
MODULE_LICENSE("Apache-2.0");
MODULE_DESCRIPTION("Intel Skylake graphics DRM/KMS driver");
