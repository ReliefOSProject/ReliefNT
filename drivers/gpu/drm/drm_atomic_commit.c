/* SPDX-License-Identifier: Apache-2.0 */
#include "drm_internal.h"
#include <drm/drm_atomic_helper.h>
#include <drm/drm_vblank.h>
#include <linux/export.h>
#include <linux/jiffies.h>
#include <linux/slab.h>

/** @brief Release a commit after both the transaction and the event let go. */
void __drm_crtc_commit_free(struct kref *ref)
{
    struct drm_crtc_commit *commit = container_of(ref, struct drm_crtc_commit, ref);
    kfree(commit->event);
    kfree(commit);
}
EXPORT_SYMBOL(__drm_crtc_commit_free);

int drm_crtc_commit_wait(struct drm_crtc_commit *commit)
{
    if (!commit) return 0;
    if ((!completion_done(&commit->hw_done) &&
         !wait_for_completion_timeout(&commit->hw_done, 10 * HZ)) ||
        (!completion_done(&commit->flip_done) &&
         !wait_for_completion_timeout(&commit->flip_done, 10 * HZ)))
        return -ETIMEDOUT;
    return 0;
}
EXPORT_SYMBOL(drm_crtc_commit_wait);

static void release_flip(struct completion *done)
{
    drm_crtc_commit_put(container_of(done, struct drm_crtc_commit, flip_done));
}

/* The event owns a reference as soon as it is wired to flip_done. Restore
 * the caller's event unchanged if a legacy flip fails before acceptance. */
static void detach_flip(struct drm_crtc_state *cs)
{
    struct drm_crtc_commit *commit = cs->commit;
    if (!cs->event || !commit || !commit->abort_completion) return;
    cs->event->base.completion = NULL;
    cs->event->base.completion_release = NULL;
    commit->abort_completion = false;
    drm_crtc_commit_put(commit);
}

void drm_atomic_clear_commit(struct __drm_crtcs_state *slot)
{
    struct drm_crtc_state *cs = slot->new_state;
    struct drm_crtc_commit *commit = slot->commit;
    if (slot->state == cs && cs->event) {
        detach_flip(cs);
        if (!commit || cs->event != commit->event)
            drm_event_cancel_free(slot->ptr->dev, &cs->event->base);
        cs->event = NULL;
    }
    if (commit) drm_crtc_commit_put(commit);
}

static struct drm_crtc_commit *alloc_commit(struct drm_crtc *crtc)
{
    struct drm_crtc_commit *commit = kzalloc(sizeof(*commit), GFP_KERNEL);
    if (!commit) return NULL;
    commit->crtc = crtc;
    kref_init(&commit->ref);
    init_completion(&commit->hw_done);
    init_completion(&commit->flip_done);
    init_completion(&commit->cleanup_done);
    INIT_LIST_HEAD(&commit->commit_entry);
    return commit;
}

static int setup_crtc(struct drm_atomic_state *state, unsigned int i, bool nonblock)
{
    struct __drm_crtcs_state *slot = &state->crtcs[i];
    struct drm_crtc_state *cs = slot->new_state;
    struct drm_crtc *crtc = slot->ptr;
    if (slot->commit) return -EINVAL;
    struct drm_crtc_commit *commit = alloc_commit(crtc);
    if (!commit) return -ENOMEM;
    slot->commit = commit;
    cs->commit = drm_crtc_commit_get(commit);
    struct drm_crtc_commit *prev = slot->old_state->commit;
    if (nonblock && prev && !completion_done(&prev->flip_done)) return -EBUSY;
    if (!cs->active && !slot->old_state->active) {
        if (cs->event) return -EINVAL;
        complete_all(&commit->flip_done);
        return 0;
    }
    if (state->legacy_cursor_update) {
        complete_all(&commit->flip_done);
        return 0;
    }
    if (!cs->event) {
        commit->event = kzalloc(sizeof(*commit->event), GFP_KERNEL);
        if (!commit->event) return -ENOMEM;
        cs->event = commit->event;
    }
    cs->event->base.completion = &commit->flip_done;
    cs->event->base.completion_release = release_flip;
    drm_crtc_commit_get(commit);
    commit->abort_completion = true;
    return 0;
}

