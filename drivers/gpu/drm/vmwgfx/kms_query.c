/* SPDX-License-Identifier: Apache-2.0 */
#include "kms.h"
#include "render.h"
#include <drm/drm_atomic_helper.h>

#include <drm/drm_edid.h>
#include <linux/dma-fence-chain.h>

static enum drm_connector_status detect_output(struct drm_connector *conn, bool force)
{
    (void)force;
    return svga_output_connected(conn->index) ?
        connector_status_connected : connector_status_disconnected;
}

static void vmw_guess_mode_timing(struct drm_display_mode *mode)
{
    mode->hsync_start = mode->hdisplay + 50;
    mode->hsync_end = mode->hdisplay + 100;
    mode->htotal = mode->hdisplay + 150;
    mode->vsync_start = mode->vdisplay + 50;
    mode->vsync_end = mode->vdisplay + 100;
    mode->vtotal = mode->vdisplay + 150;
    mode->clock = (u32)mode->htotal * mode->vtotal / 100 * 6;
}

static int vmw_connector_get_modes(struct drm_connector *conn)
{
    const struct drm_vmw_rect *preferred = &svga_layout[conn->index];
    int count = 0;
    if (svga_mode_fits(preferred->w, preferred->h)) {
        struct drm_display_mode *m = drm_mode_create(conn->dev);
        if (!m) return 0;
        m->type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED;
        m->flags = DRM_MODE_FLAG_NHSYNC | DRM_MODE_FLAG_PVSYNC;
        m->hdisplay = preferred->w;
        m->vdisplay = preferred->h;
        vmw_guess_mode_timing(m);
        drm_mode_set_name(m);
        drm_mode_probed_add(conn, m);
        ++count;
    }
    return count + drm_add_modes_noedid(conn, svga.max_width, svga.max_height);
}

static enum drm_mode_status vmw_mode_valid(struct drm_connector *conn, struct drm_display_mode *mode)
{
    (void)conn;
    return svga_mode_fits(mode->hdisplay, mode->vdisplay) ? MODE_OK : MODE_MEM;
}

void svga_modeset_update(struct drm_device *dev)
{
    if (!dev || !dev->mode_config.num_crtc) return;
    for (unsigned int i = 0; i < dev->mode_config.num_crtc; ++i) {
        struct vmw_display_unit *out = &svga.units[i];
        out->connector.status = svga_output_connected(i) ?
            connector_status_connected : connector_status_disconnected;
        svga_properties_readout(out);
        vmw_vkms_update(&out->crtc);
    }
}

/* Surface scanout uses the surface reservation even after a MOB rebind. */
static int vmw_prepare_fb(struct drm_plane *plane, struct drm_plane_state *ps)
{
    (void)plane;
    if (!ps->fb) return 0;
    struct svga_fb *fb = container_of(ps->fb, struct svga_fb, base);
    struct dma_resv *resv = fb->surface ? &fb->surface->resv : ps->fb->obj[0]->resv;
    struct dma_resv_iter it;
    struct dma_fence *fence, *wait = NULL;
    dma_resv_iter_begin(&it, resv, ps->fence ? DMA_RESV_USAGE_KERNEL : DMA_RESV_USAGE_WRITE);
    dma_resv_for_each_fence_unlocked(&it, fence) {
        if (dma_resv_iter_is_restarted(&it)) {
            dma_fence_put(wait);
            wait = dma_fence_get(ps->fence);
        }
        if (!wait) {
            wait = dma_fence_get(fence);
            continue;
        }
        struct dma_fence_chain *chain = dma_fence_chain_alloc();
        if (!chain) {
            dma_resv_iter_end(&it);
            dma_fence_put(wait);
            return -ENOMEM;
        }
        dma_fence_chain_init(chain, wait, dma_fence_get(fence), 1);
        wait = &chain->base;
    }
    dma_resv_iter_end(&it);
    if (wait) {
        dma_fence_put(ps->fence);
        ps->fence = wait;
    }
    return 0;
}

