/* SPDX-License-Identifier: Apache-2.0 */
#include "kms.h"
#include <reliefnt/usercopy.h>


/** @brief Test whether any hardware output is owned by DRM/KMS.
 * @return True for at least one enabled output; execution-owned snapshot.
 */
bool vg_kms_active(struct drm_device *dev)
{
    struct vg_device *vg = to_vg(dev);
    for(unsigned i=0;i<vg->scanout_count;++i)if(vg->outputs[i].enabled)return true;
    return false;
}

/** @brief Disable one scanout, fencing before releasing its cursor backing.
 * @param i Hardware output. @return Zero or errno, retaining state on failure.
 */
int vg_output_disable(struct vg_device *vg, unsigned i)
{
    if(i>=vg->scanout_count)return -EINVAL;
    struct vg_output *out=&vg->outputs[i];
    int rc=0;
    if(vg->fault && vg->transport.live && vg_device_fault(vg, -EIO))return -EIO;
    if(out->cursor && vg->transport.live)rc=vg_cursor_disable(vg, i);
    if(!rc && out->enabled && vg->transport.live)rc=vg_scanout(vg, i,0,(struct virtio_gpu_rect){0});
    if(rc && vg->transport.live && vg_device_fault(vg, rc))return rc;
    out->enabled=false;
    if(out->cursor){drm_gem_object_put(out->cursor);out->cursor=NULL;}
    return 0;
}

void vg_output_unbind(struct vg_device *vg, unsigned index)
{
    struct vg_output *out = &vg->outputs[index];
    struct drm_framebuffer *fb = out->fb;
    out->owner = NULL;
    out->fb = NULL;
    drm_property_replace_blob(&out->mode_blob, NULL);
    if (fb)
        drm_framebuffer_put(fb);
}

/** @brief Disable all user outputs and restore a retained VirtIO text scanout.
 * Task/execution context; failed-reset resources remain pinned in their owners.
 */
void vg_kms_vt_release(struct drm_device *dev)
{
    struct vg_device *vg = to_vg(dev);
    for(unsigned i=0;i<vg->scanout_count;++i) {
        if(vg_output_disable(vg, i))continue;
        vg_output_unbind(vg, i);
    }
    (void)vg_console_update(vg, true);
}

/** @brief Release a closing file's modes and framebuffer objects.
 * @param file Closing OFD. Task context, hardware drains before object destruction.
 */
void vg_kms_file_release(struct drm_file *file)
{
    struct vg_device *vg = to_vg(file->device);
    for(unsigned i=0;i<vg->scanout_count;++i) {
        if(vg->outputs[i].owner==file) {
            vg->outputs[i].owner = NULL;
            if (!vg_output_disable(vg, i))
                vg_output_unbind(vg, i);
        }
    }
}

/** @brief Retain the selected mode independently of DPMS and file blob handles. */
static void bind_output(struct vg_output *out, struct drm_file *file,
                        struct drm_framebuffer *fb, struct drm_property_blob *blob,
                        uint32_t x, uint32_t y, bool active)
{
    if (fb) drm_framebuffer_get(fb);
    if (out->fb) drm_framebuffer_put(out->fb);
    out->fb = fb;
    drm_property_replace_blob(&out->mode_blob, blob);
    out->mode = *(const struct drm_mode_modeinfo *)blob->data;
    out->owner = file;
    out->x = x;
    out->y = y;
    out->enabled = active;
}

/** @brief Upload, bind and flush a validated framebuffer rectangle in protocol order.
 * @param file Owner. @param i Hardware output. @param fb Retained local FB.
 * @param blob Valid progressive mode. @param x Source left. @param y Source top.
 * @return Zero or errno, publishing software state only after the host fence.
 */
