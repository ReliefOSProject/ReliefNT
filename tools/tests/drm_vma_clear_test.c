/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <drm/drm_device.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <linux/fs.h>
#include <linux/mm.h>
#include "../../drivers/gpu/drm/drm_internal.h"

static unsigned freed;
static bool reject_mmap;
static unsigned created_fbs;

void *kernel_malloc(size_t size) { return calloc(1, size); }
void kernel_free(void *ptr) { free(ptr); }

void mutex_lock(struct mutex *lock)
{
    assert(!atomic_long_read(&lock->owner));
    atomic_long_set(&lock->owner, 1);
}

void mutex_unlock(struct mutex *lock)
{
    assert(atomic_long_read(&lock->owner) == 1);
    atomic_long_set(&lock->owner, 0);
}

static void free_object(struct drm_gem_object *obj)
{
    drm_gem_free_mmap_offset(obj);
    ++freed;
}

static int mmap_object(struct drm_gem_object *obj, struct vm_area_struct *vma)
{
    assert(vma->vm_private_data == obj);
    return reject_mmap ? -EIO : 0;
}

static int open_object(struct drm_gem_object *obj, struct drm_file *file)
{
    assert(obj->handle_count > 0);
    return file->authenticated ? 0 : -EIO;
}

static const struct vm_operations_struct gem_vm_ops = {
    .open = drm_gem_vm_open,
    .close = drm_gem_vm_close,
};

static const struct drm_gem_object_funcs gem_funcs = {
    .free = free_object,
    .open = open_object,
    .mmap = mmap_object,
    .vm_ops = &gem_vm_ops,
};

static void test_gem_lifetime(void)
{
    struct drm_vma_offset_manager manager;
    drm_vma_offset_manager_init(&manager, DRM_FILE_PAGE_OFFSET_START, 16);
    struct drm_device dev = { .vma_offset_manager = &manager };
    struct drm_minor minor = { .dev = &dev };
    struct drm_file owner = { .minor = &minor, .authenticated = true };
    struct drm_file other = { .minor = &minor };
    struct drm_gem_object obj = { .dev = &dev, .size = 2 * PAGE_SIZE, .funcs = &gem_funcs };
    idr_init(&dev.object_name_idr);
    idr_init(&owner.object_idr);
    idr_init(&other.object_idr);
    spin_lock_init(&owner.table_lock);
    spin_lock_init(&other.table_lock);
    drm_vma_node_reset(&obj.vma_node);
    kref_init(&obj.refcount);

    u32 first, second;
    assert(drm_gem_handle_create(&other, &obj, &first) == -EIO);
    assert(!obj.handle_count && !other.object_idr.count);
    assert(!drm_vma_node_is_allowed(&obj.vma_node, &other));
    assert(!drm_gem_handle_create(&owner, &obj, &first));
    assert(!drm_gem_handle_create(&owner, &obj, &second) && first != second);
    assert(obj.handle_count == 2 && refcount_read(&obj.refcount.refcount) == 2);
    struct drm_gem_object *looked_up = drm_gem_object_lookup(&owner, first);
    assert(looked_up == &obj);
    drm_gem_object_put(looked_up);
    assert(!drm_gem_object_lookup(&other, first));

    u64 offset;
    assert(!drm_gem_dumb_map_offset(&owner, &dev, first, &offset));
    struct file filp = { .private_data = &other, .f_mode = FMODE_READ | FMODE_WRITE };
    struct vm_area_struct vma = {
        .vm_file = &filp, .vm_start = PAGE_SIZE, .vm_end = 3 * PAGE_SIZE,
        .vm_pgoff = offset >> PAGE_SHIFT, .vm_flags = VM_READ | VM_MAYSHARE | VM_MAYEXEC,
    };
    assert(drm_gem_mmap(&filp, &vma) == -EACCES);
    filp.private_data = &owner;
    vma.vm_flags |= VM_EXEC;
    assert(drm_gem_mmap(&filp, &vma) == -EACCES);
    vma.vm_flags = VM_READ | VM_MAYEXEC;
    assert(drm_gem_mmap(&filp, &vma) == -EINVAL);
    vma.vm_flags = VM_READ | VM_WRITE | VM_MAYWRITE | VM_MAYSHARE | VM_MAYEXEC;
    filp.f_mode = FMODE_READ;
    assert(drm_gem_mmap(&filp, &vma) == -EACCES);
    vma.vm_flags &= ~VM_WRITE;
    ++vma.vm_pgoff;
    assert(drm_gem_mmap(&filp, &vma) == -EINVAL);
    --vma.vm_pgoff;
    reject_mmap = true;
    assert(drm_gem_mmap(&filp, &vma) == -EIO);
    assert(!vma.vm_private_data && !vma.vm_ops && refcount_read(&obj.refcount.refcount) == 2);
    reject_mmap = false;
    assert(!drm_gem_mmap(&filp, &vma) && vma.vm_ops == &gem_vm_ops);
    assert(!(vma.vm_flags & (VM_MAYWRITE | VM_MAYEXEC)));

    assert(!drm_gem_handle_delete(&owner, first));
    assert(drm_vma_node_is_allowed(&obj.vma_node, &owner));
    assert(!drm_gem_handle_delete(&owner, second));
    assert(!drm_vma_node_is_allowed(&obj.vma_node, &owner));
    drm_gem_object_put(&obj);
    assert(!freed && vma.vm_private_data == &obj);
    struct vm_area_struct clone = vma;
    clone.vm_ops->open(&clone);
    vma.vm_ops->close(&vma);
    assert(!freed);
    clone.vm_ops->close(&clone);
    assert(freed == 1 && !drm_mm_node_allocated(&obj.vma_node.vm_node));

    idr_destroy(&owner.object_idr);
    idr_destroy(&other.object_idr);
    idr_destroy(&dev.object_name_idr);
    drm_vma_offset_manager_destroy(&manager);
    puts("PASS DRM GEM handle rollback, file grants, mapping permissions and final VMA release");
}

