/* SPDX-License-Identifier: Apache-2.0 */
#include <drm/drm_atomic_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_managed.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_simple_kms_helper.h>
#include <linux/err.h>
#include <linux/export.h>

static const struct drm_encoder_funcs simple_encoder_funcs = {
    .destroy = drm_encoder_cleanup,
};

int drm_simple_encoder_init(struct drm_device *dev, struct drm_encoder *encoder, int type)
{
    return drm_encoder_init(dev, encoder, &simple_encoder_funcs, type, NULL);
}
EXPORT_SYMBOL(drm_simple_encoder_init);

static void simple_encoder_release(struct drm_device *dev, void *data)
{
    (void)dev;
    drm_encoder_cleanup(data);
}

void *__drmm_simple_encoder_alloc(struct drm_device *dev, size_t size, size_t offset, int type)
{
    if (offset > size || size - offset < sizeof(struct drm_encoder)) return ERR_PTR(-EINVAL);
    u8 *object = drmm_kzalloc(dev, size, GFP_KERNEL);
    if (!object) return ERR_PTR(-ENOMEM);
    struct drm_encoder *encoder = (struct drm_encoder *)(object + offset);
    int ret = drm_simple_encoder_init(dev, encoder, type);
    if (!ret) ret = drmm_add_action_or_reset(dev, simple_encoder_release, encoder);
    return ret ? ERR_PTR(ret) : object;
}
EXPORT_SYMBOL(__drmm_simple_encoder_alloc);

static struct drm_simple_display_pipe *crtc_pipe(struct drm_crtc *crtc)
{
    return container_of(crtc, struct drm_simple_display_pipe, crtc);
}

static struct drm_simple_display_pipe *plane_pipe(struct drm_plane *plane)
{
    return container_of(plane, struct drm_simple_display_pipe, plane);
}

static enum drm_mode_status simple_mode_valid(struct drm_crtc *crtc, const struct drm_display_mode *mode)
{
    struct drm_simple_display_pipe *pipe = crtc_pipe(crtc);
    return pipe->funcs && pipe->funcs->mode_valid ? pipe->funcs->mode_valid(pipe, mode) : MODE_OK;
}

static int simple_crtc_check(struct drm_crtc *crtc, struct drm_atomic_state *state)
{
    struct drm_crtc_state *cs = drm_atomic_get_new_crtc_state(state, crtc);
    if (cs->enable) {
        int ret = drm_atomic_helper_check_crtc_primary_plane(cs);
        if (ret) return ret;
    }
    return drm_atomic_add_affected_planes(state, crtc);
}

static void simple_crtc_enable(struct drm_crtc *crtc, struct drm_atomic_state *state)
{
    struct drm_simple_display_pipe *pipe = crtc_pipe(crtc);
    (void)state;
    if (pipe->funcs && pipe->funcs->enable)
        pipe->funcs->enable(pipe, crtc->state, pipe->plane.state);
}

static void simple_crtc_disable(struct drm_crtc *crtc, struct drm_atomic_state *state)
{
    struct drm_simple_display_pipe *pipe = crtc_pipe(crtc);
    (void)state;
    if (pipe->funcs && pipe->funcs->disable) pipe->funcs->disable(pipe);
}

static const struct drm_crtc_helper_funcs simple_crtc_helpers = {
    .mode_valid = simple_mode_valid, .atomic_check = simple_crtc_check,
    .atomic_enable = simple_crtc_enable, .atomic_disable = simple_crtc_disable,
};

static void simple_crtc_reset(struct drm_crtc *crtc)
{
    struct drm_simple_display_pipe *pipe = crtc_pipe(crtc);
    if (pipe->funcs && pipe->funcs->reset_crtc) pipe->funcs->reset_crtc(pipe);
    else drm_atomic_helper_crtc_reset(crtc);
}

static struct drm_crtc_state *simple_crtc_duplicate(struct drm_crtc *crtc)
{
    struct drm_simple_display_pipe *pipe = crtc_pipe(crtc);
    if (pipe->funcs && pipe->funcs->duplicate_crtc_state)
        return pipe->funcs->duplicate_crtc_state(pipe);
    return drm_atomic_helper_crtc_duplicate_state(crtc);
}

static void simple_crtc_destroy_state(struct drm_crtc *crtc, struct drm_crtc_state *state)
{
    struct drm_simple_display_pipe *pipe = crtc_pipe(crtc);
    if (pipe->funcs && pipe->funcs->destroy_crtc_state)
        pipe->funcs->destroy_crtc_state(pipe, state);
    else drm_atomic_helper_crtc_destroy_state(crtc, state);
}

static int simple_enable_vblank(struct drm_crtc *crtc)
{
    struct drm_simple_display_pipe *pipe = crtc_pipe(crtc);
    return pipe->funcs && pipe->funcs->enable_vblank ? pipe->funcs->enable_vblank(pipe) : 0;
}

static void simple_disable_vblank(struct drm_crtc *crtc)
{
    struct drm_simple_display_pipe *pipe = crtc_pipe(crtc);
    if (pipe->funcs && pipe->funcs->disable_vblank) pipe->funcs->disable_vblank(pipe);
}

static const struct drm_crtc_funcs simple_crtc_funcs = {
    .reset = simple_crtc_reset, .destroy = drm_crtc_cleanup,
    .set_config = drm_atomic_helper_set_config, .page_flip = drm_atomic_helper_page_flip,
    .atomic_duplicate_state = simple_crtc_duplicate, .atomic_destroy_state = simple_crtc_destroy_state,
    .enable_vblank = simple_enable_vblank, .disable_vblank = simple_disable_vblank,
};

