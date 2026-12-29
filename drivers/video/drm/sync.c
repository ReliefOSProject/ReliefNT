/* SPDX-License-Identifier: Apache-2.0 */
#include "drm_internal.h"
#include "memory.h"
#include "sync.h"
#include <reliefnt/dma_resv.h>
#include "file_ops.h"
#include <reliefnt/heap.h>
#include <reliefnt/syscall_internal.h>
#include <reliefnt/syscall.h>
#include <reliefnt/usercopy.h>
#include <reliefnt/sched.h>
#include <reliefnt/time.h>
#include <reliefnt/futex.h>
#include <linux/sync_file.h>
#include <linux/poll.h>
#include <linux/time.h>
#include <linux/slab.h>
#include <linux/export.h>

#define DRM_SYNC_MAX_FENCES 4096u

struct drm_submission_fence {
    struct dma_fence base;
    spinlock_t lock;
    const char *driver_name, *timeline_name;
};
/* Opaque syncobj descriptors share a mutable object. Sync files instead own
 * an immutable, flattened snapshot and support SYNC_IOC_* and poll. */
struct drm_sync_file {
    struct drm_syncobj *object;
    char name[32];
    uint32_t count;
    struct dma_fence *fences[];
};
static uint64_t next_inode;

static const char *submission_driver(struct dma_fence *fence)
{
    return container_of(fence, struct drm_submission_fence, base)->driver_name;
}

static const char *submission_timeline(struct dma_fence *fence)
{
    return container_of(fence, struct drm_submission_fence, base)->timeline_name;
}

static void submission_release(struct dma_fence *fence)
{
    drm_async_free(container_of(fence, struct drm_submission_fence, base));
}

static const struct dma_fence_ops submission_ops = {
    .use_64bit_seqno = true,
    .get_driver_name = submission_driver, .get_timeline_name = submission_timeline,
    .release = submission_release,
};

/* Independent contexts avoid imposing ordering across hardware queues.
 * The backing allocation pins the provider through the final sync_file. */
struct dma_fence *drm_sync_fence_create(const char *driver_name, const char *timeline_name)
{
    struct drm_submission_fence *f = drm_async_alloc(sizeof(*f));
    if (!f) return NULL;
    f->driver_name = driver_name;
    f->timeline_name = timeline_name;
    spin_lock_init(&f->lock);
    dma_fence_init(&f->base, &submission_ops, &f->lock, dma_fence_context_alloc(1), 1);
    return &f->base;
}

/** @brief Inspect a flattened fence set after servicing bounded GPU retirements.
 * @param sync Live set. @return Zero while pending, one or negative terminal errno.
 * Execution-owned; the driver retains each request until DMA really finishes.
 */
static int status(struct drm_sync_file *sync)
{
    for (struct drm_device *dev = drm_next_device(0); dev;
         dev = drm_next_device(dev->primary->index + 1))
        if (dev->driver->retire) dev->driver->retire(dev, 128);
    int error=0;bool pending=false;
    for(unsigned i=0;i<sync->count;++i) {
        int s = dma_fence_get_status(sync->fences[i]);
        if(!s)pending=true;else if(s<0 && !error)error=s;
    }
    return pending ? 0 : error ? error : 1;
}

static void release_sync_file(struct drm_sync_file *sync)
{
    if (sync->object) drm_syncobj_put(sync->object);
    for (unsigned i = 0; i < sync->count; ++i)
        dma_fence_put(sync->fences[i]);
    drm_async_free(sync);
}

/** @brief Drop the only OFD-owned fence array before provider release.
 * @param file Canonical closing/partially opened description. Task context.
 */
void drm_sync_close(struct task_file *file)
{
    if(file->kind!=TASK_FILE_KIND_DRM_SYNC || !file->aux)return;
    struct drm_sync_file *s=(void *)(uintptr_t)file->aux;file->aux=0;
    release_sync_file(s);
}

static void copy_name(char dst[32], const char *src)
{
    for (unsigned i = 0; i < 31 && src[i]; ++i)
        dst[i] = src[i];
}

