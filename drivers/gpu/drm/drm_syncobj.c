/* SPDX-License-Identifier: Apache-2.0 */
#include <asm/current.h>
#include "drm_internal.h"
#include <linux/anon_inodes.h>
#include <linux/sync_file.h>
#include <linux/dma-fence-unwrap.h>
#include "sync.h"
#include <linux/err.h>
#include <linux/eventfd.h>
#include <linux/export.h>
#include <linux/slab.h>
#include <linux/futex.h>
#include <reliefnt/sched.h>
#include <reliefnt/syscall_internal.h>
#include <reliefnt/usercopy.h>

/* The descriptor execution transaction serializes IDR operations. Fence
 * replacement can also come from a completion path, so it has its own lock. */
struct syncobj_wait_entry {
    struct list_head node;
    struct drm_syncobj *obj;
    struct dma_fence *fence;
    struct dma_fence_chain *chain;
    u64 point;
};

struct syncobj_wait {
    struct drm_file *file;
    struct drm_syncobj_wait args;
    struct syncobj_wait_entry entries[];
};

struct syncobj_event {
    struct list_head node;
    struct dma_fence_cb cb;
    struct dma_fence *fence;
    struct eventfd_ctx *ctx;
    u64 point;
    bool available;
};

/** @brief Return a retained point or NULL if it has not been submitted. Object lock held. */
static struct dma_fence *point_fence(struct drm_syncobj *obj, u64 point)
{
    struct dma_fence *fence = dma_fence_get(obj->fence);
    if (!fence) return NULL;
    if (dma_fence_chain_find_seqno(&fence, point)) {
        dma_fence_put(fence);
        return NULL;
    }
    return fence ? fence : dma_fence_get_stub();
}

static void release_event(struct syncobj_event *event)
{
    eventfd_ctx_put(event->ctx);
    dma_fence_put(event->fence);
    kfree(event);
}

static void notify_event(struct dma_fence *fence, struct dma_fence_cb *cb)
{
    (void)fence;
    struct syncobj_event *event = container_of(cb, struct syncobj_event, cb);
    eventfd_signal(event->ctx);
    release_event(event);
}

/** @brief Transfer ownership to the fence callback or notify immediately. */
static void arm_event(struct syncobj_event *event)
{
    if (event->available || dma_fence_add_callback(event->fence, &event->cb, notify_event))
        notify_event(event->fence, &event->cb);
}

static int register_event(struct drm_file *file, const struct drm_syncobj_eventfd *arg)
{
    if (arg->pad || (arg->flags & ~DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE)) return -EINVAL;
    struct drm_syncobj *obj = drm_syncobj_find(file, arg->handle);
    if (!obj) return -ENOENT;
    struct eventfd_ctx *ctx = eventfd_ctx_fdget(arg->fd);
    if (IS_ERR(ctx)) {
        drm_syncobj_put(obj);
        return PTR_ERR(ctx);
    }
    struct syncobj_event *event = kzalloc(sizeof(*event), GFP_KERNEL);
    if (!event) {
        eventfd_ctx_put(ctx);
        drm_syncobj_put(obj);
        return -ENOMEM;
    }
    event->ctx = ctx;
    event->point = arg->point;
    event->available = arg->flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE;
    unsigned long flags;
    spin_lock_irqsave(&obj->lock, flags);
    event->fence = point_fence(obj, event->point);
    bool ready = event->fence != NULL;
    if (!ready) list_add_tail(&event->node, &obj->ev_fd_list);
    spin_unlock_irqrestore(&obj->lock, flags);
    if (ready) arm_event(event);
    drm_syncobj_put(obj);
    return 0;
}

/** @brief Allocate a binary sync object with an optional initial fence.
 * @return Zero and one owned reference, or negative errno without publication.
 */
