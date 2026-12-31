/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../../drivers/gpu/drm/vmwgfx/exec.h"
#include "../../drivers/gpu/drm/vmwgfx/vmwgfx_bo.h"
#include <linux/fcntl.h>
#include <linux/sync_file.h>
#include <reliefnt/heap.h>
#include <reliefnt/syscall_internal.h>

#define REPLY_ADDRESS 0x4000u
#define COMMAND_ADDRESS 0x8000u
#define FENCE_HANDLE 13u
#define FENCE_FD 7

struct svga_device svga;
static struct vmw_bo bo = {.base = {.refcount = KREF_INIT(1), .resv = &bo.base._resv}};
static struct dma_fence sync;
static struct dma_fence *published_fence;
static struct file sync_description;
static struct sync_file sync_handle;
struct ww_class reservation_ww_class;
static unsigned int heap_live;
static int sync_status;
static struct svga_fence fence;
static struct drm_file file;
static struct task_struct task;
static uint32_t sent, completed;
static unsigned waits, copyouts;
static bool handle_live, fd_reserved, sync_file_live, timeout;
static const uint32_t command[] = {SVGA_3D_CMD_NOP, 0};

void *kernel_malloc(size_t bytes)
{
    void *ptr = malloc(bytes);
    assert(ptr);
    ++heap_live;
    return ptr;
}
void kernel_free(void *ptr)
{
    if (ptr) {
        assert(heap_live);
        --heap_live;
        free(ptr);
    }
}
uint64_t time_ticks(void) { return 0; }
void sched_sleep_current_until(uint64_t tick) { (void)tick; abort(); }
struct task_struct *sched_current_task(void) { return &task; }

size_t fault_in_safe_writeable(const char *address, size_t bytes)
{
    assert((uintptr_t)address == REPLY_ADDRESS && bytes == sizeof(struct drm_vmw_fence_rep));
    return 0;
}

unsigned long copy_from_user(void *dst, const void *address, unsigned long bytes)
{
    assert((uintptr_t)address == COMMAND_ADDRESS && bytes == sizeof(command));
    __builtin_memcpy(dst, command, bytes);
    return 0;
}

unsigned long copy_to_user(void *address, const void *data, unsigned long bytes)
{
    const struct drm_vmw_fence_rep *rep = data;
    assert(!fault_in_safe_writeable(address, bytes) && sent > completed);
    assert(rep->handle == FENCE_HANDLE && rep->seqno == sent && rep->fd == FENCE_FD);
    assert(fd_reserved && sync_file_live && handle_live && fence.object.references == 2);
    assert(!bo.base._resv.lock.ctx && published_fence == &sync);
    ++copyouts;
    return bytes;
}

struct svga_object *svga_object_create(struct drm_file *owner, enum svga_object_type type, size_t size)
{
    assert(owner == &file && type == SVGA_FENCE && size == sizeof(fence));
    assert(!handle_live && !fence.object.references);
    handle_live = true;
    fence = (struct svga_fence){.object = {.type = type, .handle = FENCE_HANDLE, .references = 1}};
    return &fence.object;
}
void svga_object_get(struct svga_object *object) { assert(object == &fence.object); ++object->references; }
void svga_object_put(struct svga_object *object) { assert(object == &fence.object && object->references); --object->references; }
int svga_object_unref(struct drm_file *owner, enum svga_object_type type, uint32_t handle)
{
    assert(owner == &file && type == SVGA_FENCE && handle == FENCE_HANDLE && handle_live);
    handle_live = false;
    svga_object_put(&fence.object);
    return 0;
}
struct svga_object *svga_object_lookup(const struct drm_file *owner, enum svga_object_type type,
                                       uint32_t handle)
{ (void)owner; (void)type; (void)handle; abort(); }
void svga_fence_fill(const struct svga_fence *f, struct drm_vmw_fence_rep *rep)
{
    *rep = (struct drm_vmw_fence_rep){.handle = f->object.handle, .seqno = f->sequence};
}

