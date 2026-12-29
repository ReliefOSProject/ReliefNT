/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include "../sync.h"
#include <reliefnt/dma_resv.h>
#include <linux/err.h>
#include <linux/slab.h>
#include <reliefnt/heap.h>
#include <reliefnt/sched.h>
#include <reliefnt/time.h>
#include <reliefnt/futex.h>
#include <reliefnt/usercopy.h>
#include <reliefnt/syscall_internal.h>
#include <reliefnt/console.h>

struct vg_submission { uint32_t count; struct dma_fence *fence; struct drm_gem_object *objects[]; };

/** @brief Import a nested input before any externally visible submission.
 * @param task Caller. @param to Owned kernel bytes. @param from User address.
 * @param length Exact bytes. @return Zero, errno or prerequisite retry.
 */
static int import(struct task *task,void *to,uint64_t from,uint32_t length)
{
#ifdef CONFIG_SWAP
    return drm_user_import(task,to,from,length);
#else
    return user_copy_from_task(task,to,from,length)<0 ? -EFAULT : 0;
#endif
}

/** @brief Prepare a nested output before hardware/namespace mutations.
 * @param task Caller. @param address User range. @param length Exact bytes.
 * @return Zero, errno or private prerequisite wait; no range is retained.
 */
static int output(struct task *task,uint64_t address,uint32_t length)
{
#ifdef CONFIG_SWAP
    int rc=drm_user_prepare(task,address,length,true);if(rc)return rc;
#endif
    (void)task;
    return user_range_writable(address,length) ? 0 : -EFAULT;
}

/** @brief Release all resource reservations after the actual GPU fence completes.
 * @param request Completed request, task-context retirement only.
 */
static void submission_complete(struct vg_request *request)
{
    struct vg_submission *submission=request->private;
    if (submission->fence) {
        if (request->result < 0) dma_fence_set_error(submission->fence, request->result);
        dma_fence_signal(submission->fence);
    }
    dma_fence_put(submission->fence);
    for(unsigned i=0;i<submission->count;++i) {
        if(request->result)drm_bo_virtio(submission->objects[i])->error=request->result;
        drm_bo_gpu_release(submission->objects[i]);drm_gem_object_put(submission->objects[i]);
    }
    drm_async_free(submission);
}

struct vg_dependency {
    struct drm_syncobj *object;
    struct dma_fence *fence;
    struct dma_fence_chain *chain;
    u64 point;
    bool reset;
};

struct vg_dependencies {
    struct drm_virtgpu_execbuffer args;
    struct dma_fence *input_fd;
    struct vg_dependency entries[];
};

static void release_dependencies(void *state)
{
    struct vg_dependencies *deps = state;
    dma_fence_put(deps->input_fd);
    unsigned count = deps->args.num_in_syncobjs + deps->args.num_out_syncobjs;
    for (unsigned i = 0; i < count; ++i) {
        struct vg_dependency *entry = &deps->entries[i];
        dma_fence_put(entry->fence);
        dma_fence_chain_free(entry->chain);
        if (entry->object) drm_syncobj_put(entry->object);
    }
    kfree(deps);
}

