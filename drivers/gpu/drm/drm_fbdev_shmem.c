/* SPDX-License-Identifier: Apache-2.0 */
#include <drm/drm_fb_helper.h>
#include <drm/drm_fbdev_shmem.h>
#include <linux/fb.h>
#include <linux/slab.h>
#include <linux/export.h>
#include <drm/drm_framebuffer.h>

static int fbdev_shmem_dirty(struct drm_fb_helper *helper, struct drm_clip_rect *clip)
{
    struct drm_framebuffer *fb = helper->fb;
    if (!fb->funcs->dirty) return 0;
    return fb->funcs->dirty(fb, NULL, 0, 0, clip, 1);
}

static const struct drm_fb_helper_funcs shmem_funcs = { .fb_dirty = fbdev_shmem_dirty };

void drm_fbdev_shmem_setup(struct drm_device *dev, unsigned int preferred_bpp)
{
    struct drm_fb_helper *helper = kzalloc(sizeof(*helper), GFP_KERNEL);
    if (!helper) return;
    drm_fb_helper_prepare(dev, helper, preferred_bpp, &shmem_funcs);
    if (drm_fb_helper_init(dev, helper)) {
        kfree(helper);
        return;
    }
    drm_client_register(&helper->client);
}
EXPORT_SYMBOL(drm_fbdev_shmem_setup);