/** @brief Consume a prepared anonymous file on success or failure. */
static int install_sync_file(struct task *task, struct drm_sync_file *s, int *out)
{
    struct task_file *slot = NULL;
    int fd = task_allocate_fd(task, 0, &slot);
    if (fd < 0) {
        release_sync_file(s);
        return fd;
    }
    slot->kind = TASK_FILE_KIND_DRM_SYNC;
    slot->aux = (uintptr_t)s;
    slot->flags = s->object ? RELIEFOS_O_RDONLY : RELIEFOS_O_RDWR;
    slot->fd_flags = RELIEFOS_FD_CLOEXEC;
    slot->node.type = RELIEFOS_FS_TYPE_FILE;
    slot->drm_prime_ino = ++next_inode;
    slot->drm_prime_uid = task->fsuid;
    slot->drm_prime_gid = task->fsgid;
    static const char sync_path[] = "anon_inode:[sync_file]";
    static const char object_path[] = "anon_inode:[syncobj_file]";
    if (s->object) __builtin_memcpy(slot->path, object_path, sizeof(object_path));
    else __builtin_memcpy(slot->path, sync_path, sizeof(sync_path));
    int rc = drm_character_attach_anonymous(task, slot);
    if (rc) {
        drm_sync_close(task_file_description(slot));
        task_discard_file_fd(task, fd);
        return rc;
    }
    *out = fd;
    return 0;
}

int drm_syncobj_export_fd(struct task *task, struct drm_syncobj *obj, int *fd)
{
    struct drm_sync_file *s = drm_async_alloc(sizeof(*s));
    if (!s) return -ENOMEM;
    *s = (struct drm_sync_file){.object = obj};
    drm_syncobj_get(obj);
    return install_sync_file(task, s, fd);
}

int drm_syncobj_get_fd(struct drm_syncobj *obj, int *fd)
{
    return drm_syncobj_export_fd(sched_current_task(), obj, fd);
}
EXPORT_SYMBOL(drm_syncobj_get_fd);

/** @brief Build a provider-pinned anonymous OFD from borrowed fence sets.
 * @param task Caller. @param name Bounded NUL-terminated label.
 * @param a First set. @param ac First count. @param b Optional second set.
 * @param bc Second count. @param out Required descriptor output.
 * @return Zero or errno; duplicates are coalesced, all prepublication errors unwind.
 * Execution ownership serializes file promotion, close and fence references.
 */
static int publish(struct task *task,const char *name,struct dma_fence **a,unsigned ac,
                   struct dma_fence **b,unsigned bc,int *out)
{
    if(ac>DRM_SYNC_MAX_FENCES || bc>DRM_SYNC_MAX_FENCES-ac)return -E2BIG;
    struct drm_sync_file *s=drm_async_alloc(sizeof(*s)+(size_t)(ac+bc)*sizeof(*a));
    if(!s)return -ENOMEM;
    __builtin_memset(s,0,sizeof(*s));
    copy_name(s->name, name);
    for(unsigned i=0;i<ac+bc;++i) {
        struct dma_fence *f=i<ac ? a[i] : b[i-ac];bool duplicate=false;
        for(unsigned j=0;j<s->count;++j)if(s->fences[j]==f)duplicate=true;
        if (!duplicate) s->fences[s->count++] = dma_fence_get(f);
    }
    return install_sync_file(task, s, out);
}

/* A merged sync_file imports as one all-of fence. Children are always flat:
 * exporting a group unwraps it, so repeated merge/import cannot grow a chain. */
struct drm_sync_group;
struct group_callback {
    struct dma_fence_cb cb;
    struct drm_sync_group *group;
};
struct drm_sync_group {
    struct dma_fence base;
    spinlock_t lock;
    struct dma_fence **children;
    unsigned int count, pending;
    struct group_callback callbacks[];
};

static const char *group_name(struct dma_fence *fence)
{
    (void)fence;
    return "sync_file";
}

static void group_release(struct dma_fence *fence)
{
    struct drm_sync_group *g = container_of(fence, struct drm_sync_group, base);
    for (unsigned i = 0; i < g->count; ++i)
        dma_fence_put(g->children[i]);
    kfree(g->children);
    drm_async_free(g);
}