/** @brief Snapshot inputs and reserve all timeline nodes before publishing DMA. */
static int import_dependencies(struct task *task, struct drm_file *file,
                               struct vg_dependencies *deps)
{
    const struct drm_virtgpu_execbuffer *arg = &deps->args;
    if (arg->flags & VIRTGPU_EXECBUF_FENCE_FD_IN) {
        struct dma_fence *fence = drm_sync_file_get_fence(task, arg->fence_fd);
        if (IS_ERR(fence)) return PTR_ERR(fence);
        deps->input_fd = fence;
    }
    unsigned count = arg->num_in_syncobjs + arg->num_out_syncobjs;
    for (unsigned i = 0; i < count; ++i) {
        struct vg_dependency *entry = &deps->entries[i];
        bool input = i < arg->num_in_syncobjs;
        unsigned index = input ? i : i - arg->num_in_syncobjs;
        uint64_t address = input ? arg->in_syncobjs : arg->out_syncobjs;
        uint64_t offset = (uint64_t)index * arg->syncobj_stride;
        if (address > UINT64_MAX - offset) return -EFAULT;
        struct drm_virtgpu_execbuffer_syncobj desc = {0};
        unsigned size = arg->syncobj_stride < sizeof(desc) ? arg->syncobj_stride : sizeof(desc);
        int ret = import(task, &desc, address + offset, size);
        if (ret) return ret;
        if (desc.flags & ~(input ? VIRTGPU_EXECBUF_SYNCOBJ_FLAGS : 0))
            return -EINVAL;
        entry->object = drm_syncobj_find(file, desc.handle);
        if (!entry->object) return input ? -ENOENT : -EINVAL;
        if (input) {
            entry->reset = desc.flags & VIRTGPU_EXECBUF_SYNCOBJ_RESET;
            ret = drm_syncobj_find_fence(file, desc.handle, desc.point, 0, &entry->fence);
            if (ret) return ret;
        } else if (desc.point) {
            entry->point = desc.point;
            entry->chain = dma_fence_chain_alloc();
            if (!entry->chain) return -ENOMEM;
        }
    }
    return 0;
}

static bool dependencies_ready(struct vg_dependencies *deps)
{
    if (deps->input_fd && !dma_fence_is_signaled(deps->input_fd)) return false;
    for (unsigned i = 0; i < deps->args.num_in_syncobjs; ++i)
        if (!dma_fence_is_signaled(deps->entries[i].fence)) return false;
    return true;
}

/** @brief All output objects and exported fds refer to the submitted job's fence. */
static void publish_dependencies(struct vg_dependencies *deps, struct dma_fence *fence)
{
    unsigned inputs = deps->args.num_in_syncobjs;
    for (unsigned i = 0; i < deps->args.num_out_syncobjs; ++i) {
        struct vg_dependency *out = &deps->entries[inputs + i];
        if (out->chain) {
            drm_syncobj_add_point(out->object, out->chain, fence, out->point);
            out->chain = NULL;
        } else {
            drm_syncobj_replace_fence(out->object, fence);
        }
    }
    for (unsigned i = 0; i < inputs; ++i)
        if (deps->entries[i].reset)
            drm_syncobj_replace_fence(deps->entries[i].object, NULL);
}