/* Unbound objects share a completion so consecutive nonblocking transactions
 * cannot free each other's plane or connector state before hardware is done. */
static int assign_commit(struct drm_atomic_state *state, bool nonblock,
                         struct drm_crtc_commit *old, struct drm_crtc *crtc,
                         struct drm_crtc_commit **next)
{
    if (nonblock && old && !completion_done(&old->flip_done)) return -EBUSY;
    if (!crtc && !state->fake_commit) {
        state->fake_commit = alloc_commit(NULL);
        if (!state->fake_commit) return -ENOMEM;
    }
    struct drm_crtc_commit *commit = crtc ? state->crtcs[drm_crtc_index(crtc)].commit :
                                            state->fake_commit;
    if (!commit) return -EINVAL;
    *next = drm_crtc_commit_get(commit);
    return 0;
}

/** @brief Allocate all completion and event storage before changing hardware. */
int drm_atomic_helper_setup_commit(struct drm_atomic_state *state, bool nonblock)
{
    struct drm_crtc *crtc;
    struct drm_crtc_state *cs;
    unsigned int i;
    for_each_new_crtc_in_state(state, crtc, cs, i) {
        int ret = setup_crtc(state, i, nonblock);
        if (ret) return ret;
    }
    struct drm_connector *conn;
    struct drm_connector_state *old_conn, *new_conn;
    for_each_oldnew_connector_in_state(state, conn, old_conn, new_conn, i) {
        int ret = assign_commit(state, nonblock, old_conn->commit,
                                new_conn->crtc ? new_conn->crtc : old_conn->crtc, &new_conn->commit);
        if (ret) return ret;
    }
    struct drm_plane *plane;
    struct drm_plane_state *old_plane, *new_plane;
    for_each_oldnew_plane_in_state(state, plane, old_plane, new_plane, i) {
        int ret = assign_commit(state, nonblock, old_plane->commit,
                                new_plane->crtc ? new_plane->crtc : old_plane->crtc, &new_plane->commit);
        if (ret) return ret;
    }
    if (state->num_private_objs && !state->fake_commit) {
        bool has_crtc = false;
        for_each_new_crtc_in_state(state, crtc, cs, i) {
            has_crtc = true;
            break;
        }
        if (!has_crtc) {
            state->fake_commit = alloc_commit(NULL);
            if (!state->fake_commit) return -ENOMEM;
        }
    }
    const struct drm_mode_config_helper_funcs *helpers = state->dev->mode_config.helper_private;
    return helpers && helpers->atomic_commit_setup ? helpers->atomic_commit_setup(state) : 0;
}
EXPORT_SYMBOL(drm_atomic_helper_setup_commit);

void drm_atomic_helper_wait_for_dependencies(struct drm_atomic_state *state)
{
    struct drm_crtc *crtc;
    struct drm_crtc_state *old;
    unsigned int i;
    for_each_old_crtc_in_state(state, crtc, old, i)
        drm_crtc_commit_wait(old->commit);
    struct drm_connector *conn;
    struct drm_connector_state *route;
    for_each_old_connector_in_state(state, conn, route, i)
        drm_crtc_commit_wait(route->commit);
    struct drm_plane *plane;
    struct drm_plane_state *ps;
    for_each_old_plane_in_state(state, plane, ps, i)
        drm_crtc_commit_wait(ps->commit);
}
EXPORT_SYMBOL(drm_atomic_helper_wait_for_dependencies);

void drm_atomic_helper_wait_for_flip_done(struct drm_device *dev, struct drm_atomic_state *state)
{
    struct drm_crtc *crtc;
    struct drm_crtc_state *cs;
    unsigned int i;
    (void)dev;
    for_each_new_crtc_in_state(state, crtc, cs, i) {
        struct drm_crtc_commit *commit = state->crtcs[i].commit;
        if (commit && !completion_done(&commit->flip_done))
            wait_for_completion_timeout(&commit->flip_done, 10 * HZ);
    }
}
EXPORT_SYMBOL(drm_atomic_helper_wait_for_flip_done);