int drm_syncobj_create(struct drm_syncobj **out, uint32_t flags, struct dma_fence *fence)
{
    if (flags & ~DRM_SYNCOBJ_CREATE_SIGNALED) return -EINVAL;
    struct drm_syncobj *obj = kzalloc(sizeof(*obj), GFP_KERNEL);
    if (!obj) return -ENOMEM;
    kref_init(&obj->refcount);
    spin_lock_init(&obj->lock);
    INIT_LIST_HEAD(&obj->cb_list);
    INIT_LIST_HEAD(&obj->ev_fd_list);
    obj->fence = dma_fence_get(fence);
    if (!fence && (flags & DRM_SYNCOBJ_CREATE_SIGNALED)) {
        obj->fence = dma_fence_get_stub();
    }
    *out = obj;
    return 0;
}
EXPORT_SYMBOL(drm_syncobj_create);

void drm_syncobj_free(struct kref *ref)
{
    struct drm_syncobj *obj = container_of(ref, struct drm_syncobj, refcount);
    while (!list_empty(&obj->ev_fd_list)) {
        struct syncobj_event *event = list_first_entry(&obj->ev_fd_list, struct syncobj_event, node);
        list_del(&event->node);
        release_event(event);
    }
    dma_fence_put(obj->fence);
    kfree(obj);
}
EXPORT_SYMBOL(drm_syncobj_free);

/** @brief Replace a binary payload or append a timeline point under one lock.
 * Latch the first matching submission even if reset wins the race with wakeup.
 * Event callbacks never run under the sync object lock.
 */
static void publish_fence(struct drm_syncobj *obj, struct dma_fence_chain *chain,
                          struct dma_fence *fence, u64 point)
{
    LIST_HEAD(events);
    unsigned long flags;
    spin_lock_irqsave(&obj->lock, flags);
    struct dma_fence *old = obj->fence;
    if (chain) {
        dma_fence_chain_init(chain, old, dma_fence_get(fence), point);
        obj->fence = &chain->base;
        dma_fence_get(obj->fence);
    } else {
        obj->fence = dma_fence_get(fence);
    }
    if (fence) {
        struct syncobj_wait_entry *e, *next;
        list_for_each_entry_safe(e, next, &obj->cb_list, node) {
            e->fence = point_fence(obj, e->point);
            if (e->fence) list_del_init(&e->node);
        }
        struct syncobj_event *event, *tmp;
        list_for_each_entry_safe(event, tmp, &obj->ev_fd_list, node) {
            event->fence = point_fence(obj, event->point);
            if (event->fence) list_move_tail(&event->node, &events);
        }
    }
    spin_unlock_irqrestore(&obj->lock, flags);
    if (chain) {
        /* The old head was moved to chain->prev. Prune completed history
         * using the extra head reference acquired before dropping the lock. */
        dma_fence_put(dma_fence_chain_walk(&chain->base));
    } else {
        dma_fence_put(old);
    }
    while (!list_empty(&events)) {
        struct syncobj_event *event = list_first_entry(&events, struct syncobj_event, node);
        list_del(&event->node);
        arm_event(event);
    }
}

void drm_syncobj_replace_fence(struct drm_syncobj *obj, struct dma_fence *fence)
{
    publish_fence(obj, NULL, fence, 0);
}
EXPORT_SYMBOL(drm_syncobj_replace_fence);

void drm_syncobj_add_point(struct drm_syncobj *obj, struct dma_fence_chain *chain,
                           struct dma_fence *fence, u64 point)
{
    publish_fence(obj, chain, fence, point);
}
EXPORT_SYMBOL(drm_syncobj_add_point);

struct drm_syncobj *drm_syncobj_find(struct drm_file *file, u32 handle)
{
    struct drm_syncobj *obj = idr_find(&file->syncobj_idr, handle);
    if (obj) drm_syncobj_get(obj);
    return obj;
}
EXPORT_SYMBOL(drm_syncobj_find);

int drm_syncobj_get_handle(struct drm_file *file, struct drm_syncobj *obj, u32 *handle)
{
    int id = idr_alloc(&file->syncobj_idr, obj, 1, 0, GFP_KERNEL);
    if (id < 0) return id;
    drm_syncobj_get(obj);
    *handle = id;
    return 0;
}
EXPORT_SYMBOL(drm_syncobj_get_handle);

int drm_syncobj_destroy(struct drm_file *file, uint32_t handle)
{
    struct drm_syncobj *obj = idr_remove(&file->syncobj_idr, handle);
    if (!obj) return -EINVAL;
    drm_syncobj_put(obj);
    return 0;
}