static const struct dma_fence_ops group_ops = {
    .get_driver_name = group_name, .get_timeline_name = group_name, .release = group_release,
};

static void group_completed(struct dma_fence *child, struct dma_fence_cb *cb)
{
    struct drm_sync_group *g = container_of(cb, struct group_callback, cb)->group;
    int no_error = 0;
    if (child->error)
        __atomic_compare_exchange_n(&g->base.error, &no_error, child->error, false,
                                    __ATOMIC_RELAXED, __ATOMIC_RELAXED);
    if (!__atomic_sub_fetch(&g->pending, 1, __ATOMIC_ACQ_REL))
        dma_fence_signal(&g->base);
    dma_fence_put(&g->base);
}

/** @brief Export one completion with descriptor-local CLOEXEC and OFD lifetime.
 * @param task Caller. @param fence Borrowed live fence. @param fd Output.
 * @return Zero or errno; submission and OFD retain independent module pins.
 */
int drm_sync_export(struct task *task,struct dma_fence *fence,int *fd)
{
    if (dma_fence_is_chain(fence)) {
        struct dma_fence *flat = drm_sync_unwrap_fence(fence);
        if (IS_ERR(flat)) return PTR_ERR(flat);
        int rc = drm_sync_export(task, flat, fd);
        dma_fence_put(flat);
        return rc;
    }
    if (fence->ops == &group_ops) {
        struct drm_sync_group *g = container_of(fence, struct drm_sync_group, base);
        return publish(task, "sync_file", g->children, g->count, NULL, 0, fd);
    }
    return publish(task, fence->ops->get_driver_name(fence), &fence, 1, NULL, 0, fd);
}

int drm_sync_export_resv(struct task *task, struct dma_resv *resv,
                         enum dma_resv_usage usage, int *fd)
{
    struct dma_fence **fences;
    unsigned count;
    int ret = dma_resv_get_fences(resv, usage, &count, &fences);
    if (ret) return ret;
    if (!count) {
        /* Linux returns an already signaled fence for an idle buffer. */
        struct dma_fence *stub = drm_sync_fence_create("stub", "stub");
        if (!stub) return -ENOMEM;
        dma_fence_signal(stub);
        ret = drm_sync_export(task, stub, fd);
        dma_fence_put(stub);
        return ret;
    }
    ret = publish(task, "dma-buf", fences, count, NULL, 0, fd);
    for (unsigned i = 0; i < count; ++i) dma_fence_put(fences[i]);
    kfree(fences);
    return ret;
}

/** @brief Resolve only a live Linux sync_file, never another driver's raw state.
 * @param task Caller. @param fd Descriptor. @return Borrowed set or NULL.
 * Execution ownership protects the descriptor until the current callback ends.
 */
static struct drm_sync_file *lookup_sync_file(struct task *task,int fd)
{
    struct task_file *f=task_file_for_fd(task,fd);
    return f && f->kind==TASK_FILE_KIND_DRM_SYNC ? (void *)(uintptr_t)f->aux : NULL;
}

static struct drm_sync_file *from_fd(struct task *task, int fd)
{
    struct drm_sync_file *s = lookup_sync_file(task, fd);
    return s && !s->object ? s : NULL;
}

struct drm_syncobj *drm_syncobj_from_fd(struct task *task, int fd)
{
    struct drm_sync_file *s = lookup_sync_file(task, fd);
    if (!s || !s->object) return NULL;
    drm_syncobj_get(s->object);
    return s->object;
}

