/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_ENCODER_H
#define RELIEFNT_DRM_ENCODER_H
#include <drm/drm_mode_object.h>

struct drm_encoder;
struct drm_encoder_funcs {
    void (*reset)(struct drm_encoder *encoder);
    void (*destroy)(struct drm_encoder *encoder);
};

struct drm_encoder {
    struct drm_mode_object base;
    char *name;
    const struct drm_encoder_funcs *funcs;
    struct drm_device *dev;
    struct drm_encoder *next;
    unsigned int index;
    int encoder_type;
    uint32_t possible_crtcs, possible_clones;
    struct drm_crtc *crtc;
};

static inline unsigned int drm_encoder_index(const struct drm_encoder *encoder) { return encoder->index; }
static inline uint32_t drm_encoder_mask(const struct drm_encoder *encoder) { return 1u << encoder->index; }
#define drm_for_each_encoder(encoder, dev) \
    for ((encoder) = (dev)->mode_config.encoder_list; (encoder); (encoder) = (encoder)->next)
int drm_encoder_init(struct drm_device *dev, struct drm_encoder *encoder,
                     const struct drm_encoder_funcs *funcs, int encoder_type, const char *name, ...);
void drm_encoder_cleanup(struct drm_encoder *encoder);
#endif