struct dma_fence *vmw_fence_create(u64 context, u64 seqno)
{
    assert(!kref_read(&sync.refcount) && !published_fence);
    sync = (struct dma_fence){.context = context, .seqno = seqno, .refcount = KREF_INIT(1)};
    sync_status = 0;
    return &sync;
}
void dma_fence_release(struct kref *ref) { assert(ref == &sync.refcount && sync_status); }
int dma_fence_signal(struct dma_fence *f)
{
    assert(f == &sync && kref_read(&f->refcount) && !sync_status);
    sync_status = f->error ? f->error : 1;
    return 0;
}
struct dma_fence *sync_file_get_fence(int fd) { (void)fd; abort(); }
long dma_fence_wait_timeout(struct dma_fence *f, bool intr, long limit)
{ (void)f; (void)intr; (void)limit; abort(); }

int get_unused_fd_flags(unsigned int flags)
{
    assert(flags == O_CLOEXEC && !fd_reserved);
    fd_reserved = true;
    return FENCE_FD;
}
struct sync_file *sync_file_create(struct dma_fence *f)
{
    assert(fd_reserved && f == &sync && !sync_file_live);
    sync_file_live = true;
    sync_handle = (struct sync_file){.file = &sync_description, .fence = dma_fence_get(f)};
    return &sync_handle;
}
void fput(struct file *description)
{
    assert(description == &sync_description && sync_file_live);
    sync_file_live = false;
    dma_fence_put(sync_handle.fence);
    sync_handle.fence = NULL;
}
void put_unused_fd(unsigned int fd)
{
    assert(fd == FENCE_FD && fd_reserved && !sync_file_live);
    fd_reserved = false;
}
void fd_install(unsigned int fd, struct file *description)
{ (void)fd; (void)description; abort(); }

void drm_gem_object_free(struct kref *ref) { (void)ref; abort(); }
struct drm_gem_object *drm_gem_object_lookup(struct drm_file *owner, uint32_t handle)
{ (void)owner; (void)handle; abort(); }
int ww_mutex_trylock(struct ww_mutex *lock, struct ww_acquire_ctx *ctx)
{
    assert(lock == &bo.base._resv.lock && !lock->ctx && ctx->task == &task);
    lock->ctx = ctx;
    return 1;
}
void ww_mutex_unlock(struct ww_mutex *lock)
{
    assert(lock == &bo.base._resv.lock && lock->ctx);
    lock->ctx = NULL;
}
int dma_resv_reserve_fences(struct dma_resv *resv, unsigned int count)
{
    assert(resv == bo.base.resv && resv->lock.ctx && count == 1);
    return 0;
}
void dma_resv_add_fence(struct dma_resv *resv, struct dma_fence *f, enum dma_resv_usage usage)
{
    assert(resv == bo.base.resv && resv->lock.ctx && f == &sync && !published_fence);
    assert(usage == DMA_RESV_USAGE_WRITE);
    published_fence = dma_fence_get(f);
}
struct dma_fence *dma_resv_iter_first_unlocked(struct dma_resv_iter *it)
{
    assert(it->obj == bo.base.resv && it->usage == DMA_RESV_USAGE_READ);
    return NULL;
}
struct dma_fence *dma_resv_iter_next_unlocked(struct dma_resv_iter *it)
{ (void)it; abort(); }
void vmw_bo_unmap(struct vmw_bo *buffer) { (void)buffer; abort(); }
bool svga_bo_is_coherent(const struct drm_gem_object *b) { (void)b; return false; }
bool svga_surface_is_coherent(const struct svga_surface *s) { (void)s; abort(); }
int svga_surface_validate_residency(struct svga_surface *s) { (void)s; abort(); }
void svga_surface_set_bo(struct svga_surface *s, struct drm_gem_object *b) { (void)s; (void)b; abort(); }
struct drm_gem_object *svga_region_bo(const struct svga_region *r) { (void)r; abort(); }
uint32_t svga_region_release(struct svga_region *r) { assert(!r); return 0; }
uint32_t svga_dma_retire(uint32_t budget) { (void)budget; return 0; }
uint32_t svga_fence_events_retire(uint32_t budget) { (void)budget; return 0; }