/** @brief Build one all-of fence from borrowed leaf references. */
static struct dma_fence *merge_fences(struct dma_fence **fences, unsigned int count)
{
    if (!count) return dma_fence_get_stub();
    if (count == 1) return dma_fence_get(fences[0]);
    struct drm_sync_group *g = drm_async_alloc(sizeof(*g) + count * sizeof(*g->callbacks));
    if (!g) return ERR_PTR(-ENOMEM);
    g->children = kmalloc_array(count, sizeof(*g->children), GFP_KERNEL);
    if (!g->children) {
        drm_async_free(g);
        return ERR_PTR(-ENOMEM);
    }
    spin_lock_init(&g->lock);
    dma_fence_init(&g->base, &group_ops, &g->lock, dma_fence_context_alloc(1), 1);
    g->count = g->pending = count;
    for (unsigned i = 0; i < count; ++i) {
        struct group_callback *callback = &g->callbacks[i];
        g->children[i] = dma_fence_get(fences[i]);
        callback->group = g;
        dma_fence_get(&g->base);
        if (dma_fence_add_callback(g->children[i], &callback->cb, group_completed))
            group_completed(g->children[i], &callback->cb);
    }
    return &g->base;
}

/** @brief Return an owned fence for the whole immutable sync_file snapshot. */
struct dma_fence *drm_sync_file_get_fence(struct task *task, int fd)
{
    struct drm_sync_file *s = from_fd(task, fd);
    if (!s || !s->count) return ERR_PTR(-EINVAL);
    return merge_fences(s->fences, s->count);
}

/** @brief Flatten a timeline snapshot before transfer to a different chain.
 * A chain owns its whole history. Only unfinished leaf payloads are needed
 * for a new point. The second walk can see fewer entries after retirement.
 */
struct dma_fence *drm_sync_unwrap_fence(struct dma_fence *head)
{
    if (!dma_fence_is_chain(head)) return dma_fence_get(head);
    unsigned int capacity = 0, count = 0;
    struct dma_fence *iter;
    dma_fence_chain_for_each(iter, head) {
        struct dma_fence *f = dma_fence_chain_contained(iter);
        unsigned int need = f->ops == &group_ops ?
            container_of(f, struct drm_sync_group, base)->count : 1;
        if (need > DRM_SYNC_MAX_FENCES - capacity) {
            dma_fence_put(iter);
            return ERR_PTR(-E2BIG);
        }
        capacity += need;
    }
    struct dma_fence **items = kmalloc_array(capacity, sizeof(*items), GFP_KERNEL_ACCOUNT);
    if (!items) return ERR_PTR(-ENOMEM);
    dma_fence_chain_for_each(iter, head) {
        struct dma_fence *f = dma_fence_chain_contained(iter);
        if (f->ops == &group_ops) {
            struct drm_sync_group *group = container_of(f, struct drm_sync_group, base);
            for (unsigned int i = 0; i < group->count; ++i)
                if (!dma_fence_is_signaled(group->children[i]))
                    items[count++] = dma_fence_get(group->children[i]);
        } else if (!dma_fence_is_signaled(f)) {
            items[count++] = dma_fence_get(f);
        }
    }
    struct dma_fence *result = merge_fences(items, count);
    while (count) dma_fence_put(items[--count]);
    kfree(items);
    return result;
}

/** @brief Import a borrowed sync_file. Each dependency acquires its own reference. */
int drm_sync_import_resv(struct task *task, struct dma_resv *resv,
                         enum dma_resv_usage usage, int fd)
{
    struct drm_sync_file *sync = from_fd(task, fd);
    if (!sync) return -EINVAL;
    return dma_resv_import_fences(resv, sync->fences, sync->count, usage);
}

/** @brief Wait before submission until all imported dependencies terminate.
 * @param task Caller. @param fd Input descriptor.
 * @return Zero, EINVAL, device errno or internal blocked status. Task context,
 * no lock across sleeping; retries occur before any command/fd publication.
 */
int drm_sync_wait_fd(struct task *task,int fd)
{
    struct drm_sync_file *s=from_fd(task,fd);if(!s)return -EINVAL;
    int rc=status(s);if(rc)return rc<0 ? rc : 0;
    sched_sleep_current_until(time_ticks()+1);return KERNEL_SYSCALL_BLOCKED;
}

/** @brief Apply Linux sync_file readiness to an actual completed fence set.
 * @param file Canonical OFD. @param events Requested bits.
 * @return POLLIN after success or failure; no successful early completion.
 */
short drm_sync_poll(struct task_file *file,short events)
{
    struct drm_sync_file *s = (void *)(uintptr_t)file->aux;
    if (s->object) return events & (POLLIN | POLLRDNORM | POLLOUT | POLLWRNORM);
    return status(s) ? (events & POLLIN) : 0;
}