void drm_syncobj_release(struct drm_file *file)
{
    struct drm_syncobj *obj;
    int id;
    idr_for_each_entry(&file->syncobj_idr, obj, id)
        drm_syncobj_put(obj);
    idr_destroy(&file->syncobj_idr);
}

struct point_wait {
    struct drm_file *file;
    struct syncobj_wait_entry entry;
    struct drm_syncobj *dst;
    u64 dst_point;
    ktime_t deadline;
};

static void release_point_wait(void *state)
{
    struct point_wait *wait = state;
    struct syncobj_wait_entry *e = &wait->entry;
    unsigned long flags;
    spin_lock_irqsave(&e->obj->lock, flags);
    list_del_init(&e->node);
    spin_unlock_irqrestore(&e->obj->lock, flags);
    dma_fence_put(e->fence);
    drm_syncobj_put(e->obj);
    if (wait->dst) drm_syncobj_put(wait->dst);
    kfree(wait);
}

/** @brief Retain the source and optional transfer destination through syscall replay.
 * The five-second limit matches the driver's WAIT_FOR_SUBMIT lookup, which has
 * a separate deadline from the explicit syncobj wait ioctls.
 */
static int find_point(struct task_struct *task, struct drm_file *file, u32 handle, u64 point,
                      u64 flags, struct dma_fence **fence, struct drm_syncobj_transfer *arg,
                      struct drm_syncobj **target)
{
    struct point_wait *wait = task ? task->syscall_file_state : NULL;
    unsigned long irq;
    *fence = NULL;
    if (wait) {
        if (task->syscall_file_state_release != release_point_wait ||
            wait->file != file || !!arg != !!wait->dst) return -EINVAL;
    } else {
        if (flags & ~DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT) return -EINVAL;
        struct drm_syncobj *dst = arg ? drm_syncobj_find(file, arg->dst_handle) : NULL;
        if (arg && !dst) return -ENOENT;
        struct drm_syncobj *obj = drm_syncobj_find(file, handle);
        if (!obj) {
            if (dst) drm_syncobj_put(dst);
            return -ENOENT;
        }
        spin_lock_irqsave(&obj->lock, irq);
        *fence = point_fence(obj, point);
        spin_unlock_irqrestore(&obj->lock, irq);
        if (*fence) {
            if (target) *target = dst;
            drm_syncobj_put(obj);
            return 0;
        }
        int error = -EINVAL;
        if (task && (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT)) {
            wait = kzalloc(sizeof(*wait), GFP_KERNEL);
            error = -ENOMEM;
        }
        if (!wait) {
            drm_syncobj_put(obj);
            if (dst) drm_syncobj_put(dst);
            return error;
        }
        *wait = (struct point_wait) {
            .file = file, .dst = dst, .dst_point = arg ? arg->dst_point : 0,
            .entry = {.obj = obj, .point = point}, .deadline = ktime_get() + 5000000000LL,
        };
        INIT_LIST_HEAD(&wait->entry.node);
        spin_lock_irqsave(&obj->lock, irq);
        wait->entry.fence = point_fence(obj, point);
        if (!wait->entry.fence) list_add_tail(&wait->entry.node, &obj->cb_list);
        spin_unlock_irqrestore(&obj->lock, irq);
    }
    spin_lock_irqsave(&wait->entry.obj->lock, irq);
    *fence = dma_fence_get(wait->entry.fence);
    spin_unlock_irqrestore(&wait->entry.obj->lock, irq);
    if (!*fence && ktime_get() < wait->deadline) {
        task->syscall_file_state = wait;
        task->syscall_file_state_release = release_point_wait;
        sched_sleep_current_until(time_ticks() + 1);
        return KERNEL_SYSCALL_BLOCKED;
    }
    if (*fence && arg) {
        arg->dst_point = wait->dst_point;
        *target = wait->dst;
        wait->dst = NULL;
    }
    task->syscall_file_state = NULL;
    task->syscall_file_state_release = NULL;
    release_point_wait(wait);
    return *fence ? 0 : -ETIME;
}

