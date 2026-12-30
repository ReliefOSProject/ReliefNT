/* SPDX-License-Identifier: Apache-2.0 */
#include "kms.h"
#include <drm/drm_atomic_helper.h>
#include <reliefnt/console.h>

/** @brief Submit a cursor-only packet on its independent fast virtqueue.
 * @param command Kernel cursor packet. @return Zero or errno; fenced population
 * must precede UPDATE_CURSOR, as required by VirtIO 1.3 section 5.7.6.5.
 */
static int cursor_send(struct vg_device *vg, struct virtio_gpu_update_cursor *command)
{
    struct vg_request *request=vg_request_create(vg, command,sizeof(*command),0,0,true);
    if(!request)return -ENOMEM;
    int rc=vg_request_submit(request);if(!rc)rc=vg_request_wait(request);
    vg_request_free(request);return rc;
}

/** @brief Remove a hardware cursor before its last backing reference is dropped.
 * @param output Scanout index. @return Zero or fenced queue errno; task context.
 */
int vg_cursor_disable(struct vg_device *vg, unsigned output)
{
    struct virtio_gpu_update_cursor packet={.hdr.type=VIRTIO_GPU_CMD_UPDATE_CURSOR,
        .pos.scanout_id=output};
    return cursor_send(vg, &packet);
}

static int virtio_gpu_cursor_check(struct drm_plane *plane, struct drm_atomic_state *state)
{
    struct drm_plane_state *ps = drm_atomic_get_new_plane_state(state, plane);
    if (!ps->crtc) return 0;
    const struct vg_resource *res = ps->fb ? virtio_gpu_resource(ps->fb->obj[0]) : NULL;
    if (!res || res->width != 64 || res->height != 64 ||
        ps->src_x || ps->src_y || ps->src_w != (64u << 16) || ps->src_h != (64u << 16) ||
        (u32)ps->hotspot_x >= 64 || (u32)ps->hotspot_y >= 64)
        return -EINVAL;
    struct drm_crtc_state *cs = drm_atomic_get_new_crtc_state(state, ps->crtc);
    return drm_atomic_helper_check_plane_state(ps, cs, DRM_PLANE_NO_SCALING,
                                                DRM_PLANE_NO_SCALING, true, true);
}

/* Only image and hotspot changes need UPDATE_CURSOR. Keep the last image
 * pinned until the host has consumed a replacement or a disable command. */
static void virtio_gpu_cursor_update(struct drm_plane *plane, struct drm_atomic_state *state)
{
    struct drm_plane_state *ps = drm_atomic_get_new_plane_state(state, plane);
    struct drm_plane_state *old = drm_atomic_get_old_plane_state(state, plane);
    struct drm_crtc *crtc = ps->crtc ? ps->crtc : old->crtc;
    if (!crtc) return;
    struct vg_device *vg = to_vg(plane->dev);
    unsigned int i = drm_crtc_index(crtc);
    struct virtio_gpu_output *out = &vg->outputs[i];
    bool visible = ps->visible && ps->fb && ps->crtc &&
                   drm_atomic_get_new_crtc_state(state, crtc)->active;
    struct drm_gem_object *bo = visible ? ps->fb->obj[0] : NULL;
    if (!bo && !out->cursor) return;

    struct virtio_gpu_update_cursor cmd = {
        .hdr.type = VIRTIO_GPU_CMD_MOVE_CURSOR,
        .pos = { .scanout_id = i, .x = ps->crtc_x, .y = ps->crtc_y },
    };
    int ret = 0;
    if (bo != out->cursor || old->fb != ps->fb ||
        out->hot_x != (u32)ps->hotspot_x || out->hot_y != (u32)ps->hotspot_y) {
        cmd.hdr.type = VIRTIO_GPU_CMD_UPDATE_CURSOR;
        if (bo) {
            ret = vg_resource_upload(bo, (struct virtio_gpu_rect){0, 0, 64, 64});
            cmd.resource_id = virtio_gpu_resource(bo)->id;
            cmd.hot_x = ps->hotspot_x;
            cmd.hot_y = ps->hotspot_y;
        }
    }
    if (!ret) ret = cursor_send(vg, &cmd);
    if (ret) {
        console_warn("[virtio-gpu] cursor update failed (%d)\n", ret);
        return;
    }
    if (cmd.hdr.type == VIRTIO_GPU_CMD_UPDATE_CURSOR) {
        if (bo) drm_gem_object_get(bo);
        drm_gem_object_put(out->cursor);
        out->cursor = bo;
        out->hot_x = cmd.hot_x;
        out->hot_y = cmd.hot_y;
    }
}

const struct drm_plane_helper_funcs virtio_gpu_cursor_helper_funcs = {
    .atomic_check = virtio_gpu_cursor_check,
    .atomic_update = virtio_gpu_cursor_update,
    .atomic_disable = virtio_gpu_cursor_update,
};
