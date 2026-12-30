/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _DRM_COLOR_MGMT_H
#define _DRM_COLOR_MGMT_H
#include <linux/types.h>
#include <drm/drm_property.h>
struct drm_crtc;
enum drm_color_lut_tests {
    DRM_COLOR_LUT_EQUAL_CHANNELS = 1u << 0,
    DRM_COLOR_LUT_NON_DECREASING = 1u << 1,
};

static inline int drm_color_lut_size(const struct drm_property_blob *blob)
{
    return blob ? blob->length / sizeof(struct drm_color_lut) : 0;
}

static inline u32 drm_color_lut_extract(u32 input, int precision)
{
    if (precision <= 0 || precision > 32) return 0;
    u64 limit = (1ULL << precision) - 1;
    return ((u64)input * limit + 32767) / 65535;
}

int drm_color_lut_check(const struct drm_property_blob *lut, u32 tests);
u64 drm_color_ctm_s31_32_to_qm_n(u64 input, u32 m, u32 n);
void drm_crtc_enable_color_mgmt(struct drm_crtc *crtc, unsigned int degamma_lut_size,
                                bool has_ctm, unsigned int gamma_lut_size);

/** @brief Allocate the three-channel legacy gamma table during CRTC setup. */
int drm_mode_crtc_set_gamma_size(struct drm_crtc *crtc, int gamma_size);

#endif