int drm_syncobj_find_fence(struct drm_file *file, u32 handle, u64 point, u64 flags,
                           struct dma_fence **fence)
{
    return find_point(flags ? sched_current_task() : NULL, file, handle, point, flags,
                      fence, NULL, NULL);
}
EXPORT_SYMBOL(drm_syncobj_find_fence);

static int transfer_point(struct task_struct *task, struct drm_file *file, struct drm_syncobj_transfer *arg)
{
    if (arg->pad) return -EINVAL;
    struct drm_syncobj *dst;
    struct dma_fence *fence;
    int ret = find_point(task, file, arg->src_handle, arg->src_point, arg->flags,
                         &fence, arg, &dst);
    if (ret) return ret;
    if (arg->dst_point) {
        struct dma_fence *flat = dma_fence_unwrap_merge(fence);
        if (!flat) ret = -ENOMEM;
        else {
            struct dma_fence_chain *chain = dma_fence_chain_alloc();
            if (chain) drm_syncobj_add_point(dst, chain, flat, arg->dst_point);
            else ret = -ENOMEM;
            dma_fence_put(flat);
        }
    } else {
        drm_syncobj_replace_fence(dst, fence);
    }
    dma_fence_put(fence);
    drm_syncobj_put(dst);
    return ret;
}

static int drm_syncobj_file_release(struct inode *inode, struct file *file)
{
    (void)inode;
    drm_syncobj_put(file->private_data);
    return 0;
}

static const struct file_operations drm_syncobj_file_fops = {
    .release = drm_syncobj_file_release,
};

/** @brief Export the mutable object itself. A sync_file instead snapshots its current fence. */
int drm_syncobj_get_fd(struct drm_syncobj *obj, int *out)
{
    int fd = get_unused_fd_flags(O_CLOEXEC);
    if (fd < 0) return fd;
    struct file *filp = anon_inode_getfile("syncobj_file", &drm_syncobj_file_fops, obj, O_RDONLY);
    if (IS_ERR(filp)) {
        put_unused_fd(fd);
        return PTR_ERR(filp);
    }
    drm_syncobj_get(obj);
    fd_install(fd, filp);
    *out = fd;
    return 0;
}
EXPORT_SYMBOL(drm_syncobj_get_fd);

static struct drm_syncobj *drm_syncobj_from_fd(int fd)
{
    struct file *filp = fget(fd);
    if (!filp) return NULL;
    struct drm_syncobj *obj = NULL;
    if (filp->f_op == &drm_syncobj_file_fops) {
        obj = filp->private_data;
        drm_syncobj_get(obj);
    }
    fput(filp);
    return obj;
}

static int handle_to_fd(struct drm_file *file, struct drm_syncobj_handle *arg)
{
    if (arg->pad || (arg->flags & ~DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE))
        return -EINVAL;
    if (arg->flags) {
        struct dma_fence *fence;
        int rc = drm_syncobj_find_fence(file, arg->handle, 0, 0, &fence);
        if (rc) return rc;
        int fd = get_unused_fd_flags(O_CLOEXEC);
        if (fd < 0) {
            dma_fence_put(fence);
            return fd;
        }
        struct sync_file *sync = sync_file_create(fence);
        dma_fence_put(fence);
        if (!sync) {
            put_unused_fd(fd);
            return -ENOMEM;
        }
        fd_install(fd, sync->file);
        arg->fd = fd;
        return 0;
    }
    struct drm_syncobj *obj = drm_syncobj_find(file, arg->handle);
    if (!obj) return -EINVAL;
    int rc = drm_syncobj_get_fd(obj, &arg->fd);
    drm_syncobj_put(obj);
    return rc;
}

static int fd_to_handle(struct drm_file *file, struct drm_syncobj_handle *arg)
{
    if (arg->pad || (arg->flags & ~DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE))
        return -EINVAL;
    if (arg->flags) {
        struct dma_fence *fence = sync_file_get_fence(arg->fd);
        if (!fence) return -EINVAL;
        struct drm_syncobj *obj = drm_syncobj_find(file, arg->handle);
        if (obj) {
            drm_syncobj_replace_fence(obj, fence);
            drm_syncobj_put(obj);
        }
        dma_fence_put(fence);
        return obj ? 0 : -ENOENT;
    }
    struct drm_syncobj *obj = drm_syncobj_from_fd(arg->fd);
    if (!obj) return -EINVAL;
    int rc = drm_syncobj_get_handle(file, obj, &arg->handle);
    drm_syncobj_put(obj);
    return rc;
}

