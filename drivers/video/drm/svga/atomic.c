/* SPDX-License-Identifier: Apache-2.0 */
#include "kms.h"
#include "render.h"
#include <drm/drm_atomic_helper.h>
#include <reliefnt/console.h>
#include <linux/workqueue.h>

#include <reliefnt/heap.h>

struct svga_atomic_state {
    struct drm_atomic_state base;
    struct svga_scanout state[SVGA_MAX_OUTPUTS];
    unsigned int scanouts, cursors, events;
};

struct drm_atomic_state *svga_atomic_state_alloc(struct drm_device *dev)
{
    struct svga_atomic_state *state = kernel_malloc(sizeof(*state));
    if (!state)
        return NULL;
    if (drm_atomic_state_init(dev, &state->base)) {
        kernel_free(state);
        return NULL;
    }
    return &state->base;
}

void svga_atomic_state_free(struct drm_atomic_state *base)
{
    drm_atomic_state_default_release(base);
    kernel_free((struct svga_atomic_state *)base);
}

/* The device has one outstanding asynchronous modeset. Its state retains all
 * framebuffer and blob references. Normal KMS operations drain it before changing
 * their state; final close and VT handoff cancel it while the OFD is still live. */
static struct {
    struct drm_file *file;
    struct svga_scanout state[SVGA_MAX_OUTPUTS];
    struct drm_pending_vblank_event *events[SVGA_MAX_OUTPUTS];
    unsigned scanouts, cursors;
} queued;
static struct work_struct commit_work;
static bool commit_ready;

static void release_commit(bool ran, bool failed)
{
    for (unsigned i = 0; i < svga_num_outputs; ++i) {
        if ((queued.scanouts | queued.cursors) & (1u << i)) {
            svga_scanout_put(&queued.state[i]);
        }
        if (ran)
            svga_vblank_arm_flip(queued.events[i], failed);
        else
            svga_vblank_cancel(queued.events[i]);
    }
    queued.scanouts = queued.cursors = 0;
}

void svga_atomic_drain(void)
{
    if (!queued.file)
        return;
    /* Clear admission before any fault path calls the VT release hook. */
    queued.file = NULL;
    int ret = svga_kms_commit(queued.state, queued.scanouts, queued.cursors);
    if (ret)
        console_warn("[svga] asynchronous display commit failed: %d", ret);
    /* An accepted nonblocking commit has no ioctl error return here, and the
     * DRM flip event carries no status. After rollback or display release,
     * complete the waiter without simulating a retrace of the failed frame. */
    release_commit(true, ret != 0);
}

static void execute_commit(struct work_struct *work)
{
    (void)work;
    svga_atomic_drain();
}

int svga_atomic_init(void)
{
    INIT_WORK(&commit_work, execute_commit);
    commit_ready = true;
    return 0;
}

void svga_atomic_cancel(struct drm_file *file)
{
    if (queued.file && (!file || file == queued.file)) {
        queued.file = NULL;
        release_commit(false, false);
    }
}

void svga_atomic_fini(void)
{
    if (commit_ready) {
        commit_ready = false;
        cancel_work_sync(&commit_work);
    }
    svga_atomic_cancel(NULL);
}

int svga_queue_commit(struct drm_file *file, const struct svga_scanout *state,
                      unsigned scanouts, unsigned cursors,
                      struct drm_pending_vblank_event *const *events)
{
    if (queued.file)
        return -EBUSY;
    if (svga.fifo.fault || !commit_ready)
        return -EIO;
    /* Work runs under the same execution owner as ioctl. A previous queued
     * work generation may still be ready after an inline drain. */
    if (!schedule_work(&commit_work) && !work_pending(&commit_work))
        return -EIO;
    queued.file = file;
    queued.scanouts = scanouts;
    queued.cursors = cursors;
    __builtin_memcpy(queued.state, state, sizeof(queued.state));
    __builtin_memcpy(queued.events, events, sizeof(queued.events));
    for (unsigned i = 0; i < svga_num_outputs; ++i)
        if ((scanouts | cursors) & (1u << i)) {
            svga_scanout_get(&queued.state[i]);
        }
    return 0;
}

static bool needs_modeset(const struct svga_scanout *old, const struct svga_scanout *state)
{
    return old->active != state->active || old->connector_routed != state->connector_routed ||
        old->root_x != state->root_x || old->root_y != state->root_y ||
        __builtin_memcmp(&old->mode, &state->mode, sizeof(old->mode));
}

int svga_atomic_prepare(struct drm_device *dev, struct drm_atomic_state *base)
{
    (void)dev;
    /* Snapshot after a blocking drain. A test-only request must never
     * execute a previous queued commit as a side effect of validation. */
    if (queued.file && (base->flags & (DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_ATOMIC_TEST_ONLY)))
        return -EBUSY;
    svga_atomic_drain();
    return 0;
}

