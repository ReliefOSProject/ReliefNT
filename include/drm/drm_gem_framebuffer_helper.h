/* SPDX-License-Identifier: Apache-2.0 */
#ifndef DRM_GEM_FRAMEBUFFER_HELPER_H
#define DRM_GEM_FRAMEBUFFER_HELPER_H
#include <drm/drm_framebuffer.h>
struct drm_mode_fb_cmd2;
struct drm_gem_object *drm_gem_fb_get_obj(struct drm_framebuffer *fb, unsigned int plane);
void drm_gem_fb_destroy(struct drm_framebuffer *fb);
int drm_gem_fb_create_handle(struct drm_framebuffer *fb, struct drm_file *file, u32 *handle);
int drm_gem_fb_init_with_funcs(struct drm_device *dev, struct drm_framebuffer *fb,
                                struct drm_file *file, const struct drm_mode_fb_cmd2 *cmd,
                                const struct drm_framebuffer_funcs *funcs);
struct drm_framebuffer *drm_gem_fb_create_with_funcs(struct drm_device *dev,
                                                      struct drm_file *file,
                                                      const struct drm_mode_fb_cmd2 *cmd,
                                                      const struct drm_framebuffer_funcs *funcs);
struct drm_framebuffer *drm_gem_fb_create(struct drm_device *dev, struct drm_file *file,
                                            const struct drm_mode_fb_cmd2 *cmd);
struct iosys_map;
int drm_gem_fb_vmap(struct drm_framebuffer *fb, struct iosys_map *map, struct iosys_map *data);
void drm_gem_fb_vunmap(struct drm_framebuffer *fb, struct iosys_map *map);
struct drm_framebuffer *drm_gem_fb_create_with_dirty(struct drm_device *dev, struct drm_file *file,
                                                      const struct drm_mode_fb_cmd2 *cmd);
#endif
