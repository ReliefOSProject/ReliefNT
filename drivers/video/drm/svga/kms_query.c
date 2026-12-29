/* SPDX-License-Identifier: Apache-2.0 */
#include "kms.h"
#include <drm/drm_atomic_helper.h>
#include <reliefnt/graphics_service.h>

static const uint16_t common_sizes[][2] = {
    {1920, 1080}, {1600, 900}, {1280, 1024}, {1280, 720}, {1024, 768},
    {800, 600}, {640, 480},
};
#define MODE_COUNT (1 + sizeof(common_sizes) / sizeof(common_sizes[0]))

static unsigned modes_get(unsigned unit, struct drm_display_mode modes[MODE_COUNT])
{
    if (!svga_output_connected(unit))
        return 0;
    unsigned count = 0;
    const struct drm_vmw_rect *preferred = &svga_layout[unit];
    if (svga_mode_fits(preferred->w, preferred->h))
        drm_kms_virtual_mode(&modes[count++], preferred->w, preferred->h, true);
    for (unsigned i = 0; i < MODE_COUNT - 1; ++i) {
        uint32_t w = common_sizes[i][0], h = common_sizes[i][1];
        if (!svga_mode_fits(w, h) ||
            (count && w == modes[0].hdisplay && h == modes[0].vdisplay))
            continue;
        drm_kms_virtual_mode(&modes[count], w, h, count == 0);
        ++count;
    }
    return count;
}

int svga_connector_info(uint32_t index, struct graphics_connector_info *out)
{
    if (index >= svga_num_outputs)
        return -ENOENT;
    struct drm_display_mode modes[MODE_COUNT];
    unsigned count = modes_get(index, modes);
    *out = (struct graphics_connector_info){
        .connected = svga_output_connected(index),
        .enabled = svga_kms_active() && svga_scanout_visible(&svga_scanouts[index]),
    };
    for (unsigned i = 0; i < count && i < sizeof(out->widths) / sizeof(out->widths[0]); ++i) {
        out->widths[i] = modes[i].hdisplay;
        out->heights[i] = modes[i].vdisplay;
        ++out->mode_count;
    }
    return 0;
}

static enum drm_connector_status detect_output(struct drm_connector *conn, bool force)
{
    (void)force;
    return svga_output_connected(conn->index) ?
        connector_status_connected : connector_status_disconnected;
}

static int get_modes(struct drm_connector *conn)
{
    struct drm_display_mode modes[MODE_COUNT];
    unsigned count = modes_get(conn->index, modes);
    return drm_kms_add_modes(conn, modes, count);
}

static int prepare(struct drm_device *dev, uint32_t command)
{
    (void)dev;
    if (command != DRM_IOCTL_MODE_ATOMIC)
        svga_atomic_drain();
    return 0;
}

static void readout(struct drm_device *dev)
{
    for (unsigned int i = 0; i < dev->mode_config.num_crtc; ++i) {
        struct drm_kms_output *out = &dev->mode_config.outputs[i];
        const struct svga_scanout *s = &svga_scanouts[i];
        out->crtc.enabled = s->mode_blob != NULL;
        (void)drm_mode_convert_umode(dev, &out->crtc.mode, &s->mode);
        out->crtc.x = s->x;
        out->crtc.y = s->y;
        out->primary.crtc = s->plane_routed ? &out->crtc : NULL;
        out->primary.fb = s->fb ? &s->fb->base : NULL;
        out->cursor.crtc = s->cursor.routed ? &out->crtc : NULL;
        out->cursor.fb = s->cursor.fb ? &s->cursor.fb->base : NULL;
        out->encoder.crtc = s->connector_routed ? &out->crtc : NULL;
        out->connector.encoder = s->connector_routed ? &out->encoder : NULL;
        out->connector.status = svga_output_connected(i) ?
            connector_status_connected : connector_status_disconnected;
        svga_properties_readout(out);
    }
    drm_atomic_readout_properties(dev);
}

static int check_plane(struct drm_plane *plane, struct drm_atomic_state *state)
{
    struct drm_plane_state *ps = drm_atomic_get_new_plane_state(state, plane);
    struct drm_crtc_state *cs = ps->crtc ? drm_atomic_get_new_crtc_state(state, ps->crtc) : NULL;
    return drm_atomic_helper_check_plane_state(ps, cs, DRM_PLANE_NO_SCALING, DRM_PLANE_NO_SCALING,
                                               plane->type == DRM_PLANE_TYPE_CURSOR, false);
}

int svga_modeset_init(struct drm_device *dev)
{
    static const struct drm_plane_funcs plane_funcs = {
        .update_plane = drm_atomic_helper_update_plane,
        .disable_plane = drm_atomic_helper_disable_plane,
        .destroy = drm_plane_cleanup,
    };
    static const struct drm_mode_config_funcs funcs = {
        .atomic_state_alloc = svga_atomic_state_alloc, .atomic_state_free = svga_atomic_state_free,
        .atomic_prepare = svga_atomic_prepare,
        .atomic_check = svga_atomic_check, .atomic_commit = svga_atomic_commit,
        .fb_create = svga_fb_create, .remove_fb = svga_remove_fb,
        .prepare = prepare, .readout = readout,
    };
    static const struct drm_connector_funcs connector_funcs = {
        .fill_modes = drm_helper_probe_single_connector_modes,
        .detect = detect_output, .destroy = drm_connector_cleanup,
    };
    static const struct drm_connector_helper_funcs helpers = {
        .get_modes = get_modes,
    };
    dev->mode_config.funcs = &funcs;
    dev->mode_config.max_width = svga.max_width;
    dev->mode_config.max_height = svga.max_height;
    int ret = drm_kms_init_outputs(dev, &(const struct drm_kms_layout){
        .count = svga_num_outputs,
        .crtc_id = SVGA_CRTC_ID, .encoder_id = SVGA_ENCODER_ID, .connector_id = SVGA_CONNECTOR_ID,
        .primary_id = SVGA_PLANE_ID, .cursor_id = svga_cursor_limit() ? SVGA_CURSOR_PLANE_ID : 0,
        .type_id = SVGA_PLANE_TYPE_ID, .connector_type = DRM_MODE_CONNECTOR_VIRTUAL,
        .encoder_type = DRM_MODE_ENCODER_VIRTUAL, .connector_funcs = &connector_funcs,
        .connector_helpers = &helpers, .crtc_funcs = &svga_crtc_funcs,
        .primary_funcs = &plane_funcs, .cursor_funcs = &plane_funcs,
    });
    if (ret) return ret;
    static const struct drm_plane_helper_funcs plane_helpers = { .atomic_check = check_plane };
    struct drm_plane *plane;
    drm_for_each_plane(plane, dev) drm_plane_helper_add(plane, &plane_helpers);
    return svga_properties_init(dev);
}