int svga_atomic_check(struct drm_device *dev, struct drm_atomic_state *base)
{
    int ret = drm_atomic_helper_check_planes(dev, base);
    if (ret) return ret;
    struct svga_atomic_state *transaction = (struct svga_atomic_state *)base;
    struct drm_file *file = base->file_priv;
    struct svga_scanout *state = transaction->state;
    __builtin_memcpy(state, svga_scanouts, sizeof(transaction->state));
    unsigned scanouts = base->explicit_crtcs, cursors = 0, events = 0, event_crtcs = 0;
    unsigned index;
    struct drm_crtc *crtc;
    struct drm_crtc_state *cs;
    for_each_new_crtc_in_state(base, crtc, cs, index) {
        if (index >= svga_num_outputs) return -EINVAL;
        event_crtcs |= drm_crtc_mask(crtc);
        if (!(scanouts & drm_crtc_mask(crtc)) && !cs->mode_changed && !cs->active_changed)
            continue;
        scanouts |= drm_crtc_mask(crtc);
        state[index].active = cs->active;
        state[index].mode_blob = cs->mode_blob;
        if (cs->mode_blob)
            drm_mode_convert_to_umode(&state[index].mode, &cs->mode);
        else
            state[index].mode = (struct drm_mode_modeinfo){0};
    }
    struct drm_connector *conn;
    struct drm_connector_state *route;
    for_each_new_connector_in_state(base, conn, route, index) {
        if (index >= svga_num_outputs ||
            (route->crtc && route->crtc != &dev->mode_config.outputs[index].crtc))
            return -EINVAL;
        state[index].connector_routed = route->crtc != NULL;
        scanouts |= 1u << drm_connector_index(conn);
    }
    struct drm_plane *plane;
    struct drm_plane_state *ps;
    unsigned damage = 0;
    for_each_new_plane_in_state(base, plane, ps, index) {
        if (!plane->possible_crtcs) return -EINVAL;
        unsigned unit = __builtin_ctz(plane->possible_crtcs);
        if (unit >= svga_num_outputs) return -EINVAL;
        uint32_t bit = 1u << unit;
        if ((ps->src_x | ps->src_y) & 0xffff) return -EINVAL;
        struct svga_scanout *s = &state[unit];
        if (plane->type == DRM_PLANE_TYPE_CURSOR) {
            if (!svga_cursor_plane_available(file)) return -ENOENT;
            if ((ps->src_w | ps->src_h) & 0xffff) return -EINVAL;
            s->cursor = (struct svga_cursor_plane){
                .routed = ps->crtc != NULL, .fb = (struct svga_fb *)ps->fb,
                .src_x = ps->src_x, .src_y = ps->src_y, .src_w = ps->src_w, .src_h = ps->src_h,
                .x = ps->crtc_x, .y = ps->crtc_y, .width = ps->crtc_w, .height = ps->crtc_h,
                .hot_x = ps->hotspot_x, .hot_y = ps->hotspot_y, .refresh = ps->fb_changed,
            };
            cursors |= bit;
        } else {
            s->plane_routed = ps->crtc != NULL;
            s->fb = (struct svga_fb *)ps->fb;
            s->x = ps->src_x >> 16;
            s->y = ps->src_y >> 16;
            s->src_w = ps->src_w;
            s->src_h = ps->src_h;
            s->dst_x = ps->crtc_x;
            s->dst_y = ps->crtc_y;
            s->dst_w = ps->crtc_w;
            s->dst_h = ps->crtc_h;
            s->damage_blob = ps->fb_damage_clips;
            if (s->damage_blob) damage |= bit;
            scanouts |= bit;
        }
    }
    for (unsigned i = 0; i < svga_num_outputs; ++i) {
        unsigned bit = 1u << i;
        if (!((scanouts | cursors) & bit))
            continue;
        struct svga_scanout *s = &state[i];
        const struct svga_scanout *old = &svga_scanouts[i];
        if (s->owner && s->owner != file) return -EACCES;
        if (scanouts & bit) {
            if (!(damage & bit)) s->damage_blob = NULL;
            s->owner = s->mode_blob ? file : NULL;
            s->root_x = s->mode_blob ? svga_layout[i].x : 0;
            s->root_y = s->mode_blob ? svga_layout[i].y : 0;
            if (needs_modeset(old, s)) {
                if (!base->allow_modeset)
                    return -EINVAL;
                s->damage_blob = NULL;
            }
        }
        if (!(base->flags & DRM_MODE_PAGE_FLIP_EVENT))
            continue;
        if (event_crtcs & bit) {
            if (!old->active && !s->active)
                return -EINVAL;
            events |= bit;
        }
    }
    if ((base->flags & DRM_MODE_PAGE_FLIP_EVENT) && !events)
        return -EINVAL;
    transaction->scanouts = scanouts;
    transaction->cursors = cursors;
    transaction->events = events;
    return svga_kms_check(state);
}

int svga_atomic_commit(struct drm_device *dev, struct drm_atomic_state *base, bool nonblock)
{
    struct svga_atomic_state *transaction = (struct svga_atomic_state *)base;
    struct drm_file *file = base->file_priv;
    struct svga_scanout *state = transaction->state;
    unsigned int scanouts = transaction->scanouts, cursors = transaction->cursors;
    unsigned int events = transaction->events;
    int ret = 0;
    struct drm_pending_vblank_event *pending[SVGA_MAX_OUTPUTS] = {0};
    for (unsigned i = 0; i < dev->mode_config.num_crtc; ++i) {
        if (!(events & (1u << i)))
            continue;
        ret = svga_vblank_reserve(file, i, DRM_EVENT_FLIP_COMPLETE, base->user_data, &pending[i]);
        if (ret)
            break;
    }
    if (!ret && nonblock) {
        ret = svga_queue_commit(file, state, scanouts, cursors, pending);
        if (!ret)
            return 0;
    } else if (!ret) {
        ret = svga_kms_commit(state, scanouts, cursors);
    }
    for (unsigned i = 0; i < dev->mode_config.num_crtc; ++i) {
        if (ret)
            svga_vblank_cancel(pending[i]);
        else
            svga_vblank_arm_flip(pending[i], false);
    }
    return ret;
}
