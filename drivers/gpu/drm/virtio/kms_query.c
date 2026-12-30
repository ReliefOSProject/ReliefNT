/* SPDX-License-Identifier: Apache-2.0 */
#include "kms.h"
#include <drm/drm_atomic_helper.h>

#include <drm/drm_edid.h>

static enum drm_connector_status detect_output(struct drm_connector *conn, bool force)
{
    struct vg_device *vg = to_vg(conn->dev);
    (void)force;
    return vg->display.pmodes[conn->index].enabled ?
        connector_status_connected : connector_status_disconnected;
}

static int get_modes(struct drm_connector *conn)
{
    struct vg_device *vg = to_vg(conn->dev);
    int count = drm_edid_connector_add_modes(conn);
    if (count) return count;
    const struct virtio_gpu_rect *r = &vg->display.pmodes[conn->index].r;
    count = drm_add_modes_noedid(conn, VG_MAX_WIDTH, VG_MAX_HEIGHT);
    if (!r->width || !r->height) {
        drm_set_preferred_mode(conn, 1024, 768);
    } else {
        struct drm_display_mode *mode = drm_cvt_mode(conn->dev, r->width, r->height,
                                                      60, false, false, false);
        if (mode) {
            mode->type |= DRM_MODE_TYPE_PREFERRED;
            drm_mode_probed_add(conn, mode);
            ++count;
        }
    }
    return count;
}

static enum drm_mode_status virtio_gpu_conn_mode_valid(struct drm_connector *conn,
                                                        struct drm_display_mode *mode)
{
    const struct virtio_gpu_rect *r = &to_vg(conn->dev)->display.pmodes[conn->index].r;
    if (!(mode->type & DRM_MODE_TYPE_PREFERRED) ||
        (mode->hdisplay == 1024 && mode->vdisplay == 768)) return MODE_OK;
    return mode->hdisplay <= r->width && r->width - mode->hdisplay <= 16 &&
           mode->vdisplay <= r->height && r->height - mode->vdisplay <= 16 ? MODE_OK : MODE_BAD;
}

static int virtio_get_edid_block(void *data, u8 *buf, unsigned int block, size_t len)
{
    const struct virtio_gpu_resp_edid *resp = data;
    size_t offset = (size_t)block * EDID_LENGTH;
    if (resp->size > sizeof(resp->edid) || offset > resp->size || len > resp->size - offset)
        return -EINVAL;
    __builtin_memcpy(buf, resp->edid + offset, len);
    return 0;
}

static int check_pipe(struct drm_crtc *crtc, struct drm_atomic_state *state)
{
    struct vg_device *vg = to_vg(crtc->dev);
    unsigned int i = drm_crtc_index(crtc);
    struct drm_crtc_state *cs = drm_atomic_get_new_crtc_state(state, crtc);
    if (vg->fault) return -EIO;
    struct drm_plane_state *ps = drm_atomic_get_new_plane_state(state, crtc->primary);
    struct drm_plane_state unchanged;
    if (!ps) {
        unchanged = *crtc->primary->state;
        ps = &unchanged;
    }
    if (cs->active && (!ps->fb || ps->crtc != crtc)) return -EINVAL;
    if (ps->fb && ((ps->src_x | ps->src_y) & 0xffff)) return -EINVAL;
    if (!cs->enable) return 0;
    if (!vg->display.pmodes[i].enabled || cs->mode.hdisplay > VG_MAX_WIDTH ||
        cs->mode.vdisplay > VG_MAX_HEIGHT ||
        (cs->mode.flags & (DRM_MODE_FLAG_INTERLACE | DRM_MODE_FLAG_DBLSCAN | DRM_MODE_FLAG_3D_MASK)))
        return -EINVAL;
    return drm_atomic_helper_check_plane_state(ps, cs, DRM_PLANE_NO_SCALING,
                                                DRM_PLANE_NO_SCALING, false, false);
}

int vg_modeset_refresh(struct drm_device *dev)
{
    struct vg_device *vg = to_vg(dev);
    for (unsigned int i = 0; i < dev->mode_config.num_connector; ++i) {
        struct virtio_gpu_output *out = &vg->outputs[i];
        const struct drm_edid *edid = drm_edid_read_custom(&out->connector,
                                             virtio_get_edid_block, &vg->edid[i]);
        int ret = drm_edid_connector_update(&out->connector, edid);
        drm_edid_free(edid);
        if (ret) return ret;
        out->connector.status = vg->display.pmodes[i].enabled ?
            connector_status_connected : connector_status_disconnected;
    }
    return 0;
}

int vg_modeset_init(struct drm_device *dev)
{
    struct vg_device *vg = to_vg(dev);
    static const struct drm_mode_config_funcs funcs = {
        .fb_create = vg_fb_create,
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
        .get_modes = get_modes, .mode_valid = virtio_gpu_conn_mode_valid,
    };
    dev->mode_config.funcs = &funcs;
    dev->mode_config.max_width = VG_MAX_WIDTH;
    dev->mode_config.max_height = VG_MAX_HEIGHT;
    static const struct drm_encoder_funcs encoder_funcs = { .destroy = drm_encoder_cleanup };
    static const u32 formats[] = { DRM_FORMAT_XRGB8888, DRM_FORMAT_ARGB8888 };
    int ret = 0;
    static const struct drm_crtc_helper_funcs crtc_helpers = {
        .atomic_check = check_pipe, .atomic_flush = virtio_gpu_crtc_atomic_flush,
    };
    for (unsigned i = 0; !ret && i < vg->scanout_count; ++i) {
        struct virtio_gpu_output *out = &vg->outputs[i];
        ret = drm_universal_plane_init(dev, &out->primary, 0, &vg_primary_funcs,
                                       formats, 2, NULL, DRM_PLANE_TYPE_PRIMARY, NULL);
        if (ret) return ret;
        static const u32 cursor_formats[] = { DRM_FORMAT_ARGB8888 };
        ret = drm_universal_plane_init(dev, &out->cursor_plane, 0, &vg_primary_funcs,
                                       cursor_formats, 1, NULL, DRM_PLANE_TYPE_CURSOR, NULL);
        if (ret) return ret;
        drm_plane_helper_add(&out->cursor_plane, &virtio_gpu_cursor_helper_funcs);
        ret = drm_crtc_init_with_planes(dev, &out->crtc, &out->primary, &out->cursor_plane,
                                        &vg_crtc_funcs, NULL);
        if (ret) return ret;
        ret = drm_encoder_init(dev, &out->encoder, &encoder_funcs, DRM_MODE_ENCODER_VIRTUAL, NULL);
        if (ret) return ret;
        out->encoder.possible_crtcs = drm_crtc_mask(&out->crtc);
        ret = drm_connector_init(dev, &out->connector, &connector_funcs, DRM_MODE_CONNECTOR_VIRTUAL);
        if (ret) return ret;
        drm_connector_helper_add(&out->connector, &helpers);
        ret = drm_connector_attach_encoder(&out->connector, &out->encoder);
        if (ret) return ret;
        static const struct drm_plane_helper_funcs plane_helpers = {
            .get_scanout_buffer = vg_get_scanout_buffer,
            .panic_flush = vg_panic_flush,
        };
        drm_crtc_helper_add(&out->crtc, &crtc_helpers);
        drm_plane_helper_add(&out->primary, &plane_helpers);
        drm_connector_attach_edid_property(&out->connector);
        drm_plane_enable_fb_damage_clips(&out->primary);
    }
    drm_mode_config_reset(dev);
    return vg_modeset_refresh(dev);
}
