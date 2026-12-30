/* SPDX-License-Identifier: Apache-2.0 */
#include <drm/drm_color_mgmt.h>
#include <linux/export.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include "drm_internal.h"

/** @copydoc drm_mode_crtc_set_gamma_size */
int drm_mode_crtc_set_gamma_size(struct drm_crtc *crtc, int gamma_size)
{
    if (gamma_size < 0) return -EINVAL;
    u16 *store = kcalloc(gamma_size, 3 * sizeof(*store), GFP_KERNEL);
    if (!store && gamma_size) return -ENOMEM;
    for (unsigned int c = 0; c < 3; c++)
        for (int i = 0; i < gamma_size; i++)
            store[(size_t)c * gamma_size + i] = (u16)((unsigned int)i << 8);

    kfree(crtc->gamma_store);
    crtc->gamma_store = store;
    crtc->gamma_size = gamma_size;
    return 0;
}
EXPORT_SYMBOL(drm_mode_crtc_set_gamma_size);

static int gamma_copy(struct drm_crtc *crtc, struct drm_mode_crtc_lut *lut, bool set)
{
    if (lut->gamma_size != crtc->gamma_size) return -EINVAL;
    if (!crtc->gamma_size) return 0;
    const u64 addresses[] = { lut->red, lut->green, lut->blue };
    size_t bytes = crtc->gamma_size * sizeof(u16);
    for (unsigned int c = 0; c < 3; c++) {
        u16 *values = crtc->gamma_store + (size_t)c * crtc->gamma_size;
        void __user *channel = u64_to_user_ptr(addresses[c]);
        if (set ? copy_from_user(values, channel, bytes) : copy_to_user(channel, values, bytes))
            return -EFAULT;
    }
    return 0;
}

int drm_mode_gamma_get_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    struct drm_mode_crtc_lut *lut = data;
    if (!drm_core_check_feature(dev, DRIVER_MODESET)) return -EOPNOTSUPP;
    struct drm_crtc *crtc = drm_crtc_find(dev, file, lut->crtc_id);
    if (!crtc) return -ENOENT;
    int ret = drm_modeset_lock_single_interruptible(&crtc->mutex);
    if (ret) return ret;
    ret = gamma_copy(crtc, lut, false);
    drm_modeset_unlock(&crtc->mutex);
    return ret;
}

static int set_gamma(struct drm_device *dev, void *data, struct drm_file *file,
                       struct drm_modeset_acquire_ctx *ctx)
{
    struct drm_mode_crtc_lut *lut = data;
    struct drm_crtc *crtc = drm_crtc_find(dev, file, lut->crtc_id);
    if (!crtc) return -ENOENT;
    struct drm_mode_config *cfg = &dev->mode_config;
    bool gamma = drm_mode_obj_find_prop_id(&crtc->base, cfg->gamma_lut_property->base.id);
    if (!crtc->gamma_size || (!crtc->funcs->gamma_set && !gamma &&
        !drm_mode_obj_find_prop_id(&crtc->base, cfg->degamma_lut_property->base.id)))
        return -ENOSYS;
    int ret = gamma_copy(crtc, lut, true);
    if (ret) return ret;
    u16 *red = crtc->gamma_store;
    u16 *green = red + crtc->gamma_size;
    u16 *blue = green + crtc->gamma_size;
    if (crtc->funcs->gamma_set)
        return crtc->funcs->gamma_set(crtc, red, green, blue, crtc->gamma_size, ctx);

    struct drm_property_blob *blob = drm_property_create_blob(dev,
                                    sizeof(struct drm_color_lut) * crtc->gamma_size, NULL);
    if (IS_ERR(blob)) return PTR_ERR(blob);
    struct drm_color_lut *rgb = blob->data;
    for (unsigned int i = 0; i < crtc->gamma_size; ++i)
        rgb[i] = (struct drm_color_lut){ .red = red[i], .green = green[i], .blue = blue[i] };

    struct drm_atomic_state *state = drm_atomic_state_alloc(dev);
    ret = -ENOMEM;
    if (state) {
        state->acquire_ctx = ctx;
        struct drm_crtc_state *cs = drm_atomic_get_crtc_state(state, crtc);
        if (IS_ERR(cs)) {
            ret = PTR_ERR(cs);
        } else {
            cs->color_mgmt_changed |= drm_property_replace_blob(&cs->ctm, NULL);
            cs->color_mgmt_changed |= drm_property_replace_blob(&cs->gamma_lut, gamma ? blob : NULL);
            cs->color_mgmt_changed |= drm_property_replace_blob(&cs->degamma_lut, gamma ? NULL : blob);
            ret = drm_atomic_commit(state);
        }
        drm_atomic_state_put(state);
    }
    drm_property_blob_put(blob);
    return ret;
}

int drm_mode_gamma_set_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_MODESET)) return -EOPNOTSUPP;
    struct drm_modeset_acquire_ctx ctx;
    int ret;
    DRM_MODESET_LOCK_ALL_BEGIN(dev, ctx, DRM_MODESET_ACQUIRE_INTERRUPTIBLE, ret);
    ret = set_gamma(dev, data, file, &ctx);
    DRM_MODESET_LOCK_ALL_END(dev, ctx, ret);
    return ret;
}

/** @brief Convert the signed magnitude matrix coefficient to a clamped signed Q value. */
u64 drm_color_ctm_s31_32_to_qm_n(u64 input, u32 m, u32 n)
{
    if (!m || m > 32 || n > 32) return 0;
    bool negative = input >> 63;
    u64 magnitude = (input & ~(1ULL << 63)) >> (32 - n);
    u64 limit = (1ULL << (m + n - 1)) - !negative;
    if (magnitude > limit) magnitude = limit;
    return negative ? 0ULL - magnitude : magnitude;
}
EXPORT_SYMBOL(drm_color_ctm_s31_32_to_qm_n);

int drm_color_lut_check(const struct drm_property_blob *lut, u32 tests)
{
    if (!lut || !tests) return 0;
    const struct drm_color_lut *v = lut->data;
    for (int i = 0; i < drm_color_lut_size(lut); i++) {
        if ((tests & DRM_COLOR_LUT_EQUAL_CHANNELS) &&
            (v[i].red != v[i].green || v[i].red != v[i].blue)) return -EINVAL;
        if (i && (tests & DRM_COLOR_LUT_NON_DECREASING) &&
            (v[i].red < v[i-1].red || v[i].green < v[i-1].green || v[i].blue < v[i-1].blue))
            return -EINVAL;
    }
    return 0;
}
EXPORT_SYMBOL(drm_color_lut_check);

/** @brief Advertise exactly the color stages available on this CRTC. */
void drm_crtc_enable_color_mgmt(struct drm_crtc *crtc, unsigned int degamma_lut_size,
                                bool has_ctm, unsigned int gamma_lut_size)
{
    struct drm_mode_config *cfg = &crtc->dev->mode_config;
    if (degamma_lut_size) {
        drm_object_attach_property(&crtc->base, cfg->degamma_lut_property, 0);
        drm_object_attach_property(&crtc->base, cfg->degamma_lut_size_property, degamma_lut_size);
    }
    if (has_ctm) drm_object_attach_property(&crtc->base, cfg->ctm_property, 0);
    if (gamma_lut_size) {
        drm_object_attach_property(&crtc->base, cfg->gamma_lut_property, 0);
        drm_object_attach_property(&crtc->base, cfg->gamma_lut_size_property, gamma_lut_size);
    }
}
EXPORT_SYMBOL(drm_crtc_enable_color_mgmt);
