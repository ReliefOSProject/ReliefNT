/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <drm/drm_fb_helper.h>
#include <drm/drm_fbdev_shmem.h>
#include "../../drivers/gpu/drm/virtio/kms.h"

static struct drm_device device;
static struct drm_fb_helper *console;
static struct drm_gem_object object;
static struct virtio_gpu_rect uploaded;
static unsigned flushes, frees;
static bool fail_init, fail_flush;

void *kernel_malloc(size_t size) { return calloc(1, size); }
void kernel_free(void *ptr) { ++frees; free(ptr); }

void drm_fb_helper_prepare(struct drm_device *dev, struct drm_fb_helper *helper,
                          unsigned int bpp, const struct drm_fb_helper_funcs *funcs)
{
    assert(dev == &device && bpp == 32 && funcs->fb_dirty);
    helper->dev = dev;
    helper->funcs = funcs;
}

int drm_fb_helper_init(struct drm_device *dev, struct drm_fb_helper *helper)
{
    assert(dev == &device && helper->dev == dev);
    return fail_init ? -ENOMEM : 0;
}

void drm_client_register(struct drm_client_dev *client)
{
    assert(!console);
    console = container_of(client, struct drm_fb_helper, client);
}

struct vg_resource *virtio_gpu_resource(const struct drm_gem_object *bo)
{
    (void)bo;
    abort(); /* One fbdev clip requires no split policy or GPU metadata. */
}

int vg_resource_flush(struct drm_gem_object *bo, struct virtio_gpu_rect rect)
{
    assert(bo == &object);
    uploaded = rect;
    ++flushes;
    return fail_flush ? -EIO : 0;
}

int main(void)
{
    fail_init = true;
    drm_fbdev_shmem_setup(&device, 32);
    assert(!console && frees == 1);
    fail_init = false;
    drm_fbdev_shmem_setup(&device, 32);
    assert(console && frees == 1);

    struct drm_framebuffer_funcs ops = { .dirty = vg_dirty_fb };
    struct drm_framebuffer screen = { .funcs = &ops, .width = 16, .height = 8,
                                      .obj = { &object } };
    console->fb = &screen;
    struct drm_clip_rect clip = { 4, 3, 6, 5 };
    assert(!console->funcs->fb_dirty(console, &clip) && flushes == 1);
    assert(uploaded.x == 4 && uploaded.y == 3 && uploaded.width == 2 && uploaded.height == 2);
    struct drm_clip_rect full = { 0, 0, 16, 8 };
    fail_flush = true;
    assert(console->funcs->fb_dirty(console, &full) == -EIO && flushes == 2);
    fail_flush = false;
    assert(!console->funcs->fb_dirty(console, &full) && flushes == 3);
    assert(!uploaded.x && !uploaded.y && uploaded.width == 16 && uploaded.height == 8);
    ops.dirty = NULL;
    assert(!console->funcs->fb_dirty(console, &clip) && flushes == 3);
    kernel_free(console);
    puts("PASS VirtIO DRM fbdev setup and damage forwarding through the native framebuffer");
}
