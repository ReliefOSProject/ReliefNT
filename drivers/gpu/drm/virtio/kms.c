/* SPDX-License-Identifier: Apache-2.0 */
#include "kms.h"
#include <drm/drm_atomic_helper.h>
#include <reliefnt/console.h>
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
    struct virtio_gpu_output *out=&vg->outputs[i];
    int rc=0;
    if(vg->fault && vg->vqs_ready && vg_device_fault(vg, -EIO))return -EIO;
    if(out->cursor && vg->vqs_ready)rc=vg_cursor_disable(vg, i);
    if(!rc && out->enabled && vg->vqs_ready)rc=vg_scanout(vg, i,0,(struct virtio_gpu_rect){0});
    if(rc && vg->vqs_ready && vg_device_fault(vg, rc))return rc;
    out->enabled=false;
    if(out->cursor){drm_gem_object_put(out->cursor);out->cursor=NULL;}
    return 0;
}

void vg_output_unbind(struct vg_device *vg, unsigned index)
{
    struct virtio_gpu_output *out = &vg->outputs[index];
    struct drm_framebuffer *fb = out->fb;
    out->fb = NULL;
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

/** @brief Retain the selected mode independently of DPMS and file blob handles. */
static void bind_output(struct virtio_gpu_output *out,
                        struct drm_framebuffer *fb, const struct drm_display_mode *mode,
                        uint32_t x, uint32_t y, bool active)
{
    if (fb) drm_framebuffer_get(fb);
    if (out->fb) drm_framebuffer_put(out->fb);
    out->fb = fb;
    out->mode = *mode;
    out->x = x;
    out->y = y;
    out->enabled = active;
}

/** @brief Upload, bind and flush a validated framebuffer rectangle in protocol order.
 * @param vg GPU. @param i Hardware output. @param fb Retained local FB.
 * @param mode Valid progressive mode. @param x Source left. @param y Source top.
 * @return Zero or errno, publishing software state only after the host fence.
 */
static int program(struct vg_device *vg,unsigned i,struct drm_framebuffer *fb,
                     const struct drm_display_mode *mode,uint32_t x,uint32_t y)
{
    if(!fb || !mode->hdisplay || !mode->vdisplay || x>fb->width || y>fb->height ||
        mode->hdisplay>fb->width-x || mode->vdisplay>fb->height-y ||
        (mode->flags&(DRM_MODE_FLAG_INTERLACE|DRM_MODE_FLAG_DBLSCAN)))return -EINVAL;
    struct virtio_gpu_rect rect={x,y,mode->hdisplay,mode->vdisplay};
    int rc=vg_resource_upload(fb->obj[0],rect);if(rc)return rc;
    rc=vg_scanout(vg, i,virtio_gpu_resource(fb->obj[0])->id,rect);if(rc)return rc;
    /* SET_SCANOUT can already expose this backing even if FLUSH later fails. */
    bind_output(&vg->outputs[i], fb, mode, x, y, true);
    struct virtio_gpu_resource_flush flush={.hdr.type=VIRTIO_GPU_CMD_RESOURCE_FLUSH,
        .r=rect,.resource_id=virtio_gpu_resource(fb->obj[0])->id};
    return vg_command(vg, &flush,sizeof(flush),NULL,0,VIRTIO_GPU_RESP_OK_NODATA);
}

static void stamp_flip(struct virtio_gpu_output *out, struct drm_pending_vblank_event *event)
{
    uint64_t usec = vg_clock_us();
    event->event.vbl.tv_sec = usec / 1000000;
    event->event.vbl.tv_usec = usec % 1000000;
    event->event.vbl.sequence = ++out->sequence;
}

/** @brief Program a single validated scanout and timestamp only after the host fence. */
void virtio_gpu_crtc_atomic_flush(struct drm_crtc *crtc, struct drm_atomic_state *state)
{
    struct vg_device *vg = to_vg(crtc->dev);
    struct drm_crtc_state *cs = drm_atomic_get_new_crtc_state(state, crtc);
    struct drm_plane_state *ps = drm_atomic_get_new_plane_state(state, crtc->primary);
    unsigned int i = drm_crtc_index(crtc);
    bool update = ps || drm_atomic_crtc_needs_modeset(cs);
    if (!ps) ps = crtc->primary->state;
    uint32_t x = ps->src_x >> 16, y = ps->src_y >> 16;
    int ret = 0;
    if (cs->active) {
        if (update) ret = program(vg, i, ps->fb, &cs->mode, x, y);
    } else {
        ret = vg_output_disable(vg, i);
        if (!ret && !cs->enable) vg_output_unbind(vg, i);
        if (!ret && cs->enable)
            bind_output(&vg->outputs[i], ps->fb, &cs->mode, x, y, false);
    }
    if (ret) console_warn("[virtio-gpu] display command failed (%d)\n", ret);
    if (cs->event) {
        stamp_flip(&vg->outputs[i], cs->event);
        drm_send_event(crtc->dev, &cs->event->base);
        cs->event = NULL;
    }
}

const struct drm_crtc_funcs vg_crtc_funcs = {
    .reset = drm_atomic_helper_crtc_reset,
    .atomic_duplicate_state = drm_atomic_helper_crtc_duplicate_state,
    .atomic_destroy_state = drm_atomic_helper_crtc_destroy_state,
    .destroy = drm_crtc_cleanup, .set_config = drm_atomic_helper_set_config, .page_flip = drm_atomic_helper_page_flip,
};

const struct drm_plane_funcs vg_primary_funcs = {
    .reset = drm_atomic_helper_plane_reset,
    .atomic_duplicate_state = drm_atomic_helper_plane_duplicate_state,
    .atomic_destroy_state = drm_atomic_helper_plane_destroy_state,
    .destroy = drm_plane_cleanup, .update_plane = drm_atomic_helper_update_plane, .disable_plane = drm_atomic_helper_disable_plane,
};
