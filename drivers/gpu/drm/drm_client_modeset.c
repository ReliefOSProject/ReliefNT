/* SPDX-License-Identifier: Apache-2.0 */
#include <drm/drm_atomic_helper.h>
#include <drm/drm_auth.h>
#include <drm/drm_client.h>
#include <drm/drm_drv.h>
#include <drm/drm_encoder.h>
#include <linux/export.h>
#include <linux/slab.h>

static bool can_route(struct drm_connector *connector, struct drm_crtc *crtc)
{
    struct drm_encoder *enc;
    drm_for_each_encoder(enc, connector->dev) {
        if ((connector->possible_encoders & drm_encoder_mask(enc)) &&
            (enc->possible_crtcs & drm_crtc_mask(crtc))) return true;
    }
    return false;
}

/** @brief Pick a preferred mode that fits the client's bounds for each free CRTC. */
int drm_client_modeset_probe(struct drm_client_dev *client, unsigned int width, unsigned int height)
{
    struct drm_device *dev = client->dev;
    int ret = 0;
    mutex_lock(&dev->mode_config.mutex);
    mutex_lock(&client->modeset_mutex);
    struct drm_mode_set *set;
    for (set = client->modesets; set->crtc; ++set) {
        if (set->mode) drm_mode_destroy(dev, set->mode);
        kfree(set->connectors);
        *set = (struct drm_mode_set){ .crtc = set->crtc };
    }
    struct drm_connector *conn;
    list_for_each_entry(conn, &dev->mode_config.connector_list, head) {
        if (conn->status == connector_status_disconnected) continue;
        for (set = client->modesets; set->crtc; ++set)
            if (!set->mode && can_route(conn, set->crtc)) break;
        if (!set->crtc) continue;
        struct drm_display_mode *mode, *best = NULL;
        list_for_each_entry(mode, &conn->modes, head) {
            if ((width && mode->hdisplay > width) || (height && mode->vdisplay > height)) continue;
            if (!best || (mode->type & DRM_MODE_TYPE_PREFERRED)) best = mode;
            if (mode->type & DRM_MODE_TYPE_PREFERRED) break;
        }
        if (!best) continue;
        set->connectors = kmalloc(sizeof(*set->connectors), GFP_KERNEL);
        set->mode = drm_mode_duplicate(dev, best);
        if (!set->mode || !set->connectors) {
            ret = -ENOMEM;
            break;
        }
        set->connectors[0] = conn;
        set->num_connectors = 1;
    }
    mutex_unlock(&client->modeset_mutex);
    mutex_unlock(&dev->mode_config.mutex);
    return ret;
}
EXPORT_SYMBOL(drm_client_modeset_probe);

static int client_modeset(struct drm_client_dev *client, bool check)
{
    struct drm_device *dev = client->dev;
    if (!drm_drv_uses_atomic_modeset(dev)) return -EOPNOTSUPP;
    struct drm_modeset_acquire_ctx ctx;
    int ret;
    mutex_lock(&client->modeset_mutex);
    DRM_MODESET_LOCK_ALL_BEGIN(dev, ctx, 0, ret);
    struct drm_atomic_state *state = drm_atomic_state_alloc(dev);
    if (!state) {
        ret = -ENOMEM;
        goto modeset_lock_fail;
    }
    state->acquire_ctx = &ctx;
    for (struct drm_mode_set *set = client->modesets; set->crtc; ++set) {
        if (!!set->mode != !!set->fb) {
            ret = -EINVAL;
            break;
        }
        ret = __drm_atomic_helper_set_config(set, state);
        if (ret) break;
    }
    if (!ret) ret = check ? drm_atomic_check_only(state) : drm_atomic_commit(state);
    drm_atomic_state_put(state);
    DRM_MODESET_LOCK_ALL_END(dev, ctx, ret);
    mutex_unlock(&client->modeset_mutex);
    return ret;
}

int drm_client_modeset_check(struct drm_client_dev *client)
{
    return client_modeset(client, true);
}
EXPORT_SYMBOL(drm_client_modeset_check);

int drm_client_modeset_commit_locked(struct drm_client_dev *client)
{
    return client_modeset(client, false);
}
EXPORT_SYMBOL(drm_client_modeset_commit_locked);

int drm_client_modeset_commit(struct drm_client_dev *client)
{
    if (!drm_master_internal_acquire(client->dev)) return -EBUSY;
    int rc = drm_client_modeset_commit_locked(client);
    drm_master_internal_release(client->dev);
    return rc;
}
EXPORT_SYMBOL(drm_client_modeset_commit);
