/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_MODES_H
#define RELIEFNT_DRM_MODES_H
#include <drm/drm_mode.h>
#include <linux/types.h>
#include <linux/list.h>

struct drm_device;
struct drm_connector;
enum hdmi_picture_aspect {
    HDMI_PICTURE_ASPECT_NONE, HDMI_PICTURE_ASPECT_4_3, HDMI_PICTURE_ASPECT_16_9,
    HDMI_PICTURE_ASPECT_64_27, HDMI_PICTURE_ASPECT_256_135, HDMI_PICTURE_ASPECT_RESERVED,
};
enum drm_mode_status {
    MODE_OK, MODE_HSYNC, MODE_VSYNC, MODE_H_ILLEGAL, MODE_V_ILLEGAL,
    MODE_BAD_WIDTH, MODE_NOMODE, MODE_NO_INTERLACE, MODE_NO_DBLESCAN, MODE_NO_VSCAN,
    MODE_MEM, MODE_VIRTUAL_X, MODE_VIRTUAL_Y, MODE_MEM_VIRT, MODE_NOCLOCK,
    MODE_CLOCK_HIGH, MODE_CLOCK_LOW, MODE_CLOCK_RANGE, MODE_BAD_HVALUE, MODE_BAD_VVALUE,
    MODE_BAD_VSCAN, MODE_HSYNC_NARROW, MODE_HSYNC_WIDE, MODE_HBLANK_NARROW, MODE_HBLANK_WIDE,
    MODE_VSYNC_NARROW, MODE_VSYNC_WIDE, MODE_VBLANK_NARROW, MODE_VBLANK_WIDE, MODE_PANEL,
    MODE_INTERLACE_WIDTH, MODE_ONE_WIDTH, MODE_ONE_HEIGHT, MODE_ONE_SIZE, MODE_NO_REDUCED,
    MODE_NO_STEREO, MODE_NO_420, MODE_STALE = -3, MODE_BAD = -2, MODE_ERROR = -1,
};
struct drm_display_mode {
    int clock;
    u16 hdisplay, hsync_start, hsync_end, htotal, hskew;
    u16 vdisplay, vsync_start, vsync_end, vtotal, vscan;
    u32 flags;
    u16 width_mm, height_mm;
    u8 type;
    struct list_head head;
    char name[DRM_DISPLAY_MODE_LEN];
    enum drm_mode_status status;
    enum hdmi_picture_aspect picture_aspect_ratio;
};

#define DRM_MODE_FLAG_3D_MAX DRM_MODE_FLAG_3D_SIDE_BY_SIDE_HALF
#define DRM_MODE_MATCH_TIMINGS (1u << 0)
#define DRM_MODE_MATCH_CLOCK (1u << 1)
#define DRM_MODE_MATCH_FLAGS (1u << 2)
#define DRM_MODE_MATCH_3D_FLAGS (1u << 3)
#define DRM_MODE_MATCH_ASPECT_RATIO (1u << 4)
#define DRM_MODE(n, t, clk, w, hs, he, ht, sk, h, vs, ve, vt, scan, f) \
    .name = n, .type = (t), .clock = (clk), .flags = (f), \
    .hdisplay = (w), .hsync_start = (hs), .hsync_end = (he), .htotal = (ht), .hskew = (sk), \
    .vdisplay = (h), .vsync_start = (vs), .vsync_end = (ve), .vtotal = (vt), .vscan = (scan)

void drm_mode_sort(struct list_head *mode_list);
void drm_set_preferred_mode(struct drm_connector *connector, int hpref, int vpref);
struct drm_display_mode *drm_cvt_mode(struct drm_device *dev, int hdisplay, int vdisplay,
                                       int vrefresh, bool reduced, bool interlaced, bool margins);
struct drm_display_mode *drm_mode_create(struct drm_device *dev);
void drm_mode_destroy(struct drm_device *dev, struct drm_display_mode *mode);
void drm_mode_copy(struct drm_display_mode *dst, const struct drm_display_mode *src);
struct drm_display_mode *drm_mode_duplicate(struct drm_device *dev,
                                             const struct drm_display_mode *src);
void drm_mode_probed_add(struct drm_connector *connector, struct drm_display_mode *mode);
bool drm_mode_match(const struct drm_display_mode *a, const struct drm_display_mode *b,
                    unsigned int match_flags);
bool drm_mode_equal(const struct drm_display_mode *a, const struct drm_display_mode *b);
int drm_mode_vrefresh(const struct drm_display_mode *mode);
void drm_mode_set_name(struct drm_display_mode *mode);
enum drm_mode_status drm_mode_validate_driver(struct drm_device *dev,
                                              const struct drm_display_mode *mode);
int drm_mode_convert_umode(struct drm_device *dev, struct drm_display_mode *out,
                           const struct drm_mode_modeinfo *in);
void drm_mode_convert_to_umode(struct drm_mode_modeinfo *out, const struct drm_display_mode *in);
#endif
