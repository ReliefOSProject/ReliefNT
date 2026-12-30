/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_SVGA_KMS_H
#define RELIEFNT_SVGA_KMS_H

#include "internal.h"
extern const struct drm_crtc_funcs svga_crtc_funcs;
#include <drm/drm_mode.h>
#include <drm/vmwgfx_drm.h>
#include <reliefnt/framebuffer.h>


struct svga_region;
struct svga_surface;


struct svga_fb {
    struct drm_framebuffer base;
    struct svga_surface *surface;
    struct svga_region *gmr, *mob;
    uint8_t *pixels;
};

struct svga_blit {
    uint32_t sx, sy, dx, dy, width, height;
};

struct svga_cursor_plane {
    struct svga_fb *fb;
    uint32_t src_x, src_y, src_w, src_h;
    int32_t x, y, hot_x, hot_y;
    uint32_t width, height;
    bool routed, refresh;
};

struct svga_scanout {
    struct drm_display_mode mode;
    struct svga_fb *fb;
    bool enable;
    struct drm_property_blob *damage_blob;
    struct svga_cursor_plane cursor;
    uint32_t x, y, root_x, root_y;
    uint32_t src_w, src_h, dst_w, dst_h;
    int32_t dst_x, dst_y;
    bool active, connector_routed, plane_routed;
};

static inline bool svga_scanout_visible(const struct svga_scanout *scanout)
{
    return scanout->active && scanout->fb;
}

/* DRM execution ownership serializes KMS, including region and surface lifetime. */
extern struct svga_scanout svga_scanouts[SVGA_MAX_OUTPUTS];
extern unsigned svga_num_outputs;
extern struct drm_vmw_rect svga_layout[SVGA_MAX_OUTPUTS];

int svga_kms_check(const struct svga_scanout *state);
int svga_kms_commit(const struct svga_scanout *state, unsigned scanouts, unsigned cursors);
int vmw_vkms_init(struct drm_device *dev);
int vmw_vkms_enable_vblank(struct drm_crtc *crtc);
void vmw_vkms_disable_vblank(struct drm_crtc *crtc);
bool vmw_vkms_get_vblank_timestamp(struct drm_crtc *crtc, int *max_error,
                                   ktime_t *time, bool in_irq);
void vmw_vkms_update(struct drm_crtc *crtc);
void vmw_vkms_flip(struct drm_crtc *crtc, struct drm_pending_vblank_event *event, bool immediate);

/* Published scanouts retain their framebuffer and blob references. */
void svga_scanout_get(const struct svga_scanout *state);
void svga_scanout_put(const struct svga_scanout *state);
int svga_properties_init(struct drm_device *dev);
void svga_properties_readout(struct vmw_display_unit *out);
void svga_modeset_update(struct drm_device *dev);
int svga_modeset_init(struct drm_device *dev);
struct drm_framebuffer *svga_fb_create(struct drm_device *dev, struct drm_file *file,
                                       const struct drm_mode_fb_cmd2 *cmd);
int vmw_topology_init(struct drm_device *dev);
int vmw_atomic_commit_setup(struct drm_atomic_state *state);
int svga_atomic_check(struct drm_device *dev, struct drm_atomic_state *base);
void vmw_atomic_commit_tail(struct drm_atomic_state *state);

void svga_kms_init(void);
bool svga_output_connected(unsigned unit);
int svga_layout_check(const struct drm_vmw_rect *rects, unsigned count);
/** @brief Set the shared SVGA layout as device master or initial user namespace admin.
 * @param task Borrowed caller credentials and user memory context.
 * @param file Open DRM file for the caller's device.
 * @param arg Validated request with optional user rectangle array.
 * @return Zero or negative errno. Publishes the layout after full validation.
 */
int svga_update_layout(struct task_struct *task, struct drm_file *file,
                       const struct drm_vmw_update_layout_arg *arg);
uint32_t svga_cursor_limit(void);
int svga_cursor_plane_check(unsigned unit, const struct svga_scanout *state);
int svga_cursor_commit(const struct svga_scanout *state, unsigned changed);
int svga_cursor_bypass(const struct drm_vmw_cursor_bypass_arg *arg);
void svga_cursor_hide(unsigned unit);
void svga_cursor_disable(unsigned unit);
bool svga_overlay_supported(void);
unsigned svga_overlay_free(void);
int svga_overlay_claim(struct drm_file *file, struct drm_vmw_stream_arg *arg);
int svga_overlay_unref(struct drm_file *file, const struct drm_vmw_stream_arg *arg);
int svga_overlay_control(struct drm_file *file, const struct drm_vmw_control_stream_arg *arg);
int svga_overlay_stop(void);
void svga_overlay_release(struct drm_file *file);
/* Caller bounds the whole span by the kernel's BAR1 mapping. */
void svga_copy_to_vram(uint64_t offset, const uint8_t *pixels, size_t bytes);
void svga_copy_from_vram(uint8_t *pixels, uint64_t offset, size_t bytes);

/* Graphics execution owner only. The console leases screen zero when KMS
 * is idle. Stop the console before retiring DMA and the command queue. */
int svga_console_show(void);
void svga_console_update(void);
void svga_console_hide(void);
void svga_console_fini(void);
void svga_kms_restore_firmware(void);

enum svga_display_type { SVGA_DISPLAY_LEGACY, SVGA_DISPLAY_OBJECT, SVGA_DISPLAY_TARGET };
void svga_screen_init(uint32_t boot_vram_end);
enum svga_display_type svga_screen_type(void);
uint32_t svga_screen_max_primary(void);
int svga_screen_configure(unsigned unit, const struct svga_scanout *scanout);
void svga_screen_release(unsigned unit);
int svga_screen_present(unsigned unit, struct svga_fb *fb, const struct svga_scanout *scanout,
                        struct framebuffer_damage rect, uint32_t *fence);
int svga_screen_blit(unsigned unit, struct svga_surface *surface, const struct svga_blit *rects,
                     unsigned count, bool scanout, uint32_t *sequence);
int svga_screen_readback(unsigned unit, struct svga_fb *fb, const struct svga_blit *rects,
                         unsigned count, uint32_t *sequence);
int svga_kms_present_ioctl(struct task_struct *task, struct drm_file *file, const struct drm_vmw_present_arg *arg);
int svga_kms_readback_ioctl(struct task_struct *task, struct drm_file *file, const struct drm_vmw_present_readback_arg *arg);
bool svga_mode_fits(uint32_t width, uint32_t height);

#endif
