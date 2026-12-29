/* SPDX-License-Identifier: Apache-2.0 */
#include "kms.h"
#include <reliefnt/graphics_service.h>

/** @brief Enumerate driver-valid modes with the host's preferred dimensions first.
 * @param output Hardware output. @param modes At least ten writable elements.
 * @return Number of populated modes; disconnected outputs expose no modes.
 */
static unsigned modes_get(struct vg_device *vg, unsigned output, struct drm_display_mode *modes)
{
    if(!vg->display.pmodes[output].enabled)return 0;
    uint32_t width=vg->display.pmodes[output].r.width,height=vg->display.pmodes[output].r.height;
    unsigned count=0;
    if(width>=320 && height>=200 && width<=VG_MAX_WIDTH && height<=VG_MAX_HEIGHT)
        drm_kms_virtual_mode(&modes[count++],width,height,true);
    static const uint16_t sizes[][2]={{640,480},{800,600},{1024,768},{1280,720},{1280,800},
        {1440,900},{1600,900},{1920,1080},{2560,1440}};
    for(unsigned i=0;i<sizeof(sizes)/sizeof(sizes[0]);++i) {
        if(sizes[i][0]==width && sizes[i][1]==height)continue;
        drm_kms_virtual_mode(&modes[count++],sizes[i][0],sizes[i][1],false);
    }
    return count;
}

/** @brief Publish a pointer-free copy for standard sysfs connector attributes.
 * @param index Hardware output. @param out Copied destination.
 * @return Zero or errno; execution ownership serializes EDID/display refresh.
 */
int vg_connector_info(struct drm_device *dev, uint32_t index,struct graphics_connector_info *out)
{
    struct vg_device *vg = to_vg(dev);
    if(!vg->ready || vg->fault)return -ENODEV;
    if(index>=vg->scanout_count)return -ENOENT;
    *out=(struct graphics_connector_info){.connected=vg->display.pmodes[index].enabled,
        .enabled=vg->outputs[index].enabled,.edid_size=vg->edid[index].size};
    struct drm_display_mode modes[10];out->mode_count=modes_get(vg, index,modes);
    for(unsigned i=0;i<out->mode_count;++i){out->widths[i]=modes[i].hdisplay;out->heights[i]=modes[i].vdisplay;}
    if(out->edid_size)__builtin_memcpy(out->edid,vg->edid[index].edid,out->edid_size);
    return 0;
}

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
    struct drm_display_mode modes[10];
    unsigned count = modes_get(vg, conn->index, modes);
    return drm_kms_add_modes(conn, modes, count);
}

static int prepare(struct drm_device *dev, uint32_t command)
{
    struct vg_device *vg = to_vg(dev);
    (void)command;
    return vg->ready && !vg->fault ? 0 : -EIO;
}

static void readout(struct drm_device *dev)
{
    struct vg_device *vg = to_vg(dev);
    for (unsigned int i = 0; i < dev->mode_config.num_crtc; ++i) {
        struct drm_kms_output *out = &dev->mode_config.outputs[i];
        const struct vg_output *hw = &vg->outputs[i];
        out->crtc.enabled = hw->enabled;
        (void)drm_mode_convert_umode(dev, &out->crtc.mode, &hw->mode);
        out->crtc.x = hw->x;
        out->crtc.y = hw->y;
        out->primary.crtc = out->encoder.crtc = hw->enabled ? &out->crtc : NULL;
        out->primary.fb = hw->fb;
        out->connector.encoder = hw->enabled ? &out->encoder : NULL;
        drm_kms_set(&out->connector.base, VG_PROP_DPMS,
                    hw->enabled ? DRM_MODE_DPMS_ON : DRM_MODE_DPMS_OFF);
        drm_kms_readout_single(out, hw->mode_blob, hw->enabled, hw->fb, hw->x, hw->y);
    }
    drm_atomic_readout_properties(dev);
}