int svga_context_validate_residency(struct svga_context *ctx) { (void)ctx; abort(); }
int svga_context_validate_bindings(struct svga_batch *b, struct svga_context *ctx)
{ (void)b; (void)ctx; abort(); }
int svga_context_prepare(struct svga_batch *b) { assert(!b->dx); return 0; }
void svga_context_finish(struct svga_batch *b, bool commit) { assert(!b->dx && commit); }
void svga_query_finish(const struct svga_batch *b, bool commit) { assert(!b->query_context && commit); }
int svga_validate_legacy(struct svga_batch *b, const struct svga_packet *packet)
{
    /* Stand in for validation of an operand backed by this BO. */
    assert(packet->command == command[0] && !packet->bytes);
    return svga_batch_bo(b, &bo.base, NULL);
}
int svga_validate_dx(struct svga_batch *b, const struct svga_packet *p) { (void)b; (void)p; abort(); }

bool svga_submit_has_context(void) { return false; }
uint32_t svga_submit_limit(void) { return SVGA_PAGE_SIZE; }
int svga_submit_stage(uint32_t bytes, uint32_t preserve, void **out)
{ (void)bytes; (void)preserve; (void)out; abort(); }
int svga_submit_staged(uint32_t bytes, uint32_t ctx, uint32_t *out)
{ (void)bytes; (void)ctx; (void)out; abort(); }
int svga_submit_commands(const void *data, uint32_t bytes, uint32_t ctx, uint32_t *out)
{
    assert(ctx == SVGA3D_INVALID_ID && bytes == sizeof(command));
    assert(!__builtin_memcmp(data, command, bytes) && bo.base._resv.lock.ctx);
    *out = ++sent;
    return 0;
}
int svga_submit_poll(uint32_t value) { return value <= completed ? 1 : svga.fifo.fault ? -EIO : 0; }
int svga_submit_wait(uint32_t value)
{
    assert(value == sent && !fd_reserved && !sync_file_live && !handle_live && !bo.base._resv.lock.ctx);
    ++waits;
    if (timeout) {
        svga.fifo.fault = true;
        return -ETIMEDOUT;
    }
    completed = value;
    return 0;
}

static void test_reply_fault(bool stall)
{
    timeout = stall;
    uint32_t before = sent;
    const struct drm_vmw_execbuf_arg args = {
        .commands = COMMAND_ADDRESS, .command_size = sizeof(command),
        .version = DRM_VMW_EXECBUF_VERSION, .context_handle = SVGA3D_INVALID_ID,
        .fence_rep = REPLY_ADDRESS, .flags = DRM_VMW_EXECBUF_FLAG_EXPORT_FENCE_FD,
    };
    assert(svga_execbuf(&task, &file, &args) == -EFAULT);
    assert(sent == before + 1 && waits == sent && copyouts == sent);
    assert(!fd_reserved && !sync_file_live && !handle_live);
    assert(fence.status == (stall ? -EIO : 1) && sync_status == fence.status);
    assert(!fence.object.references && kref_read(&sync.refcount) == 1);
    dma_fence_put(published_fence);
    published_fence = NULL;
    assert(!kref_read(&sync.refcount) && !bo.base._resv.lock.ctx);
    assert(kref_read(&bo.base.refcount) == 1u + stall);
    assert(heap_live == (stall ? 4u : 1u));
    if (stall)
        assert(svga_execbuf(&task, &file, &args) == -EIO && sent == before + 1);
}

int main(void)
{
    test_reply_fault(false);
    test_reply_fault(true);
    svga_execbuf_fini();
    assert(heap_live == 3 && kref_read(&bo.base.refcount) == 2);
    puts("PASS SVGA execbuf late reply fault: completion and timeout retain only DMA ownership");
}