void drm_atomic_helper_commit_hw_done(struct drm_atomic_state *state)
{
    struct drm_crtc *crtc;
    struct drm_crtc_state *cs;
    unsigned int i;
    for_each_new_crtc_in_state(state, crtc, cs, i) {
        if (cs->commit) complete_all(&cs->commit->hw_done);
    }
    if (state->fake_commit) {
        complete_all(&state->fake_commit->hw_done);
        complete_all(&state->fake_commit->flip_done);
    }
}
EXPORT_SYMBOL(drm_atomic_helper_commit_hw_done);

void drm_atomic_helper_commit_cleanup_done(struct drm_atomic_state *state)
{
    struct drm_crtc *crtc;
    struct drm_crtc_state *cs;
    unsigned int i;
    for_each_new_crtc_in_state(state, crtc, cs, i) {
        struct drm_crtc_commit *commit = state->crtcs[i].commit;
        if (!commit) continue;
        complete_all(&commit->cleanup_done);
        spin_lock(&crtc->commit_lock);
        list_del_init(&commit->commit_entry);
        spin_unlock(&crtc->commit_lock);
    }
    if (state->fake_commit) {
        complete_all(&state->fake_commit->cleanup_done);
    }
}
EXPORT_SYMBOL(drm_atomic_helper_commit_cleanup_done);

/** @brief Devices without retrace interrupts complete their events after flush. */
void drm_atomic_helper_fake_vblank(struct drm_atomic_state *state)
{
    struct drm_crtc *crtc;
    struct drm_crtc_state *cs;
    unsigned int i;
    for_each_new_crtc_in_state(state, crtc, cs, i) {
        if (!cs->no_vblank || !cs->event) continue;
        unsigned long flags;
        spin_lock_irqsave(&crtc->dev->event_lock, flags);
        drm_crtc_send_vblank_event(crtc, cs->event);
        cs->event = NULL;
        spin_unlock_irqrestore(&crtc->dev->event_lock, flags);
    }
}
EXPORT_SYMBOL(drm_atomic_helper_fake_vblank);

static void flush_planes(struct drm_atomic_state *state, bool rpm)
{
    struct drm_device *dev = state->dev;
    drm_atomic_helper_commit_modeset_disables(dev, state);
    if (rpm) drm_atomic_helper_commit_modeset_enables(dev, state);
    drm_atomic_helper_commit_planes(dev, state, rpm ? DRM_PLANE_COMMIT_ACTIVE_ONLY : 0);
    if (!rpm) drm_atomic_helper_commit_modeset_enables(dev, state);
    drm_atomic_helper_fake_vblank(state);
    drm_atomic_helper_commit_hw_done(state);
    drm_atomic_helper_wait_for_flip_done(dev, state);
    drm_atomic_helper_cleanup_planes(dev, state);
}

void drm_atomic_helper_commit_tail(struct drm_atomic_state *state)
{
    flush_planes(state, false);
}
EXPORT_SYMBOL(drm_atomic_helper_commit_tail);

void drm_atomic_helper_commit_tail_rpm(struct drm_atomic_state *state)
{
    flush_planes(state, true);
}
EXPORT_SYMBOL(drm_atomic_helper_commit_tail_rpm);

/** @brief Blocking callers can abort before swap. Workers wait after publication. */
int drm_atomic_helper_wait_for_fences(struct drm_device *dev, struct drm_atomic_state *state,
                                      bool pre_swap)
{
    (void)dev;
    unsigned int i;
    struct drm_plane *plane;
    struct drm_plane_state *ps;
    for_each_new_plane_in_state(state, plane, ps, i) {
        if (!ps->fence) continue;
        int ret = dma_fence_wait(ps->fence, pre_swap);
        if (ret) return ret;
        dma_fence_put(ps->fence);
        ps->fence = NULL;
    }
    return 0;
}
EXPORT_SYMBOL(drm_atomic_helper_wait_for_fences);