static int check_pipe(struct drm_crtc *crtc, struct drm_atomic_state *state)
{
    struct vg_device *vg = to_vg(crtc->dev);
    unsigned int i = drm_crtc_index(crtc);
    struct drm_crtc_state *cs = drm_atomic_get_new_crtc_state(state, crtc);
    if (vg->outputs[i].owner && vg->outputs[i].owner != state->file_priv) return -EACCES;
    if (!cs->enable) return 0;
    if (!vg->display.pmodes[i].enabled || cs->mode.hdisplay > VG_MAX_WIDTH ||
        cs->mode.vdisplay > VG_MAX_HEIGHT ||
        (cs->mode.flags & (DRM_MODE_FLAG_INTERLACE | DRM_MODE_FLAG_DBLSCAN | DRM_MODE_FLAG_3D_MASK)))
        return -EINVAL;
    return 0;
}

int vg_modeset_refresh(struct drm_device *dev)
{
    struct vg_device *vg = to_vg(dev);
    for (unsigned int i = 0; i < dev->mode_config.num_connector; ++i) {
        struct drm_kms_output *out = &dev->mode_config.outputs[i];
        const struct virtio_gpu_resp_edid *edid = &vg->edid[i];
        int ret = drm_kms_update_edid(out, edid->edid, edid->size, VG_PROP_EDID);
        if (ret)
            return ret;
        out->connector.status = vg->display.pmodes[i].enabled ?
            connector_status_connected : connector_status_disconnected;
        out->connector.display_info.width_mm = edid->size ? edid->edid[21] * 10u : 0;
        out->connector.display_info.height_mm = edid->size ? edid->edid[22] * 10u : 0;
    }
    return 0;
}

int vg_modeset_init(struct drm_device *dev)
{
    struct vg_device *vg = to_vg(dev);
    static const struct drm_mode_config_funcs funcs = {
        .fb_create = vg_fb_create, .remove_fb = vg_remove_fb,
        .atomic_check = drm_kms_check_single, .atomic_commit = drm_kms_commit_single,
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
    dev->mode_config.max_width = VG_MAX_WIDTH;
    dev->mode_config.max_height = VG_MAX_HEIGHT;
    int ret = drm_kms_init_outputs(dev, &(const struct drm_kms_layout){
        .count = vg->scanout_count,
        .crtc_id = VG_CRTC, .encoder_id = VG_ENCODER, .connector_id = VG_CONNECTOR,
        .primary_id = VG_PLANE, .type_id = VG_PROP_PLANE_TYPE,
        .connector_type = DRM_MODE_CONNECTOR_VIRTUAL, .encoder_type = DRM_MODE_ENCODER_VIRTUAL,
        .connector_funcs = &connector_funcs,
        .connector_helpers = &helpers, .crtc_funcs = &vg_crtc_funcs,
        .primary_funcs = &vg_primary_funcs,
    });
    if (!ret)
        ret = drm_kms_property_add(dev, &(const struct drm_kms_property){
            .id = VG_PROP_EDID, .name = "EDID", .flags = DRM_MODE_PROP_BLOB | DRM_MODE_PROP_IMMUTABLE,
        });
    if (!ret)
        ret = drm_kms_property_add(dev, &(const struct drm_kms_property){
            .id = VG_PROP_DPMS, .name = "DPMS", .flags = DRM_MODE_PROP_ENUM, .count = 4,
            .enums = (const struct drm_prop_enum_list[]){
                {DRM_MODE_DPMS_ON, "On"}, {DRM_MODE_DPMS_STANDBY, "Standby"},
                {DRM_MODE_DPMS_SUSPEND, "Suspend"}, {DRM_MODE_DPMS_OFF, "Off"},
            },
        });
    static const struct drm_crtc_helper_funcs crtc_helpers = { .atomic_check = check_pipe };
    for (unsigned i = 0; !ret && i < vg->scanout_count; ++i) {
        struct drm_kms_output *out = &dev->mode_config.outputs[i];
        out->program = vg_program_pipe;
        drm_crtc_helper_add(&out->crtc, &crtc_helpers);
        struct drm_mode_object *obj = &out->connector.base;
        ret = drm_kms_attach(obj, VG_PROP_EDID, 0);
        if (!ret)
            ret = drm_kms_attach(obj, VG_PROP_DPMS, DRM_MODE_DPMS_OFF);
    }
    if (!ret) ret = drm_kms_atomic_properties_init(dev, 20);
    return ret ? ret : vg_modeset_refresh(dev);
}
