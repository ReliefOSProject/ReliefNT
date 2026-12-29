/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_VBLANK_H
#define RELIEFNT_DRM_VBLANK_H
#include <drm/drm_file.h>

struct drm_pending_vblank_event {
    struct drm_pending_event base;
    struct drm_pending_vblank_event *next;
    struct drm_device *dev;
    unsigned int pipe;
    uint64_t sequence;
    union {
        struct drm_event base;
        struct drm_event_vblank vbl;
        struct drm_event_crtc_sequence seq;
    } event;
};
#endif
