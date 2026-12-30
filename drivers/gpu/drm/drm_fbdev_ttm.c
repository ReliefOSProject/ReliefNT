/* SPDX-License-Identifier: Apache-2.0 */
#include <drm/drm_fb_helper.h>
#include <drm/drm_fbdev_ttm.h>
#include <linux/fb.h>
#include <linux/slab.h>
#include <linux/export.h>
#include <drm/drm_gem_ttm_helper.h>

static int fbdev_ttm_probe(struct drm_fb_helper *helper, struct drm_fb_helper_surface_size *sizes)
{
    (void)sizes;
    struct ttm_buffer_object *bo = drm_gem_ttm_of_gem(helper->buffer->gem);
    helper->info->fix.smem_start = bo->resource->bus.offset;
    return 0;
}

static const struct drm_fb_helper_funcs ttm_funcs = { .fb_probe = fbdev_ttm_probe };

void drm_fbdev_ttm_setup(struct drm_device *dev, unsigned int preferred_bpp)
{
    struct drm_fb_helper *helper = kzalloc(sizeof(*helper), GFP_KERNEL);
    if (!helper) return;
    drm_fb_helper_prepare(dev, helper, preferred_bpp, &ttm_funcs);
    if (drm_fb_helper_init(dev, helper)) {
        kfree(helper);
        return;
    }
    drm_client_register(&helper->client);
}
EXPORT_SYMBOL(drm_fbdev_ttm_setup);