static void commit_tail(struct drm_atomic_state *state)
{
    const struct drm_mode_config_helper_funcs *helpers = state->dev->mode_config.helper_private;
    drm_atomic_helper_wait_for_fences(state->dev, state, false);
    drm_atomic_helper_wait_for_dependencies(state);
    if (helpers && helpers->atomic_commit_tail) helpers->atomic_commit_tail(state);
    else drm_atomic_helper_commit_tail(state);
    drm_atomic_helper_commit_cleanup_done(state);
}

static void publish_commit(struct drm_atomic_state *state)
{
    struct drm_crtc *crtc;
    struct drm_crtc_state *cs;
    unsigned int i;
    for_each_new_crtc_in_state(state, crtc, cs, i) {
        /* The event is now owned by the hardware callback, even if sent inline. */
        cs->commit->event = NULL;
        spin_lock(&crtc->commit_lock);
        list_add(&cs->commit->commit_entry, &crtc->commit_list);
        spin_unlock(&crtc->commit_lock);
    }
}

static void commit_work(struct work_struct *work)
{
    struct drm_atomic_state *state = container_of(work, struct drm_atomic_state, commit_work);
    commit_tail(state);
    drm_atomic_state_put(state);
}

/** @brief Publish software state synchronously and queue only the hardware tail. */
int drm_atomic_helper_commit(struct drm_device *dev, struct drm_atomic_state *state, bool nonblock)
{
    int ret = drm_atomic_helper_setup_commit(state, nonblock);
    if (ret) return ret;
    ret = drm_atomic_helper_prepare_planes(dev, state);
    if (ret) return ret;
    if (!nonblock) ret = drm_atomic_helper_wait_for_fences(dev, state, true);
    if (!ret) ret = drm_atomic_helper_swap_state(state, true);
    if (ret) {
        drm_atomic_helper_unprepare_planes(dev, state);
        return ret;
    }
    if (nonblock) {
        INIT_WORK(&state->commit_work, commit_work);
        drm_atomic_state_get(state);
        if (!schedule_work(&state->commit_work))
            commit_work(&state->commit_work);
    } else {
        commit_tail(state);
    }
    return 0;
}
EXPORT_SYMBOL(drm_atomic_helper_commit);

/* Closing an open file must not free its event queue while a commit tail is
 * using it. Keep the commit alive independently of later object exchanges. */
void drm_atomic_wait_for_commits(struct drm_device *dev)
{
    if (!dev->mode_config.crtc_list.next) return;
    struct drm_crtc *crtc;
    drm_for_each_crtc(crtc, dev) {
        spin_lock(&crtc->commit_lock);
        struct drm_crtc_commit *commit = list_first_entry_or_null(&crtc->commit_list,
                                              struct drm_crtc_commit, commit_entry);
        if (commit) drm_crtc_commit_get(commit);
        spin_unlock(&crtc->commit_lock);
        if (!commit) continue;
        if (!completion_done(&commit->cleanup_done))
            wait_for_completion(&commit->cleanup_done);
        drm_crtc_commit_put(commit);
    }
}

/** @brief Turn a legacy flip into a nonblocking primary plane transaction. */
int drm_atomic_helper_page_flip(struct drm_crtc *crtc, struct drm_framebuffer *fb,
                                struct drm_pending_vblank_event *event, u32 flags,
                                struct drm_modeset_acquire_ctx *ctx)
{
    struct drm_atomic_state *state = drm_atomic_state_alloc(crtc->dev);
    if (!state) return -ENOMEM;
    state->acquire_ctx = ctx;
    state->allow_modeset = false;
    (void)flags;
    struct drm_crtc_state *cs = drm_atomic_get_crtc_state(state, crtc);
    int ret;
    if (IS_ERR(cs)) {
        ret = PTR_ERR(cs);
        goto out;
    }
    if (!cs->active) {
        ret = -EINVAL;
        goto out;
    }
    struct drm_plane_state *ps = drm_atomic_get_plane_state(state, crtc->primary);
    if (IS_ERR(ps)) {
        ret = PTR_ERR(ps);
        goto out;
    }
    drm_atomic_set_fb_for_plane(ps, fb);
    drm_property_replace_blob(&ps->fb_damage_clips, NULL);
    cs->event = event;
    ret = drm_atomic_nonblocking_commit(state);
    if (ret) {
        detach_flip(cs);
        if (event) cs->event = NULL;
    }
out:
    drm_atomic_state_put(state);
    return ret;
}
EXPORT_SYMBOL(drm_atomic_helper_page_flip);

