/* SPDX-License-Identifier: Apache-2.0 */
#ifndef DRM_CLIENT_H
#define DRM_CLIENT_H
#include <drm/drm_device.h>
#include <linux/iosys-map.h>

struct drm_client_dev;
struct drm_client_funcs {
    struct module *owner;
    void (*unregister)(struct drm_client_dev *client);
    int (*restore)(struct drm_client_dev *client);
    int (*hotplug)(struct drm_client_dev *client);
};

struct drm_client_dev {
    struct drm_device *dev;
    const char *name;
    struct list_head list;
    const struct drm_client_funcs *funcs;
    struct drm_file *file;
    struct mutex modeset_mutex;
    struct drm_mode_set *modesets;
    bool hotplug_failed;
};

struct drm_client_buffer {
    struct drm_client_dev *client;
    u32 pitch;
    struct drm_gem_object *gem;
    struct iosys_map map;
    struct drm_framebuffer *fb;
};

struct drm_client_buffer *drm_client_framebuffer_create(struct drm_client_dev *client,
                                                        u32 width, u32 height, u32 format);
void drm_client_framebuffer_delete(struct drm_client_buffer *buffer);
int drm_client_buffer_vmap(struct drm_client_buffer *buffer, struct iosys_map *map);
void drm_client_buffer_vunmap(struct drm_client_buffer *buffer);
int drm_client_modeset_probe(struct drm_client_dev *client, unsigned int width, unsigned int height);
int drm_client_modeset_check(struct drm_client_dev *client);
int drm_client_modeset_commit_locked(struct drm_client_dev *client);
int drm_client_modeset_commit(struct drm_client_dev *client);

int drm_client_init(struct drm_device *dev, struct drm_client_dev *client,
                    const char *name, const struct drm_client_funcs *funcs);
void drm_client_release(struct drm_client_dev *client);
void drm_client_register(struct drm_client_dev *client);
void drm_client_dev_unregister(struct drm_device *dev);
void drm_client_dev_hotplug(struct drm_device *dev);
int drm_client_modeset_create(struct drm_client_dev *client);
void drm_client_modeset_free(struct drm_client_dev *client);

/** @brief Restore the first willing client, newest registration first. */
static inline void drm_client_dev_restore(struct drm_device *dev)
{
    struct drm_client_dev *client;
    mutex_lock(&dev->clientlist_mutex);
    list_for_each_entry(client, &dev->clientlist, list) {
        if (!client->funcs || !client->funcs->restore) continue;
        if (!client->funcs->restore(client)) break;
    }
    mutex_unlock(&dev->clientlist_mutex);
}
#endif