static int program(struct drm_file *file,unsigned i,struct drm_framebuffer *fb,
                     struct drm_property_blob *blob,uint32_t x,uint32_t y)
{
    struct vg_device *vg = to_vg(file->device);
    if (!blob) return -EINVAL;
    const struct drm_mode_modeinfo *mode = blob->data;
    if(!fb || !mode->hdisplay || !mode->vdisplay || x>fb->width || y>fb->height ||
        mode->hdisplay>fb->width-x || mode->vdisplay>fb->height-y ||
        (mode->flags&(DRM_MODE_FLAG_INTERLACE|DRM_MODE_FLAG_DBLSCAN)))return -EINVAL;
    struct virtio_gpu_rect rect={x,y,mode->hdisplay,mode->vdisplay};
    int rc=vg_resource_upload(fb->obj[0],rect);if(rc)return rc;
    rc=vg_scanout(vg, i,drm_bo_virtio(fb->obj[0])->id,rect);if(rc)return rc;
    /* SET_SCANOUT can already expose this backing even if FLUSH later fails. */
    bind_output(&vg->outputs[i], file, fb, blob, x, y, true);
    struct virtio_gpu_resource_flush flush={.hdr.type=VIRTIO_GPU_CMD_RESOURCE_FLUSH,
        .r=rect,.resource_id=drm_bo_virtio(fb->obj[0])->id};
    return vg_command(vg, &flush,sizeof(flush),NULL,0,VIRTIO_GPU_RESP_OK_NODATA);
}

/** @brief Bind the checked primary framebuffer to its matching host scanout. */
static int vg_set_config(struct drm_mode_set *set, struct drm_modeset_acquire_ctx *ctx)
{
    struct vg_device *vg = to_vg(set->crtc->dev);
    unsigned int i = drm_crtc_index(set->crtc);
    if (!set->mode) {
        int ret = vg_output_disable(vg, i);
        if (!ret) vg_output_unbind(vg, i);
        return ret;
    }
    if (set->num_connectors != 1 || drm_connector_index(set->connectors[0]) != i ||
        !vg->display.pmodes[i].enabled)
        return -EINVAL;
    struct drm_mode_modeinfo mode;
    drm_mode_convert_to_umode(&mode, set->mode);
    struct drm_property_blob *blob = drm_property_create_blob(set->crtc->dev, sizeof(mode), &mode);
    if (IS_ERR(blob)) return PTR_ERR(blob);
    int ret = program(ctx->file_priv, i, set->fb, blob, set->x, set->y);
    drm_property_blob_put(blob);
    return ret;
}

static void stamp_flip(struct vg_output *out, struct drm_pending_vblank_event *event)
{
    uint64_t usec = vg_clock_us();
    event->event.vbl.tv_sec = usec / 1000000;
    event->event.vbl.tv_usec = usec % 1000000;
    event->event.vbl.sequence = ++out->sequence;
}

/** @brief Program a single validated scanout and timestamp only after the host fence. */
int vg_program_pipe(struct drm_crtc *crtc, struct drm_atomic_state *state)
{
    struct vg_device *vg = to_vg(crtc->dev);
    struct drm_crtc_state *cs = drm_atomic_get_new_crtc_state(state, crtc);
    struct drm_plane_state *ps = drm_atomic_get_new_plane_state(state, crtc->primary);
    unsigned int i = drm_crtc_index(crtc);
    uint32_t x = ps->src_x >> 16, y = ps->src_y >> 16;
    int ret;
    if (cs->active) {
        ret = program(state->file_priv, i, ps->fb, cs->mode_blob, x, y);
    } else {
        ret = vg_output_disable(vg, i);
        if (!ret && !cs->enable) vg_output_unbind(vg, i);
        if (!ret && cs->enable)
            bind_output(&vg->outputs[i], state->file_priv, ps->fb, cs->mode_blob, x, y, false);
    }
    if (!ret && cs->event) stamp_flip(&vg->outputs[i], cs->event);
    return ret;
}

/** @brief Deliver a flip only when the host fence has completed. */
static int vg_page_flip(struct drm_crtc *crtc, struct drm_framebuffer *fb,
                        struct drm_pending_vblank_event *event, uint32_t flags,
                        struct drm_modeset_acquire_ctx *ctx)
{
    struct vg_device *vg = to_vg(crtc->dev);
    (void)flags;
    unsigned int i = drm_crtc_index(crtc);
    struct vg_output *out = &vg->outputs[i];
    if (!out->enabled || out->owner != ctx->file_priv) return -EINVAL;
    int ret = program(ctx->file_priv, i, fb, out->mode_blob, out->x, out->y);
    if (!ret && event) {
        stamp_flip(out, event);
        drm_send_event(crtc->dev, &event->base);
    }
    return ret;
}