static int submit_execbuffer(struct task *task, struct drm_file *file,
                             struct drm_virtgpu_execbuffer *arg, int *created_fd,
                             struct vg_dependencies *deps)
{
    struct vg_device *vg = to_vg(file->device);
    uint32_t *handles=kernel_malloc((size_t)arg->num_bo_handles*4+1);
    if(!handles)return -ENOMEM;
    int rc=import(task,handles,arg->bo_handles,arg->num_bo_handles*4);
    if(rc){kernel_free(handles);return rc;}
    struct vg_request *request=vg_request_create(vg, NULL,sizeof(struct virtio_gpu_cmd_submit)+arg->size,
        sizeof(struct virtio_gpu_ctrl_hdr),VIRTIO_GPU_RESP_OK_NODATA,false);
    if(!request){kernel_free(handles);return vg->fault ? -EIO : -ENOMEM;}
    struct virtio_gpu_cmd_submit *command=request->command;
    rc=import(task,command+1,arg->command,arg->size);
    if(rc)goto out;
    struct vg_submission *submission=drm_async_alloc(sizeof(*submission)+(size_t)arg->num_bo_handles*sizeof(struct drm_gem_object *));
    if(!submission){rc=-ENOMEM;goto out;}
    submission->count=0;submission->fence=NULL;int fence_fd=-1;
    for(unsigned i=0;i<arg->num_bo_handles;++i) {
        struct drm_gem_object *bo=drm_gem_object_lookup(file,handles[i]);
        if(!bo || !drm_bo_virtio(bo)){drm_gem_object_put(bo);rc=-ENOENT;break;}
        rc=drm_bo_gpu_reserve(bo);
        if (rc == -EAGAIN) {
            sched_sleep_current_until(time_ticks() + 1);
            rc = KERNEL_SYSCALL_BLOCKED;
        }
        if(rc){drm_gem_object_put(bo);break;}
        submission->objects[submission->count++]=bo;
        rc=vg_context_attach(file,bo);
        if(rc)break;
    }
    if(!rc)rc=vg_context_create(file);
    if (!rc && (submission->count || arg->num_out_syncobjs ||
                (arg->flags & VIRTGPU_EXECBUF_FENCE_FD_OUT))) {
        submission->fence = drm_sync_fence_create("virtio_gpu", "virtio_gpu");
        if (!submission->fence) rc = -ENOMEM;
        else if (arg->flags & VIRTGPU_EXECBUF_FENCE_FD_OUT)
            rc = drm_sync_export(task, submission->fence, &fence_fd);
    }
    if(!rc) {
        command->hdr=(struct virtio_gpu_ctrl_hdr){.type=VIRTIO_GPU_CMD_SUBMIT_3D,.ctx_id=vg_file_priv(file)->context};
        command->size=arg->size;
        request->private=submission;request->complete=submission_complete;request->automatic=true;
        rc=vg_request_submit(request);
        if(!rc) {
            for (unsigned i = 0; i < submission->count; ++i) {
                struct drm_gem_object *obj = submission->objects[i];
                drm_bo_virtio(obj)->last_fence = request->fence;
                dma_resv_add_fence(obj->resv, submission->fence, DMA_RESV_USAGE_WRITE);
            }
            if (deps) publish_dependencies(deps, submission->fence);
            if(fence_fd>=0){arg->fence_fd=fence_fd;*created_fd=fence_fd;}
            kernel_free(handles);return 0;
        }
    }
    if(fence_fd>=0)task_discard_file_fd(task,fence_fd);
    dma_fence_put(submission->fence);
    for(unsigned i=0;i<submission->count;++i) {
        drm_bo_gpu_release(submission->objects[i]);drm_gem_object_put(submission->objects[i]);
    }
    drm_async_free(submission);
out:
    kernel_free(handles);vg_request_free(request);return rc;
}

/** @brief Resolve input dependencies once, retaining them over scheduler retries.
 * No reset, output fence or fd is published before the request enters the queue.
 */
static int execbuffer(struct task *task, struct drm_file *file,
                      struct drm_virtgpu_execbuffer *arg, int *created_fd)
{
    struct vg_device *vg = to_vg(file->device);
    if (!vg->virgl) return -EOPNOTSUPP;
    struct vg_dependencies *deps = task->syscall_file_state;
    if (deps) {
        if (task->syscall_file_state_release != release_dependencies) return -EINVAL;
        *arg = deps->args;
    } else {
        if ((arg->flags & ~(VIRTGPU_EXECBUF_FENCE_FD_IN | VIRTGPU_EXECBUF_FENCE_FD_OUT)) ||
            arg->ring_idx || !arg->size || (arg->size & 3) ||
            arg->size > VG_MAX_COMMAND - sizeof(struct virtio_gpu_cmd_submit) ||
            arg->num_bo_handles > VG_MAX_RESOURCES ||
            arg->num_in_syncobjs > VG_MAX_RESOURCES || arg->num_out_syncobjs > VG_MAX_RESOURCES)
            return -EINVAL;
        unsigned count = arg->num_in_syncobjs + arg->num_out_syncobjs;
        if (!count && !(arg->flags & VIRTGPU_EXECBUF_FENCE_FD_IN))
            return submit_execbuffer(task, file, arg, created_fd, NULL);
        deps = kzalloc(sizeof(*deps) + count * sizeof(*deps->entries), GFP_KERNEL_ACCOUNT);
        if (!deps) return -ENOMEM;
        deps->args = *arg;
        int ret = import_dependencies(task, file, deps);
        if (ret) {
            release_dependencies(deps);
            return ret;
        }
    }
    int ret;
    if (!dependencies_ready(deps)) {
        sched_sleep_current_until(time_ticks() + 1);
        ret = KERNEL_SYSCALL_BLOCKED;
    } else {
        ret = submit_execbuffer(task, file, arg, created_fd, deps);
    }
    if (ret == KERNEL_SYSCALL_BLOCKED || ret == KERNEL_SYSCALL_SWAP_CONTENDED) {
        task->syscall_file_state = deps;
        task->syscall_file_state_release = release_dependencies;
    } else {
        task->syscall_file_state = NULL;
        task->syscall_file_state_release = NULL;
        release_dependencies(deps);
    }
    return ret;
}