static void test_magic(void)
{
    struct drm_device dev = {0};
    struct drm_master master = {0}, unrelated = {0};
    struct drm_file client = { .master = &master }, peer = { .master = &master };
    struct drm_file renderer = { .master = &unrelated };
    struct drm_auth token = {0}, second = {0};
    idr_init_base(&master.magic_map, 1);
    idr_init_base(&unrelated.magic_map, 1);

    assert(!drm_getmagic(&dev, &token, &client) && token.magic == client.magic);
    assert(token.magic && !client.authenticated);
    assert(drm_authmagic(&dev, &token, &renderer) == -EINVAL);
    assert(!drm_authmagic(&dev, &token, &peer) && client.authenticated);
    assert(drm_authmagic(&dev, &token, &peer) == -EINVAL);
    assert(!drm_getmagic(&dev, &second, &peer) && second.magic != token.magic);
    assert(!drm_getmagic(&dev, &second, &client) && second.magic == token.magic);

    idr_destroy(&unrelated.magic_map);
    idr_destroy(&master.magic_map);
    puts("PASS DRM magic isolation, authentication and reserved token lifetime");
}

static struct drm_framebuffer *create_fb(struct drm_device *dev, struct drm_file *file,
                                         const struct drm_mode_fb_cmd2 *cmd)
{
    static struct drm_framebuffer fb;
    (void)file;
    ++created_fbs;
    drm_helper_mode_fill_fb_struct(dev, &fb, cmd);
    return &fb;
}

static void test_fb_create(void)
{
    static const struct drm_mode_config_funcs funcs = { .fb_create = create_fb };
    struct drm_device dev = { .mode_config = { .funcs = &funcs, .max_width = 4096,
                                              .max_height = 4096 } };
    struct drm_mode_fb_cmd2 cmd = { .width = 640, .height = 480, .pitches = { 2560 },
                                   .pixel_format = DRM_FORMAT_XRGB8888, .handles = { 1 } };

    cmd.width = 0;
    assert(PTR_ERR(drm_internal_framebuffer_create(&dev, &cmd, NULL)) == -EINVAL);
    cmd.width = 640;
    --cmd.pitches[0];
    assert(PTR_ERR(drm_internal_framebuffer_create(&dev, &cmd, NULL)) == -EINVAL);
    cmd.pitches[0] = UINT32_MAX;
    assert(PTR_ERR(drm_internal_framebuffer_create(&dev, &cmd, NULL)) == -ERANGE);
    cmd.pitches[0] = 2560;
    cmd.modifier[0] = 1;
    assert(PTR_ERR(drm_internal_framebuffer_create(&dev, &cmd, NULL)) == -EINVAL);
    assert(!created_fbs);
    cmd.modifier[0] = 0;
    struct drm_framebuffer *fb = drm_internal_framebuffer_create(&dev, &cmd, NULL);
    assert(!IS_ERR(fb) && created_fbs == 1 && fb->pitches[0] == 2560 && fb->format->cpp[0] == 4);
    assert(!drm_framebuffer_check_src_coords(0, 0, 640u << 16, 480u << 16, fb));
    assert(drm_framebuffer_check_src_coords(1, 0, 640u << 16, 480u << 16, fb) == -ENOSPC);
    puts("PASS DRM framebuffer layout and fractional scanout bounds");
}

int main(void)
{
    test_gem_lifetime();
    test_magic();
    test_fb_create();
}