/** @brief Unregister pending submissions before dropping the retained objects.
 * Called on normal return, failed lookup, interruption, syscall replacement and exit.
 */
static void release_wait(void *state)
{
    struct syncobj_wait *wait = state;
    for (unsigned i = 0; i < wait->args.count_handles; ++i) {
        struct syncobj_wait_entry *e = &wait->entries[i];
        if (!e->obj) break;
        unsigned long flags;
        spin_lock_irqsave(&e->obj->lock, flags);
        list_del_init(&e->node);
        spin_unlock_irqrestore(&e->obj->lock, flags);
        dma_fence_put(e->fence);
        dma_fence_chain_free(e->chain);
        drm_syncobj_put(e->obj);
    }
    kfree(wait);
}

/** @brief Import all handles before changing any object. A failed array is atomic. */
static int lookup_array(struct task_struct *task, struct drm_file *file,
                        const struct drm_syncobj_wait *args, struct syncobj_wait **out)
{
    unsigned count = args->count_handles;
    if (count > UINT32_MAX / sizeof(u32)) return -ENOMEM;
    u32 *handles = kmalloc_array(count, sizeof(*handles), GFP_KERNEL_ACCOUNT);
    if (!handles) return -ENOMEM;
#ifdef CONFIG_SWAP
    int ret = drm_user_import(task, handles, args->handles, count * sizeof(*handles));
#else
    int ret = user_copy_from_task(task, handles, args->handles, count * sizeof(*handles)) < 0 ?
              -EFAULT : 0;
#endif
    if (ret) {
        kfree(handles);
        return ret;
    }
    size_t bytes = sizeof(struct syncobj_wait) + count * sizeof(struct syncobj_wait_entry);
    struct syncobj_wait *wait = kzalloc(bytes, GFP_KERNEL);
    if (!wait) {
        kfree(handles);
        return -ENOMEM;
    }
    wait->args = *args;
    wait->file = file;
    for (unsigned i = 0; i < count; ++i) {
        struct syncobj_wait_entry *e = &wait->entries[i];
        INIT_LIST_HEAD(&e->node);
        e->fence = NULL;
        e->chain = NULL;
        e->point = 0;
        e->obj = drm_syncobj_find(file, handles[i]);
        if (!e->obj) {
            ret = -ENOENT;
            break;
        }
    }
    kfree(handles);
    if (ret) release_wait(wait);
    else *out = wait;
    return ret;
}

static int update_array(struct task_struct *task, struct drm_file *file,
                        struct drm_syncobj_array *array, bool signal)
{
    if (array->pad || !array->count_handles) return -EINVAL;
    struct drm_syncobj_wait args = {.handles = array->handles, .count_handles = array->count_handles};
    struct syncobj_wait *wait;
    int ret = lookup_array(task, file, &args, &wait);
    if (ret) return ret;
    struct dma_fence *fence = signal ? dma_fence_get_stub() : NULL;
    if (!ret)
        for (unsigned i = 0; i < args.count_handles; ++i)
            drm_syncobj_replace_fence(wait->entries[i].obj, fence);
    dma_fence_put(fence);
    release_wait(wait);
    return ret;
}

/** @brief Snapshot the points once, before any wait is linked or timeline changed. */
static int import_points(struct task_struct *task, struct syncobj_wait *wait, u64 address)
{
    if (!address) return 0;
    unsigned count = wait->args.count_handles;
    if (count > UINT32_MAX / sizeof(u64)) return -ENOMEM;
    u64 *points = kmalloc_array(count, sizeof(*points), GFP_KERNEL_ACCOUNT);
    if (!points) return -ENOMEM;
#ifdef CONFIG_SWAP
    int ret = drm_user_import(task, points, address, count * sizeof(*points));
#else
    int ret = user_copy_from_task(task, points, address, count * sizeof(*points)) < 0 ?
              -EFAULT : 0;
#endif
    if (!ret)
        for (unsigned i = 0; i < count; ++i) wait->entries[i].point = points[i];
    kfree(points);
    return ret;
}