static int check_plane(struct drm_plane *plane, struct drm_atomic_state *state)
{
    struct drm_plane_state *ps = drm_atomic_get_new_plane_state(state, plane);
    struct drm_crtc_state *cs = ps->crtc ? drm_atomic_get_new_crtc_state(state, ps->crtc) : NULL;
    bool cursor = plane->type == DRM_PLANE_TYPE_CURSOR;
    int ret = drm_atomic_helper_check_plane_state(ps, cs, DRM_PLANE_NO_SCALING,
                                                  DRM_PLANE_NO_SCALING, cursor, cursor);
    if (ret || !cursor || !ps->fb) return ret;
    return ps->crtc_w == 64 && ps->crtc_h == 64 ? 0 : -EINVAL;
}

int svga_modeset_init(struct drm_device *dev)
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
        .atomic_check = svga_atomic_check, .atomic_commit = drm_atomic_helper_commit,
        .fb_create = svga_fb_create,
    };
    static const struct drm_mode_config_helper_funcs mode_helpers = {
        .atomic_commit_setup = vmw_atomic_commit_setup,
        .atomic_commit_tail = vmw_atomic_commit_tail,
    };
    static const struct drm_connector_funcs connector_funcs = {
        .reset = drm_atomic_helper_connector_reset,
        .atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
        .atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
        .fill_modes = drm_helper_probe_single_connector_modes,
        .detect = detect_output, .destroy = drm_connector_cleanup,
    };
    static const struct drm_connector_helper_funcs helpers = {
        .get_modes = vmw_connector_get_modes, .mode_valid = vmw_mode_valid,
    };
    dev->mode_config.funcs = &funcs;
    dev->mode_config.helper_private = &mode_helpers;
    dev->mode_config.preferred_depth = 32;
    dev->mode_config.cursor_width = dev->mode_config.cursor_height = 64;
    dev->mode_config.max_width = svga.max_width;
    dev->mode_config.max_height = svga.max_height;
    static const struct drm_encoder_funcs encoders = { .destroy = drm_encoder_cleanup };
    static const u32 formats[] = { DRM_FORMAT_XRGB8888, DRM_FORMAT_ARGB8888 };
    int ret;
    for (unsigned int i = 0; i < svga_num_outputs; ++i) {
        struct vmw_display_unit *unit = &svga.units[i];
        ret = drm_universal_plane_init(dev, &unit->primary, 0, &plane_funcs, formats, 2,
                                       NULL, DRM_PLANE_TYPE_PRIMARY, NULL);
        if (ret) return ret;
    }
    for (unsigned int i = 0; i < svga_num_outputs; ++i) {
        struct vmw_display_unit *unit = &svga.units[i];
        struct drm_plane *cursor = svga_cursor_limit() ? &unit->cursor : NULL;
        if (cursor) {
            ret = drm_universal_plane_init(dev, cursor, 0, &plane_funcs, formats + 1, 1,
                                           NULL, DRM_PLANE_TYPE_CURSOR, NULL);
            if (ret) return ret;
        }
        ret = drm_crtc_init_with_planes(dev, &unit->crtc, &unit->primary, cursor,
                                         &svga_crtc_funcs, NULL);
        if (ret) return ret;
        ret = drm_encoder_init(dev, &unit->encoder, &encoders, DRM_MODE_ENCODER_VIRTUAL, NULL);
        if (ret) return ret;
        unit->encoder.possible_crtcs = drm_crtc_mask(&unit->crtc);
        ret = drm_connector_init(dev, &unit->connector, &connector_funcs, DRM_MODE_CONNECTOR_VIRTUAL);
        if (ret) return ret;
        drm_connector_helper_add(&unit->connector, &helpers);
        ret = drm_connector_attach_encoder(&unit->connector, &unit->encoder);
        if (ret) return ret;
    }
    static const struct drm_plane_helper_funcs plane_helpers = { .atomic_check = check_plane, .prepare_fb = vmw_prepare_fb };
    struct drm_plane *plane;
    drm_for_each_plane(plane, dev) drm_plane_helper_add(plane, &plane_helpers);
    drm_mode_config_reset(dev);
    ret = vmw_topology_init(dev);
    if (ret) return ret;
    ret = svga_properties_init(dev);
    if (!ret) svga_modeset_update(dev);
    return ret;
}
