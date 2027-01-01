/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/uaccess.h>
#include "../../drivers/gpu/drm/virtio/kms.h"

static struct vg_resource resource;
static struct drm_gem_object object;
static const struct drm_framebuffer_funcs fb_ops = {.dirty = vg_dirty_fb};
static struct drm_framebuffer screen = {.width = 1280, .height = 800, .obj = {&object},
                                        .funcs = &fb_ops, .base = {.id = 1}};
static const struct drm_driver driver = {.driver_features = DRIVER_MODESET};
static struct drm_device dev = {.driver = &driver, .driver_features = DRIVER_MODESET};
static struct drm_file owner;
static struct virtio_gpu_rect submitted[8];
static unsigned submits, fail_at, refs, imports;

void *kernel_malloc(size_t size) { return calloc(1, size); }
void kernel_free(void *ptr) { free(ptr); }

unsigned long copy_from_user(void *dst, const void *src, unsigned long bytes)
{
    ++imports;
    if (src == (void *)1) return bytes;
    memcpy(dst, src, bytes);
    return 0;
}

struct drm_mode_object *drm_mode_object_find(struct drm_device *device, struct drm_file *file,
                                             uint32_t id, uint32_t type)
{
    assert(device == &dev && file == &owner && type == DRM_MODE_OBJECT_FB);
    if (id != screen.base.id) return NULL;
    ++refs;
    return &screen.base;
}

void drm_mode_object_put(struct drm_mode_object *obj)
{
    assert(obj == &screen.base && refs == 1);
    --refs;
}

struct vg_resource *virtio_gpu_resource(const struct drm_gem_object *bo)
{ assert(bo == &object); return &resource; }
int vg_resource_flush(struct drm_gem_object *bo, struct virtio_gpu_rect rect)
{
    assert(bo == &object && refs == 1 && submits < sizeof(submitted) / sizeof(submitted[0]));
    submitted[submits++] = rect;
    return submits == fail_at ? -EIO : 0;
}

static int submit(struct drm_clip_rect *clips, unsigned count)
{
    struct drm_mode_fb_dirty_cmd request = {.fb_id = screen.base.id, .num_clips = count,
                                            .clips_ptr = (uintptr_t)clips};
    submits = imports = 0;
    int result = drm_mode_dirtyfb_ioctl(&dev, &request, &owner);
    assert(!refs);
    return result;
}

static void expect(unsigned index, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    assert(index < submits);
    const struct virtio_gpu_rect *r = &submitted[index];
    assert(r->x == x && r->y == y && r->width == w && r->height == h);
}

int main(void)
{
    struct drm_clip_rect sparse[] = {{32,40,64,64}, {1216,736,1248,760}};
    assert(!submit(sparse, 2));
    if (submits != 2) fprintf(stderr, "sparse update submitted %u rectangle(s), expected 2\n", submits);
    assert(submits == 2 && imports == 1);
    expect(0, 32, 40, 32, 24);
    expect(1, 1216, 736, 32, 24);

    struct drm_clip_rect nearby[] = {{32,40,64,64}, {68,40,100,64}};
    assert(!submit(nearby, 2) && submits == 1);
    expect(0, 32, 40, 68, 24);
    struct drm_clip_rect overlap[] = {{32,40,64,64}, {33,41,63,63}, {1216,736,1248,760}};
    assert(!submit(overlap, 3) && submits == 1);
    expect(0, 32, 40, 1216, 720);

    struct drm_clip_rect many[] = {{32,40,64,64}, {1216,736,1248,760},
                                  {200,200,201,201}, {400,400,401,401}, {600,600,601,601}};
    assert(!submit(many, 5) && submits == 1);
    expect(0, 32, 40, 1216, 720);
    many[4].x2 = 1281;
    assert(submit(many, 5) == -EINVAL && !submits);
    assert(submit(NULL, 2) == -EINVAL && !submits && !imports);
    assert(submit((void *)1, 2) == -EFAULT && !submits && imports == 1);

    resource.virgl = true;
    assert(!submit(sparse, 2) && submits == 1);
    expect(0, 32, 40, 1216, 720);
    resource.virgl = false;
    fail_at = 1;
    assert(submit(sparse, 2) == -EIO && submits == 1);
    fail_at = 0;
    assert(!submit(NULL, 0) && submits == 1);
    expect(0, 0, 0, 1280, 800);
    puts("VirtIO DIRTYFB: sparse uploads, coalescing, validation and error propagation passed");
    return 0;
}