/** @brief Read the largest contiguous retired point, or the most recent submission. */
static u64 query_point(struct drm_syncobj *obj, bool submitted)
{
    struct dma_fence *head = drm_syncobj_fence_get(obj);
    u64 point = 0;
    if (to_dma_fence_chain(head)) {
        point = head->seqno;
        if (!submitted) {
            struct dma_fence *iter;
            dma_fence_chain_for_each(iter, head) {
                struct dma_fence_chain *chain = to_dma_fence_chain(iter);
                if (!chain || iter->context != head->context) {
                    dma_fence_put(iter);
                    break;
                }
                point = chain->prev_seqno;
                if (dma_fence_is_signaled(iter)) {
                    point = iter->seqno;
                    dma_fence_put(iter);
                    break;
                }
            }
        }
    }
    dma_fence_put(head);
    return point;
}

static int timeline_array(struct task_struct *task, struct drm_file *file,
                          struct drm_syncobj_timeline_array *arg, bool signal)
{
    if (!arg->count_handles || arg->count_handles > UINT32_MAX / sizeof(u64) ||
        (arg->flags & ~(signal ? 0U : DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED))) return -EINVAL;
    struct drm_syncobj_wait args = {.handles = arg->handles, .count_handles = arg->count_handles};
    struct syncobj_wait *wait;
    int ret = lookup_array(task, file, &args, &wait);
    if (ret) return ret;
    unsigned count = args.count_handles;
    if (signal) {
        ret = import_points(task, wait, arg->points);
        for (unsigned i = 0; !ret && i < count; ++i) {
            wait->entries[i].chain = dma_fence_chain_alloc();
            if (!wait->entries[i].chain) ret = -ENOMEM;
        }
        if (!ret) {
            struct dma_fence *stub = dma_fence_get_stub();
            for (unsigned i = 0; i < count; ++i) {
                struct syncobj_wait_entry *e = &wait->entries[i];
                drm_syncobj_add_point(e->obj, e->chain, stub, e->point);
                e->chain = NULL;
            }
            dma_fence_put(stub);
        }
    } else {
        u64 *points = kmalloc_array(count, sizeof(*points), GFP_KERNEL_ACCOUNT);
        if (!points) ret = -ENOMEM;
        else {
            for (unsigned i = 0; i < count; ++i)
                points[i] = query_point(wait->entries[i].obj, arg->flags);
            ret = drm_kms_copy_array(task, arg->points, count, points, count, sizeof(*points));
            kfree(points);
        }
    }
    release_wait(wait);
    return ret;
}

static int arm_wait(struct syncobj_wait *wait)
{
    for (unsigned i = 0; i < wait->args.count_handles; ++i) {
        struct syncobj_wait_entry *e = &wait->entries[i];
        unsigned long flags;
        spin_lock_irqsave(&e->obj->lock, flags);
        e->fence = point_fence(e->obj, e->point);
        if (!e->fence && (wait->args.flags & (DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT |
                                               DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE)))
            list_add_tail(&e->node, &e->obj->cb_list);
        bool missing = !e->fence && list_empty(&e->node);
        spin_unlock_irqrestore(&e->obj->lock, flags);
        if (missing) return -EINVAL;
    }
    return 0;
}

/** @brief Wait on a stable fence set against an absolute CLOCK_MONOTONIC deadline.
 * WAIT_FOR_SUBMIT and WAIT_AVAILABLE allow future points. The deadline
 * hint is accepted without changing the platform's queue scheduling policy.
 */
