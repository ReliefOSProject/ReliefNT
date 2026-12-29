/* SPDX-License-Identifier: Apache-2.0 */
#include "drm_internal.h"
#include <drm/drm_atomic_helper.h>
#include <reliefnt/deferred.h>

/* Fixed-pipe hardware can latch one output per command. Reject multi-output
 * changes during validation, before reserving events or touching hardware. */
static struct drm_crtc_state *single_crtc(struct drm_atomic_state *state)
{
    struct drm_crtc *crtc;
    struct drm_crtc_state *cs, *result = NULL;
    unsigned int i;
    for_each_new_crtc_in_state(state, crtc, cs, i) {
        if (result) return NULL;
        result = cs;
    }
    return result;
}

/** @brief Bind the whole pipe to the transaction even for an FB-only flip. */
int drm_kms_check_single(struct drm_device *dev, struct drm_atomic_state *state)
{
    struct drm_crtc_state *cs = single_crtc(state);
    if (!cs || !state->file_priv) return -EINVAL;
    struct drm_kms_output *out = &dev->mode_config.outputs[drm_crtc_index(cs->crtc)];
    struct drm_connector_state *route = drm_atomic_get_connector_state(state, &out->connector);
    if (IS_ERR(route)) return PTR_ERR(route);
    struct drm_plane_state *ps = drm_atomic_get_plane_state(state, &out->primary);
    if (IS_ERR(ps)) return PTR_ERR(ps);
    if (route->crtc != (cs->enable ? cs->crtc : NULL) || (ps->crtc && ps->crtc != cs->crtc) ||
        (ps->fb && !cs->enable) || (cs->active && !ps->fb) || !out->program)
        return -EINVAL;
    if ((state->flags & DRM_MODE_PAGE_FLIP_EVENT) && !cs->active &&
        !drm_atomic_get_old_crtc_state(state, cs->crtc)->active) return -EINVAL;
    if (ps->fb && ((ps->src_x | ps->src_y) & 0xffff)) return -EINVAL;
    int ret = drm_atomic_helper_check_plane_state(ps, cs, DRM_PLANE_NO_SCALING,
                                                   DRM_PLANE_NO_SCALING, false, false);
    if (ret) return ret;
    if (ps->fb && (!ps->visible || ps->crtc_x || ps->crtc_y ||
                   ps->crtc_w != cs->mode.hdisplay || ps->crtc_h != cs->mode.vdisplay))
        return -EINVAL;
    ret = drm_atomic_helper_check(dev, state);
    if (ret) return ret;
    return single_crtc(state) == cs ? 0 : -EINVAL;
}

/** @brief Complete or cancel every reservation before releasing a queued state. */
static int finish_commit(struct drm_atomic_state *state, bool cancel, bool deferred)
{
    struct drm_crtc_state *cs = single_crtc(state);
    struct drm_device *dev = state->dev;
    struct drm_kms_output *out = &dev->mode_config.outputs[drm_crtc_index(cs->crtc)];
    int ret = cancel ? -ECANCELED : out->program(cs->crtc, state);
    if (ret) drm_atomic_helper_unprepare_planes(dev, state);
    else drm_atomic_helper_cleanup_planes(dev, state);
    if (cs->event) {
        if (ret) {
            drm_event_cancel_free(dev, &cs->event->base);
            if (deferred && !cancel) {
                state->file_priv->event_error = ret;
                (void)kernel_wait_queue_wake_all(&state->file_priv->event_wait);
            }
        } else {
            drm_send_event(dev, &cs->event->base);
        }
        cs->event = NULL;
    }
    return ret;
}

/** @brief Reserve all resources before making a nonblocking commit visible. */
int drm_kms_commit_single(struct drm_device *dev, struct drm_atomic_state *state, bool nonblock)
{
    if (dev->mode_config.pending) return -EBUSY;
    struct drm_crtc_state *cs = single_crtc(state);
    if (!cs) return -EINVAL;
    int ret = drm_atomic_helper_prepare_planes(dev, state);
    if (ret) return ret;
    if (state->flags & DRM_MODE_PAGE_FLIP_EVENT) {
        struct drm_pending_vblank_event *event =
            drm_kms_reserve_flip(state->file_priv, cs->crtc, state->user_data);
        if (IS_ERR(event)) {
            drm_atomic_helper_unprepare_planes(dev, state);
            return PTR_ERR(event);
        }
        cs->event = event;
    }
    if (!nonblock) return finish_commit(state, false, false);
    dev->mode_config.pending = drm_atomic_state_get(state);
    kernel_deferred_schedule(DEFERRED_GRAPHICS);
    return 0;
}

bool drm_kms_drain_commit(struct drm_device *dev)
{
    struct drm_atomic_state *state = dev->mode_config.pending;
    if (!state) return false;
    dev->mode_config.pending = NULL;
    (void)finish_commit(state, false, true);
    drm_atomic_state_put(state);
    return true;
}

void drm_kms_cancel_commit(struct drm_device *dev, struct drm_file *file)
{
    struct drm_atomic_state *state = dev->mode_config.pending;
    if (!state || (file && state->file_priv != file)) return;
    dev->mode_config.pending = NULL;
    (void)finish_commit(state, true, true);
    drm_atomic_state_put(state);
}

/** @brief Borrow driver-owned framebuffer and mode references until the next readout. */
void drm_kms_readout_single(struct drm_kms_output *out, struct drm_property_blob *mode,
                            bool active, struct drm_framebuffer *fb, uint32_t x, uint32_t y)
{
    struct drm_crtc *crtc = &out->crtc;
    out->crtc_state = (struct drm_crtc_state){
        .crtc = crtc, .mode_blob = mode, .enable = !!mode, .active = active,
        .mode = crtc->mode, .adjusted_mode = crtc->mode,
        .plane_mask = fb ? drm_plane_mask(&out->primary) : 0,
        .connector_mask = mode ? drm_connector_mask(&out->connector) : 0,
        .encoder_mask = mode ? drm_encoder_mask(&out->encoder) : 0,
    };
    out->connector_state = (struct drm_connector_state){
        .connector = &out->connector, .crtc = mode ? crtc : NULL,
        .best_encoder = mode ? &out->encoder : NULL,
    };
    out->primary_state = (struct drm_plane_state){
        .plane = &out->primary, .crtc = fb ? crtc : NULL, .fb = fb,
        .src_x = x << 16, .src_y = y << 16, .rotation = DRM_MODE_ROTATE_0,
        .src_w = fb ? (uint32_t)crtc->mode.hdisplay << 16 : 0,
        .src_h = fb ? (uint32_t)crtc->mode.vdisplay << 16 : 0,
        .crtc_w = fb ? crtc->mode.hdisplay : 0, .crtc_h = fb ? crtc->mode.vdisplay : 0,
    };
    crtc->state = &out->crtc_state;
    out->connector.state = &out->connector_state;
    out->primary.state = &out->primary_state;
}