/** @brief Mirror committed routing and coordinates for legacy mode ioctls. */
void drm_atomic_helper_update_legacy_modeset_state(struct drm_device *dev,
                                                   struct drm_atomic_state *state)
{
    (void)dev;
    struct drm_connector *connector;
    struct drm_connector_state *route;
    struct drm_crtc *crtc;
    struct drm_crtc_state *cs;
    struct drm_plane *plane;
    struct drm_plane_state *ps;
    unsigned int i;
    for_each_old_connector_in_state(state, connector, route, i)
        if (route->best_encoder) route->best_encoder->crtc = NULL;
    for_each_new_connector_in_state(state, connector, route, i) {
        connector->encoder = route->best_encoder;
        if (route->best_encoder) route->best_encoder->crtc = route->crtc;
        connector->dpms = route->crtc && route->crtc->state->active ?
                          DRM_MODE_DPMS_ON : DRM_MODE_DPMS_OFF;
    }
    for_each_new_plane_in_state(state, plane, ps, i) {
        plane->crtc = ps->crtc;
        plane->fb = ps->fb;
    }
    for_each_new_crtc_in_state(state, crtc, cs, i) {
        crtc->enabled = cs->enable;
        crtc->mode = cs->mode;
        ps = crtc->primary ? crtc->primary->state : NULL;
        crtc->x = ps && ps->crtc == crtc ? ps->src_x >> 16 : 0;
        crtc->y = ps && ps->crtc == crtc ? ps->src_y >> 16 : 0;
    }
}
EXPORT_SYMBOL(drm_atomic_helper_update_legacy_modeset_state);

static int wait_hw_done(struct drm_crtc_commit *commit)
{
    if (!commit || completion_done(&commit->hw_done)) return 0;
    return wait_for_completion_timeout(&commit->hw_done, 10 * HZ) ? 0 : -ETIMEDOUT;
}

/** @brief Publish a checked configuration, transferring the previous live
 * states to the transaction until hardware cleanup releases them. */
int drm_atomic_helper_swap_state(struct drm_atomic_state *state, bool stall)
{
    struct drm_crtc *crtc;
    struct drm_crtc_state *cs;
    struct drm_connector *conn;
    struct drm_connector_state *route;
    struct drm_plane *plane;
    struct drm_plane_state *ps;
    unsigned int i;
    if (stall) {
        for_each_old_crtc_in_state(state, crtc, cs, i)
            if (wait_hw_done(cs->commit)) return -ETIMEDOUT;
        for_each_old_connector_in_state(state, conn, route, i)
            if (wait_hw_done(route->commit)) return -ETIMEDOUT;
        for_each_old_plane_in_state(state, plane, ps, i)
            if (wait_hw_done(ps->commit)) return -ETIMEDOUT;
    }
    for_each_new_connector_in_state(state, conn, route, i) {
        struct drm_connector_state *old = conn->state;
        state->connectors[i].state = old;
        old->state = state;
        route->state = NULL;
        conn->state = route;
    }
    for_each_new_crtc_in_state(state, crtc, cs, i) {
        state->crtcs[i].state = crtc->state;
        crtc->state->state = state;
        cs->state = NULL;
        crtc->state = cs;
    }
    for_each_new_plane_in_state(state, plane, ps, i) {
        struct drm_plane_state *old = plane->state;
        state->planes[i].state = old;
        old->state = state;
        ps->state = NULL;
        plane->state = ps;
    }
    for (int n = 0; n < state->num_private_objs; n++) {
        struct __drm_private_objs_state *slot = &state->private_objs[n];
        slot->state = slot->old_state;
        slot->old_state->state = state;
        slot->new_state->state = NULL;
        slot->ptr->state = slot->new_state;
    }
    publish_commit(state);
    drm_atomic_helper_update_legacy_modeset_state(state->dev, state);
    return 0;
}
EXPORT_SYMBOL(drm_atomic_helper_swap_state);