static int wait_array(struct task_struct *task, struct drm_file *file, struct drm_syncobj_wait *args,
                      bool timeline, u64 points)
{
    struct syncobj_wait *wait = task->syscall_file_state;
    if (wait) {
        if (task->syscall_file_state_release != release_wait || wait->file != file)
            return -EINVAL;
        *args = wait->args;
    } else {
        if (args->flags & ~(DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL |
                            DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT |
                            (timeline ? DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE : 0) |
                            DRM_SYNCOBJ_WAIT_FLAGS_WAIT_DEADLINE)) return -EINVAL;
        if (!args->count_handles) return 0;
        int ret = lookup_array(task, file, args, &wait);
        if (ret) return ret;
        ret = import_points(task, wait, points);
        if (!ret) ret = arm_wait(wait);
        if (ret) {
            release_wait(wait);
            return ret;
        }
    }
    bool all = args->flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL;
    unsigned signaled = 0;
    for (unsigned i = 0; i < args->count_handles; ++i) {
        struct syncobj_wait_entry *e = &wait->entries[i];
        unsigned long flags;
        spin_lock_irqsave(&e->obj->lock, flags);
        struct dma_fence *fence = e->fence;
        spin_unlock_irqrestore(&e->obj->lock, flags);
        if (!fence || (!(args->flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE) &&
                       !dma_fence_is_signaled(fence))) continue;
        ++signaled;
        if (!all) {
            args->first_signaled = i;
            break;
        }
    }
    bool done = all ? signaled == args->count_handles : signaled != 0;
    if (!done && args->timeout_nsec > ktime_get()) {
        task->syscall_file_state = wait;
        task->syscall_file_state_release = release_wait;
        sched_sleep_current_until(time_ticks() + 1);
        return KERNEL_SYSCALL_BLOCKED;
    }
    task->syscall_file_state = NULL;
    task->syscall_file_state_release = NULL;
    release_wait(wait);
    return done ? 0 : -ETIME;
}

int drm_syncobj_create_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_SYNCOBJ)) return -EOPNOTSUPP;
    struct drm_syncobj_create *arg = data;
    struct drm_syncobj *obj;
    int ret = drm_syncobj_create(&obj, arg->flags, NULL);
    if (ret) return ret;
    ret = drm_syncobj_get_handle(file, obj, &arg->handle);
    drm_syncobj_put(obj);
    return ret;
}

int drm_syncobj_destroy_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_SYNCOBJ)) return -EOPNOTSUPP;
    struct drm_syncobj_destroy *arg = data;
    return arg->pad ? -EINVAL : drm_syncobj_destroy(file, arg->handle);
}

int drm_syncobj_handle_to_fd_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_SYNCOBJ)) return -EOPNOTSUPP;
    return handle_to_fd(file, data);
}

int drm_syncobj_fd_to_handle_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_SYNCOBJ)) return -EOPNOTSUPP;
    return fd_to_handle(file, data);
}

int drm_syncobj_wait_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_SYNCOBJ)) return -EOPNOTSUPP;
    return wait_array(current, file, data, false, 0);
}

int drm_syncobj_signal_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_SYNCOBJ)) return -EOPNOTSUPP;
    return update_array(current, file, data, true);
}

int drm_syncobj_reset_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_SYNCOBJ)) return -EOPNOTSUPP;
    return update_array(current, file, data, false);
}

int drm_syncobj_eventfd_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_SYNCOBJ_TIMELINE)) return -EOPNOTSUPP;
    return register_event(file, data);
}

int drm_syncobj_timeline_signal_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_SYNCOBJ_TIMELINE)) return -EOPNOTSUPP;
    return timeline_array(current, file, data, true);
}

int drm_syncobj_query_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_SYNCOBJ_TIMELINE)) return -EOPNOTSUPP;
    return timeline_array(current, file, data, false);
}

int drm_syncobj_transfer_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_SYNCOBJ_TIMELINE)) return -EOPNOTSUPP;
    return transfer_point(current, file, data);
}

int drm_syncobj_timeline_wait_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_SYNCOBJ_TIMELINE)) return -EOPNOTSUPP;
    struct drm_syncobj_timeline_wait *arg = data;
    struct drm_syncobj_wait args = {
        .handles = arg->handles, .count_handles = arg->count_handles,
        .flags = arg->flags, .timeout_nsec = arg->timeout_nsec,
        .deadline_nsec = arg->deadline_nsec, .first_signaled = arg->first_signaled,
    };
    int ret = wait_array(current, file, &args, true, arg->points);
    if (!ret) arg->first_signaled = args.first_signaled;
    return ret;
}