/** @brief Wait for one GEM reservation, observing both IRQ and polled completions.
 * @param task Caller. @param bo Retained BO. @param nowait Return EBUSY if pending.
 * @return Zero, EBUSY, EIO or internal scheduler-blocked status; no lock across sleep.
 */
static int wait_bo(struct task *task,struct drm_gem_object *bo,bool nowait)
{
    struct vg_device *vg = to_vg(bo->dev);
    vg_process_retirements(vg->drm, 128);
    if(vg->fault)return -EIO;
    struct vg_resource *resource = drm_bo_virtio(bo);
    if (resource && resource->error) return resource->error;
    if (!drm_bo_gpu_busy(bo) && dma_resv_test_signaled(bo->resv, DMA_RESV_USAGE_READ))
        return 0;
    if(nowait)return -EBUSY;
    (void)task;sched_sleep_current_until(time_ticks()+1);
    return KERNEL_SYSCALL_BLOCKED;
}

/** @brief Transfer a bounded resource box between guest backing and host storage.
 * @param file Authorized OFD. @param arg Copied transfer. @param from_host Readback.
 * @return Zero or errno; synchronous fenced DMA makes subsequent CPU reads safe.
 */
static int transfer(struct drm_file *file,struct drm_virtgpu_3d_transfer_to_host *arg,bool from_host)
{
    struct vg_device *vg = to_vg(file->device);
    struct drm_gem_object *bo=drm_gem_object_lookup(file,arg->bo_handle);
    struct vg_resource *r=drm_bo_virtio(bo);
    if(!r){drm_gem_object_put(bo);return -ENOENT;}
    int rc=0;
    if(arg->level>=r->levels || !arg->box.w || !arg->box.h || !arg->box.d || arg->offset>=drm_bo_size(bo)) {
        rc=-EINVAL;goto out;
    }
    uint32_t width=r->width>>arg->level,height=r->height>>arg->level,depth=r->depth>>arg->level;
    if(!width)width=1;if(!height)height=1;if(!depth)depth=1;
    /* Array/cube layers use z; the host validates compressed block layout. */
    if(r->array_size>depth)depth=r->array_size;
    if(arg->box.x>width || arg->box.w>width-arg->box.x || arg->box.y>height ||
        arg->box.h>height-arg->box.y || arg->box.z>depth || arg->box.d>depth-arg->box.z) {
        rc=-EINVAL;goto out;
    }
    if (!dma_resv_imports_signaled(bo->resv, dma_resv_usage_rw(from_host))) {
        sched_sleep_current_until(time_ticks() + 1);
        rc = KERNEL_SYSCALL_BLOCKED;
        goto out;
    }
    if(r->virgl) {
        rc=vg_context_attach(file,bo);if(rc)goto out;
        struct virtio_gpu_transfer_host_3d command={.hdr={
            .type=from_host ? VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D : VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D,
            .ctx_id=vg_file_priv(file)->context},.resource_id=r->id,.level=arg->level,.offset=arg->offset,
            .box={arg->box.x,arg->box.y,arg->box.z,arg->box.w,arg->box.h,arg->box.d},
            .stride=arg->stride,.layer_stride=arg->layer_stride};
        rc=vg_command(vg, &command,sizeof(command),NULL,0,VIRTIO_GPU_RESP_OK_NODATA);
    } else if(from_host)rc=-EOPNOTSUPP;
    else {
        struct virtio_gpu_transfer_to_host_2d command={.hdr.type=VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D,
            .resource_id=r->id,.offset=arg->offset,.r={arg->box.x,arg->box.y,arg->box.w,arg->box.h}};
        rc=vg_command(vg, &command,sizeof(command),NULL,0,VIRTIO_GPU_RESP_OK_NODATA);
    }
out:
    drm_gem_object_put(bo);return rc;
}