const struct drm_crtc_funcs vg_crtc_funcs = {
    .destroy = drm_crtc_cleanup, .set_config = vg_set_config, .page_flip = vg_page_flip,
};

/** @brief VirtIO scanouts crop on whole pixels and cannot scale the primary plane. */
static int vg_update_plane(struct drm_plane *plane, struct drm_crtc *crtc,
                           struct drm_framebuffer *fb, int x, int y, unsigned w, unsigned h,
                           uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh,
                           struct drm_modeset_acquire_ctx *ctx)
{
    struct vg_device *vg = to_vg(crtc->dev);
    const unsigned i = drm_crtc_index(crtc);
    struct drm_mode_modeinfo mode = vg->outputs[i].mode;
    if (plane != crtc->primary || x || y || ((sx | sy) & 0xffff) ||
        mode.hdisplay != w || mode.vdisplay != h || sw != w << 16 || sh != h << 16)
        return -EINVAL;
    return program(ctx->file_priv, i, fb, vg->outputs[i].mode_blob, sx >> 16, sy >> 16);
}

static int vg_disable_plane(struct drm_plane *plane, struct drm_modeset_acquire_ctx *ctx)
{
    struct vg_device *vg = to_vg(plane->dev);
    (void)ctx;
    unsigned i = drm_plane_index(plane);
    int ret = vg_output_disable(vg, i);
    if (!ret) vg_output_unbind(vg, i);
    return ret;
}

const struct drm_plane_funcs vg_primary_funcs = {
    .destroy = drm_plane_cleanup, .update_plane = vg_update_plane, .disable_plane = vg_disable_plane,
};

/** @brief Apply the standard DPMS property while retaining the selected FB.
 * @param file Master. @param object Connector ID. @param property Property ID.
 * @param value DPMS enum. @return Zero or errno; immutable properties rejected.
 */
static int setproperty(struct drm_file *file,uint32_t object,uint32_t property,uint64_t value)
{
    struct vg_device *vg = to_vg(file->device);
    unsigned i=object-VG_CONNECTOR;if(i>=vg->scanout_count)return -ENOENT;
    if(property!=VG_PROP_DPMS || value>DRM_MODE_DPMS_OFF)return -EINVAL;
    struct vg_output *out=&vg->outputs[i];
    if(value!=DRM_MODE_DPMS_ON)return vg_output_disable(vg, i);
    if(!out->fb)return 0;
    return program(file,i,out->fb,out->mode_blob,out->x,out->y);
}

/** @brief Dispatch remaining damage, cursor and connector property requests.
 * @param task Caller. @param file Authorized OFD. @param command Canonical ioctl.
 * @param data Copied argument. @param created_fb Rollback output.
 * @return Zero, negative errno or prerequisite retry before state changes.
 */
int vg_kms_ioctl(struct task *task,struct drm_file *file,uint32_t command,void *data,uint32_t *created_fb)
{
    (void)created_fb;
    switch(command) {
    case DRM_IOCTL_MODE_DIRTYFB:return vg_dirty_fb(task,file,data);
    case DRM_IOCTL_MODE_CURSOR:case DRM_IOCTL_MODE_CURSOR2:return vg_cursor_ioctl(file,command,data);
    case DRM_IOCTL_MODE_SETPROPERTY: {
        struct drm_mode_connector_set_property *arg=data;return setproperty(file,arg->connector_id,arg->prop_id,arg->value);
    }
    case DRM_IOCTL_MODE_OBJ_SETPROPERTY: {
        struct drm_mode_obj_set_property *arg=data;
        if(arg->obj_type!=DRM_MODE_OBJECT_CONNECTOR)return -EINVAL;
        return setproperty(file,arg->obj_id,arg->prop_id,arg->value);
    }
    default:return -EOPNOTSUPP;
    }
}
