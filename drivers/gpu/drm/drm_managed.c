/* SPDX-License-Identifier: Apache-2.0 */
#include "drm_internal.h"
#include <drm/drm_managed.h>
#include <linux/export.h>

struct drmm_action {
    struct drm_device *dev;
    drmres_release_t release;
    void *data;
};

static void drmm_run(struct device *owner, void *resource)
{
    (void)owner;
    struct drmm_action *entry = resource;
    entry->release(entry->dev, entry->data);
}

static int drmm_match(struct device *owner, void *resource, void *key)
{
    (void)owner;
    const struct drmm_action *entry = resource, *wanted = key;
    return entry->release == wanted->release && entry->data == wanted->data;
}

/** @brief Retain an action until final DRM release, independent of PCI removal.
 * @param dev Live DRM device. @param action Task-context cleanup function.
 * @param data Opaque argument. @param name Diagnostic label.
 * @return Zero or negative errno. The caller retains ownership on error.
 */
int __drmm_add_action(struct drm_device *dev, drmres_release_t action, void *data, const char *name)
{
    struct device *owner = drm_resource_owner(dev);
    if (!owner || !action) return -EINVAL;
    struct drmm_action *entry = __devres_alloc_node(drmm_run, sizeof(*entry), GFP_KERNEL, -1, name);
    if (!entry) return -ENOMEM;
    *entry = (struct drmm_action){ .dev = dev, .release = action, .data = data };
    devres_add(owner, entry);
    return 0;
}
EXPORT_SYMBOL(__drmm_add_action);

/** @brief Like __drmm_add_action(), invoking the action immediately on error. */
int __drmm_add_action_or_reset(struct drm_device *dev, drmres_release_t action, void *data,
                               const char *name)
{
    int ret = __drmm_add_action(dev, action, data, name);
    if (ret && action) action(dev, data);
    return ret;
}
EXPORT_SYMBOL(__drmm_add_action_or_reset);

/** @brief Detach and run the newest matching action once outside the resource lock. */
void drmm_release_action(struct drm_device *dev, drmres_release_t action, void *data)
{
    struct drmm_action key = { .release = action, .data = data };
    struct device *owner = drm_resource_owner(dev);
    if (owner) (void)devres_release(owner, drmm_run, drmm_match, &key);
}
EXPORT_SYMBOL(drmm_release_action);

/** @brief Allocate storage whose lifetime ends at final drm_dev_put(). */
void *drmm_kmalloc(struct drm_device *dev, size_t size, gfp_t gfp)
{
    struct device *owner = drm_resource_owner(dev);
    return owner ? devm_kmalloc(owner, size, gfp) : NULL;
}
EXPORT_SYMBOL(drmm_kmalloc);

/** @brief Release one allocation early without disturbing other cleanup actions. */
void drmm_kfree(struct drm_device *dev, void *data)
{
    struct device *owner = drm_resource_owner(dev);
    if (owner) devm_kfree(owner, data);
}
EXPORT_SYMBOL(drmm_kfree);

/** @brief Copy a terminated string into DRM-owned storage, or return NULL. */
char *drmm_kstrdup(struct drm_device *dev, const char *s, gfp_t gfp)
{
    if (!s) return NULL;
    size_t n = 0;
    while (s[n]) ++n;
    char *copy = drmm_kmalloc(dev, n + 1, gfp);
    if (copy) __builtin_memcpy(copy, s, n + 1);
    return copy;
}
EXPORT_SYMBOL(drmm_kstrdup);