/** @brief Return one actual supported VirtGPU parameter using Linux's int output.
 * @param task Caller. @param arg Copied query. @return Zero or errno/retry marker.
 */
static int getparam(struct vg_device *vg, struct task *task,struct drm_virtgpu_getparam *arg)
{
    int32_t value=0;
    switch(arg->param) {
    case VIRTGPU_PARAM_3D_FEATURES:value=vg->virgl;break;
    case VIRTGPU_PARAM_CAPSET_QUERY_FIX:value=1;break;
    case VIRTGPU_PARAM_RESOURCE_BLOB:case VIRTGPU_PARAM_HOST_VISIBLE:
    case VIRTGPU_PARAM_CROSS_DEVICE:case VIRTGPU_PARAM_CONTEXT_INIT:
    case VIRTGPU_PARAM_SUPPORTED_CAPSET_IDs:case VIRTGPU_PARAM_EXPLICIT_DEBUG_NAME:break;
    default:return -EINVAL;
    }
    int rc=output(task,arg->value,sizeof(value));if(rc)return rc;
    return user_copy_to_task(task,arg->value,&value,sizeof(value))<0 ? -EFAULT : 0;
}

/** @brief Read only a negotiated VirGL capset, never advertise unsupported protocols.
 * @param task Caller. @param arg Copied query. @return Zero or errno/retry.
 */
static int getcaps(struct vg_device *vg, struct task *task,struct drm_virtgpu_get_caps *arg)
{
    if(!arg->size)return -EINVAL;
    struct vg_capset *cap=NULL;
    for(unsigned i=0;i<vg->capset_count;++i)
        if(vg->capsets[i].id==arg->cap_set_id && arg->cap_set_ver<=vg->capsets[i].version)cap=&vg->capsets[i];
    if(!cap)return -EINVAL;
    uint32_t bytes=arg->size<cap->size ? arg->size : cap->size;
    int rc=output(task,arg->addr,bytes);if(rc)return rc;
    struct virtio_gpu_get_capset command={.hdr.type=VIRTIO_GPU_CMD_GET_CAPSET,
        .capset_id=arg->cap_set_id,.capset_version=arg->cap_set_ver};
    uint32_t response_bytes=sizeof(struct virtio_gpu_ctrl_hdr)+cap->size;
    struct vg_request *r=vg_request_create(vg, &command,sizeof(command),response_bytes,VIRTIO_GPU_RESP_OK_CAPSET,false);
    if(!r)return -ENOMEM;
    rc=vg_request_submit(r);if(!rc)rc=vg_request_wait(r);
    if(!rc && user_copy_to_task(task,arg->addr,r->response+1,bytes)<0)rc=-EFAULT;
    vg_request_free(r);return rc;
}

/** @brief Drain completed submissions before authorizing more queue traffic. */
static bool ioctl_ready(struct drm_device *dev)
{
    struct vg_device *vg = to_vg(dev);
    vg_process_retirements(dev, 128);
    return vg->ready && !vg->fault;
}

static int vg_getparam_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!ioctl_ready(dev)) return -EIO;
    return getparam(to_vg(dev), file->ioctl_call->task, data);
}

static int vg_getcaps_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!ioctl_ready(dev)) return -EIO;
    return getcaps(to_vg(dev), file->ioctl_call->task, data);
}

static int vg_execbuffer_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!ioctl_ready(dev)) return -EIO;
    return execbuffer(file->ioctl_call->task, file, data, file->ioctl_call->fd);
}