/** @brief Import a copied argument before mutation, respecting swap prerequisites.
 * @param task Caller. @param to Kernel buffer. @param from User address.
 * @param bytes Exact length. @return Zero, EFAULT or private retry.
 */
static int read_argument(struct task *task,void *to,uint64_t from,size_t bytes)
{
#ifdef CONFIG_SWAP
    return drm_user_import(task,to,from,bytes);
#else
    return user_copy_from_task(task,to,from,bytes)<0 ? -EFAULT : 0;
#endif
}

/** @brief Prepare a user output before irreversible namespace changes.
 * @param task Caller. @param address User range. @param bytes Exact length.
 * @return Zero, EFAULT or private retry; no pointer is retained.
 */
static int prepare(struct task *task,uint64_t address,size_t bytes)
{
#ifdef CONFIG_SWAP
    int rc=drm_user_prepare(task,address,bytes,true);if(rc)return rc;
#else
    (void)task;
#endif
    return user_range_writable(address,bytes) ? 0 : -EFAULT;
}

/** @brief Implement standard sync_file queries/merge without borrowing user data.
 * @param task Caller. @param file Admitted description. @param command Selector.
 * @param argument User address. @return Zero, errno or prerequisite retry.
 * Execution-owned; merge copyout failure discards its new fd exactly once.
 */
int64_t drm_sync_ioctl(struct task *task,struct task_file *file,uint32_t command,uint64_t argument)
{
    struct drm_sync_file *s=(void *)(uintptr_t)file->aux;
    if (s->object) return -ENOTTY;
    if(command==SYNC_IOC_SET_DEADLINE) {
        struct sync_set_deadline hint;int rc=read_argument(task,&hint,argument,sizeof(hint));
        if(rc)return rc;return hint.pad ? -EINVAL : 0; /* optional scheduling hint */
    }
    if(command==SYNC_IOC_MERGE) {
        struct sync_merge_data data;int rc=read_argument(task,&data,argument,sizeof(data));
        if(rc)return rc;if(data.flags || data.pad)return -EINVAL;
        struct drm_sync_file *other=from_fd(task,data.fd2);if(!other)return -ENOENT;
        rc=prepare(task,argument,sizeof(data));if(rc)return rc;
        data.name[sizeof(data.name)-1]=0;
        rc=publish(task,data.name,s->fences,s->count,other->fences,other->count,&data.fence);
        if(rc)return rc;
        if(user_copy_to_task(task,argument,&data,sizeof(data))<0) {
            task_discard_file_fd(task,data.fence);return -EFAULT;
        }
        return 0;
    }
    if(command==SYNC_IOC_FILE_INFO) {
        struct sync_file_info info;int rc=read_argument(task,&info,argument,sizeof(info));
        if(rc)return rc;if(info.flags || info.pad)return -EINVAL;
        bool details=info.num_fences!=0;
        if(details && info.num_fences<s->count)return -EINVAL;
        rc=prepare(task,argument,sizeof(info));if(rc)return rc;
        if(details){rc=prepare(task,info.sync_fence_info,(size_t)s->count*sizeof(struct sync_fence_info));if(rc)return rc;}
        info.status=status(s);info.num_fences=s->count;
        __builtin_memcpy(info.name,s->name,sizeof(info.name));
        if(details)for(unsigned i=0;i<s->count;++i) {
            struct dma_fence *fence = s->fences[i];
            struct sync_fence_info f = {
                .status = dma_fence_get_status(fence), .timestamp_ns = dma_fence_timestamp(fence),
            };
            copy_name(f.obj_name, fence->ops->get_timeline_name(fence));
            copy_name(f.driver_name, fence->ops->get_driver_name(fence));
            if(user_copy_to_task(task,info.sync_fence_info+(size_t)i*sizeof(f),&f,sizeof(f))<0)return -EFAULT;
        }
        return user_copy_to_task(task,argument,&info,sizeof(info))<0 ? -EFAULT : 0;
    }
    return -ENOTTY;
}