static int simple_plane_check(struct drm_plane *plane, struct drm_atomic_state *state)
{
    struct drm_simple_display_pipe *pipe = plane_pipe(plane);
    struct drm_plane_state *ps = drm_atomic_get_new_plane_state(state, plane);
    struct drm_crtc_state *cs = drm_atomic_get_new_crtc_state(state, &pipe->crtc);
    int ret = drm_atomic_helper_check_plane_state(ps, cs, DRM_PLANE_NO_SCALING,
                                                  DRM_PLANE_NO_SCALING, false, false);
    if (ret || !ps->visible || !pipe->funcs || !pipe->funcs->check) return ret;
    return pipe->funcs->check(pipe, ps, cs);
}

static void simple_plane_update(struct drm_plane *plane, struct drm_atomic_state *state)
{
    struct drm_simple_display_pipe *pipe = plane_pipe(plane);
    if (pipe->funcs && pipe->funcs->update)
        pipe->funcs->update(pipe, drm_atomic_get_old_plane_state(state, plane));
}

static int simple_prepare_fb(struct drm_plane *plane, struct drm_plane_state *state)
{
    struct drm_simple_display_pipe *pipe = plane_pipe(plane);
    if (pipe->funcs && pipe->funcs->prepare_fb) return pipe->funcs->prepare_fb(pipe, state);
    return drm_core_check_feature(plane->dev, DRIVER_GEM) ?
        drm_gem_plane_helper_prepare_fb(plane, state) : 0;
}

static void simple_cleanup_fb(struct drm_plane *plane, struct drm_plane_state *state)
{
    struct drm_simple_display_pipe *pipe = plane_pipe(plane);
    if (pipe->funcs && pipe->funcs->cleanup_fb) pipe->funcs->cleanup_fb(pipe, state);
}

static int simple_begin_access(struct drm_plane *plane, struct drm_plane_state *state)
{
    struct drm_simple_display_pipe *pipe = plane_pipe(plane);
    if (pipe->funcs && pipe->funcs->begin_fb_access) return pipe->funcs->begin_fb_access(pipe, state);
    return 0;
}

static void simple_end_access(struct drm_plane *plane, struct drm_plane_state *state)
{
    struct drm_simple_display_pipe *pipe = plane_pipe(plane);
    if (pipe->funcs && pipe->funcs->end_fb_access) pipe->funcs->end_fb_access(pipe, state);
}

static const struct drm_plane_helper_funcs simple_plane_helpers = {
    .atomic_check = simple_plane_check, .atomic_update = simple_plane_update,
    .prepare_fb = simple_prepare_fb, .cleanup_fb = simple_cleanup_fb,
    .begin_fb_access = simple_begin_access, .end_fb_access = simple_end_access,
};

static void simple_plane_reset(struct drm_plane *plane)
{
    struct drm_simple_display_pipe *pipe = plane_pipe(plane);
    if (pipe->funcs && pipe->funcs->reset_plane) pipe->funcs->reset_plane(pipe);
    else drm_atomic_helper_plane_reset(plane);
}

static struct drm_plane_state *simple_plane_duplicate(struct drm_plane *plane)
{
    struct drm_simple_display_pipe *pipe = plane_pipe(plane);
    if (pipe->funcs && pipe->funcs->duplicate_plane_state)
        return pipe->funcs->duplicate_plane_state(pipe);
    return drm_atomic_helper_plane_duplicate_state(plane);
}

static void simple_plane_destroy_state(struct drm_plane *plane, struct drm_plane_state *state)
{
    struct drm_simple_display_pipe *pipe = plane_pipe(plane);
    if (pipe->funcs && pipe->funcs->destroy_plane_state)
        pipe->funcs->destroy_plane_state(pipe, state);
    else drm_atomic_helper_plane_destroy_state(plane, state);
}

static bool simple_modifier(struct drm_plane *plane, u32 format, u64 modifier)
{
    (void)plane;
    (void)format;
    return modifier == DRM_FORMAT_MOD_LINEAR;
}

static const struct drm_plane_funcs simple_plane_funcs = {
    .reset = simple_plane_reset, .destroy = drm_plane_cleanup,
    .atomic_duplicate_state = simple_plane_duplicate, .atomic_destroy_state = simple_plane_destroy_state,
    .update_plane = drm_atomic_helper_update_plane, .disable_plane = drm_atomic_helper_disable_plane,
    .format_mod_supported = simple_modifier,
};

int drm_simple_display_pipe_init(struct drm_device *dev, struct drm_simple_display_pipe *pipe,
                                 const struct drm_simple_display_pipe_funcs *funcs,
                                 const u32 *formats, unsigned int count, const u64 *modifiers,
                                 struct drm_connector *connector)
{
    pipe->funcs = funcs;
    pipe->connector = connector;
    drm_plane_helper_add(&pipe->plane, &simple_plane_helpers);
    int ret = drm_universal_plane_init(dev, &pipe->plane, 0, &simple_plane_funcs, formats,
                                        count, modifiers, DRM_PLANE_TYPE_PRIMARY, NULL);
    if (ret) return ret;
    drm_crtc_helper_add(&pipe->crtc, &simple_crtc_helpers);
    ret = drm_crtc_init_with_planes(dev, &pipe->crtc, &pipe->plane, NULL, &simple_crtc_funcs, NULL);
    if (ret) return ret;
    pipe->encoder.possible_crtcs = drm_crtc_mask(&pipe->crtc);
    ret = drm_simple_encoder_init(dev, &pipe->encoder, DRM_MODE_ENCODER_NONE);
    return ret || !connector ? ret : drm_connector_attach_encoder(connector, &pipe->encoder);
}
EXPORT_SYMBOL(drm_simple_display_pipe_init);