/** @brief Publish a GEM handle only after the GPU resource and context are ready. */
static int vg_resource_create_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!ioctl_ready(dev)) return -EIO;
    struct vg_device *vg = to_vg(dev);
    struct drm_virtgpu_resource_create *arg = data;
    uint32_t handle;
    uint64_t offset;
    int rc = drm_bo_create(file, NULL, arg->size ? arg->size : 4096, &handle, &offset);
    if (rc) return rc;
    struct drm_gem_object *bo = drm_gem_object_lookup(file, handle);
    rc = vg_resource_create(bo, arg, vg->virgl);
    if (!rc && vg->virgl) rc = vg_context_attach(file, bo);
    if (!rc) {
        arg->bo_handle = handle;
        arg->res_handle = drm_bo_virtio(bo)->id;
        *file->ioctl_call->handle = handle;
    }
    drm_gem_object_put(bo);
    if (rc) (void)drm_gem_handle_delete(file, handle);
    return rc;
}

static int vg_map_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!ioctl_ready(dev)) return -EIO;
    struct drm_virtgpu_map *arg = data;
    if (arg->pad) return -EINVAL;
    struct drm_gem_object *bo = drm_gem_object_lookup(file, arg->handle);
    if (!bo) return -ENOENT;
    arg->offset = drm_bo_offset(bo);
    drm_gem_object_put(bo);
    return arg->offset ? 0 : -EINVAL;
}

static int vg_resource_info_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!ioctl_ready(dev)) return -EIO;
    struct drm_virtgpu_resource_info *arg = data;
    struct drm_gem_object *bo = drm_gem_object_lookup(file, arg->bo_handle);
    struct vg_resource *res = drm_bo_virtio(bo);
    if (res) {
        arg->res_handle = res->id;
        arg->size = drm_bo_size(bo);
        arg->blob_mem = 0;
    }
    drm_gem_object_put(bo);
    return res ? 0 : -ENOENT;
}

static int vg_wait_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!ioctl_ready(dev)) return -EIO;
    struct drm_virtgpu_3d_wait *arg = data;
    if (arg->flags & ~VIRTGPU_WAIT_NOWAIT) return -EINVAL;
    struct drm_gem_object *bo = drm_gem_object_lookup(file, arg->handle);
    if (!bo) return -ENOENT;
    int rc = wait_bo(file->ioctl_call->task, bo, arg->flags & VIRTGPU_WAIT_NOWAIT);
    drm_gem_object_put(bo);
    return rc;
}

static int vg_to_host_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!ioctl_ready(dev)) return -EIO;
    return transfer(file, data, false);
}

static int vg_from_host_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!ioctl_ready(dev)) return -EIO;
    return transfer(file, data, true);
}

static int vg_unsupported_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    (void)data; (void)file;
    return ioctl_ready(dev) ? -EOPNOTSUPP : -EIO;
}

const struct drm_ioctl_desc vg_ioctls[] = {
    DRM_IOCTL_DEF_DRV(VIRTGPU_MAP, vg_map_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF_DRV(VIRTGPU_EXECBUFFER, vg_execbuffer_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF_DRV(VIRTGPU_GETPARAM, vg_getparam_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF_DRV(VIRTGPU_RESOURCE_CREATE, vg_resource_create_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF_DRV(VIRTGPU_RESOURCE_INFO, vg_resource_info_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF_DRV(VIRTGPU_TRANSFER_FROM_HOST, vg_from_host_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF_DRV(VIRTGPU_TRANSFER_TO_HOST, vg_to_host_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF_DRV(VIRTGPU_WAIT, vg_wait_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF_DRV(VIRTGPU_GET_CAPS, vg_getcaps_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF_DRV(VIRTGPU_RESOURCE_CREATE_BLOB, vg_unsupported_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF_DRV(VIRTGPU_CONTEXT_INIT, vg_unsupported_ioctl, DRM_RENDER_ALLOW),
};
