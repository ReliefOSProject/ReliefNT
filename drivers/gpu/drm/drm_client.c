/* SPDX-License-Identifier: Apache-2.0 */
#include "drm_internal.h"
#include <drm/drm_client.h>
#include <linux/err.h>
#include <linux/export.h>
#include <linux/slab.h>

int drm_client_modeset_create(struct drm_client_dev *client)
{
    struct drm_mode_config *cfg = &client->dev->mode_config;
    client->modesets = kcalloc(cfg->num_crtc + 1, sizeof(*client->modesets), GFP_KERNEL);
    if (!client->modesets) return -ENOMEM;
    mutex_init(&client->modeset_mutex);
    unsigned i = 0;
    struct drm_crtc *crtc;
    list_for_each_entry(crtc, &cfg->crtc_list, head)
        client->modesets[i++].crtc = crtc;
    return 0;
}

void drm_client_modeset_free(struct drm_client_dev *client)
{
    if (!client->modesets) return;
    for (struct drm_mode_set *set = client->modesets; set->crtc; ++set) {
        if (set->mode) drm_mode_destroy(client->dev, set->mode);
        kfree(set->connectors);
    }
    kfree(client->modesets);
    client->modesets = NULL;
}

/** @brief Allocate the client file and modeset array without granting DRM master. */
int drm_client_init(struct drm_device *dev, struct drm_client_dev *client,
                    const char *name, const struct drm_client_funcs *funcs)
{
    if (!drm_core_check_feature(dev, DRIVER_MODESET) || !dev->driver->dumb_create)
        return -EOPNOTSUPP;
    client->dev = dev;
    client->name = name;
    client->funcs = funcs;
    client->hotplug_failed = false;
    INIT_LIST_HEAD(&client->list);
    int rc = drm_client_modeset_create(client);
    if (rc) return rc;
    struct drm_file *file = drm_file_alloc(dev->primary);
    if (IS_ERR(file)) {
        drm_client_modeset_free(client);
        return PTR_ERR(file);
    }
    mutex_lock(&dev->filelist_mutex);
    list_add(&file->lhead, &dev->filelist_internal);
    mutex_unlock(&dev->filelist_mutex);
    client->file = file;
    drm_dev_get(dev);
    return 0;
}
EXPORT_SYMBOL(drm_client_init);

void drm_client_register(struct drm_client_dev *client)
{
    struct drm_device *dev = client->dev;
    mutex_lock(&dev->clientlist_mutex);
    list_add(&client->list, &dev->clientlist);
    if (client->funcs && client->funcs->hotplug)
        client->hotplug_failed = client->funcs->hotplug(client) != 0;
    mutex_unlock(&dev->clientlist_mutex);
}
EXPORT_SYMBOL(drm_client_register);

void drm_client_release(struct drm_client_dev *client)
{
    struct drm_device *dev = client->dev;
    drm_client_modeset_free(client);
    mutex_lock(&dev->filelist_mutex);
    list_del_init(&client->file->lhead);
    mutex_unlock(&dev->filelist_mutex);
    drm_file_free(client->file);
    client->file = NULL;
    drm_dev_put(dev);
}
EXPORT_SYMBOL(drm_client_release);

void drm_client_dev_unregister(struct drm_device *dev)
{
    struct drm_client_dev *client, *next;
    mutex_lock(&dev->clientlist_mutex);
    list_for_each_entry_safe(client, next, &dev->clientlist, list) {
        list_del_init(&client->list);
        if (client->funcs && client->funcs->unregister)
            client->funcs->unregister(client);
        else {
            drm_client_release(client);
            kfree(client);
        }
    }
    mutex_unlock(&dev->clientlist_mutex);
}
EXPORT_SYMBOL(drm_client_dev_unregister);

void drm_client_dev_hotplug(struct drm_device *dev)
{
    struct drm_client_dev *client;
    mutex_lock(&dev->clientlist_mutex);
    list_for_each_entry(client, &dev->clientlist, list) {
        if (client->hotplug_failed || !client->funcs || !client->funcs->hotplug) continue;
        if (client->funcs->hotplug(client)) client->hotplug_failed = true;
    }
    mutex_unlock(&dev->clientlist_mutex);
}
EXPORT_SYMBOL(drm_client_dev_hotplug);

/** @brief Build the framebuffer through the driver's normal dumb buffer and
 * framebuffer hooks. The kernel client keeps object references, not a handle. */
struct drm_client_buffer *drm_client_framebuffer_create(struct drm_client_dev *client,
                                                        u32 width, u32 height, u32 format)
{
    const struct drm_format_info *fmt = drm_format_info(format);
    if (!fmt || fmt->num_planes != 1) return ERR_PTR(-EINVAL);
    struct drm_client_buffer *buf = kzalloc(sizeof(*buf), GFP_KERNEL);
    if (!buf) return ERR_PTR(-ENOMEM);
    buf->client = client;
    struct drm_mode_create_dumb dumb = { .width = width, .height = height, .bpp = fmt->cpp[0] * 8 };
    int ret = drm_mode_create_dumb(client->dev, &dumb, client->file);
    if (ret) goto fail;
    buf->pitch = dumb.pitch;
    struct drm_mode_fb_cmd2 cmd = {
        .width = width, .height = height, .pixel_format = format,
        .pitches = { dumb.pitch }, .handles = { dumb.handle },
    };
    buf->fb = drm_internal_framebuffer_create(client->dev, &cmd, client->file);
    if (!IS_ERR(buf->fb)) buf->gem = drm_gem_object_lookup(client->file, dumb.handle);
    drm_mode_destroy_dumb(client->dev, dumb.handle, client->file);
    if (IS_ERR(buf->fb)) {
        ret = PTR_ERR(buf->fb);
        goto fail;
    }
    if (!buf->gem) {
        drm_framebuffer_put(buf->fb);
        ret = -ENOENT;
        goto fail;
    }
    return buf;
fail:
    kfree(buf);
    return ERR_PTR(ret);
}
EXPORT_SYMBOL(drm_client_framebuffer_create);

int drm_client_buffer_vmap(struct drm_client_buffer *buf, struct iosys_map *map)
{
    struct drm_gem_object *obj = buf->gem;
    if (!obj->funcs->vmap) return -EOPNOTSUPP;
    int rc = dma_resv_lock(obj->resv, NULL);
    if (rc) return rc;
    if (iosys_map_is_set(&buf->map)) rc = -EBUSY;
    else rc = obj->funcs->vmap(obj, &buf->map);
    if (!rc && map) *map = buf->map;
    dma_resv_unlock(obj->resv);
    return rc;
}
EXPORT_SYMBOL(drm_client_buffer_vmap);

void drm_client_buffer_vunmap(struct drm_client_buffer *buf)
{
    struct drm_gem_object *obj = buf->gem;
    if (iosys_map_is_null(&buf->map)) return;
    dma_resv_lock(obj->resv, NULL);
    if (obj->funcs->vunmap) obj->funcs->vunmap(obj, &buf->map);
    iosys_map_clear(&buf->map);
    dma_resv_unlock(obj->resv);
}
EXPORT_SYMBOL(drm_client_buffer_vunmap);

void drm_client_framebuffer_delete(struct drm_client_buffer *buf)
{
    if (!buf) return;
    drm_client_buffer_vunmap(buf);
    drm_framebuffer_put(buf->fb);
    drm_gem_object_put(buf->gem);
    kfree(buf);
}
EXPORT_SYMBOL(drm_client_framebuffer_delete);
