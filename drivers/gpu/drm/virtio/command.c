/* SPDX-License-Identifier: Apache-2.0 */
#include <asm/processor.h>
#include "internal.h"
#include <reliefnt/heap.h>
#include <reliefnt/time.h>
#include <reliefnt/console.h>
#include <linux/time.h>

/** @brief Obtain a clamped cross-CPU clock instead of best-effort boot logging time.
 * @return CLOCK_MONOTONIC microseconds, suitable for unsigned deadline differences.
 */
uint64_t vg_clock_us(void)
{
    struct linux_timespec now; (void)time_clock_get(1,&now);
    return (uint64_t)now.tv_sec*1000000+(uint64_t)now.tv_nsec/1000;
}

/** @brief Translate a valid device error without treating it as successful work.
 * @param type Response type. @return Negative Linux errno.
 */
static int response_error(uint32_t type)
{
    switch (type) {
    case VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY: return -ENOMEM;
    case VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID:
    case VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID:
    case VIRTIO_GPU_RESP_ERR_INVALID_CONTEXT_ID:
    case VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER: return -EINVAL;
    default: return -EIO;
    }
}

/** @brief Mark completed requests from DMA responses without freeing their state.
 * No allocation, user access, execution lock, resource callback or sleep; IRQ safe.
 */
void vg_poll(struct vg_device *vg)
{
    struct virtio_gpu_vq *queues[] = { &vg->ctrlq, &vg->cursorq };
    for (unsigned int i = 0; i < 2; ++i) {
        struct virtio_gpu_vq *q = queues[i];
        if (!q->vq || !READ_ONCE(vg->vqs_ready))
            continue;
        unsigned long flags;
        spin_lock_irqsave(&q->qlock, flags);
        unsigned int length;
        struct vg_request *request;
        while ((request = virtqueue_get_buf(q->vq, &length))) {
            int result = 0;
            if (!request->cursor) {
                struct virtio_gpu_ctrl_hdr *header = request->response;
                if (length < sizeof(*header) ||
                    !(header->flags & VIRTIO_GPU_FLAG_FENCE) ||
                    header->fence_id != request->fence) result = -EIO;
                else if (header->type != request->expected) result = response_error(header->type);
                else if (length < request->response_bytes) result = -EIO;
            }
            request->result = result; request->used_bytes = length;
            __atomic_store_n(&request->done,true,__ATOMIC_RELEASE);
            /* The consumer may free the request immediately after this store. */
        }
        if (virtqueue_is_broken(q->vq))
            WRITE_ONCE(vg->fault, true);
        spin_unlock_irqrestore(&q->qlock, flags);
    }
}

/** @brief Stage a request and response into independently retained DMA pages.
 * @param command Valid kernel packet. @param bytes Command size. @param response_bytes
 * Response capacity. @param expected Response type. @param cursor Cursor fast path.
 * @return Owned request or NULL; task context, no borrowed memory survives.
 */
struct vg_request *vg_request_create(struct vg_device *vg, const void *command, uint32_t bytes,
    uint32_t response_bytes, uint32_t expected, bool cursor)
{
    if (!vg->vqs_ready)
        return NULL;
    struct virtqueue *vq = cursor ? vg->cursorq.vq : vg->ctrlq.vq;
    unsigned int slots = cursor ? 1 : 2;
    if (READ_ONCE(vq->num_free) < slots && !vg->reaping) {
        unsigned int budget = virtqueue_get_vring_size(vq);
        vg_process_retirements(vg->drm, budget);
        if (READ_ONCE(vq->num_free) < slots) {
            struct vg_request *oldest = NULL;
            for (struct vg_request *r = vg->requests; r; r = r->next)
                if (r->automatic && r->cursor == cursor)
                    oldest = r;
            if (oldest) {
                (void)vg_request_wait(oldest);
                vg_process_retirements(vg->drm, budget);
            }
        }
    }
    if (bytes < sizeof(struct virtio_gpu_ctrl_hdr) || bytes > VG_MAX_COMMAND ||
        response_bytes > VG_MAX_COMMAND || (!cursor && response_bytes < sizeof(struct virtio_gpu_ctrl_hdr)) ||
        vg->fault || !vg->vqs_ready) return NULL;
    bool pinned = vg->ready;
    struct vg_request *request = kzalloc(sizeof(*request), GFP_KERNEL);
    if (!request) return NULL;
    if (pinned && !try_module_get(THIS_MODULE)) {
        kfree(request);
        return NULL;
    }
    *request = (struct vg_request){ .gpu = vg, .pinned=pinned,.cursor=cursor,.expected=expected,
        .response_bytes=response_bytes };
    uint32_t response_offset = (bytes + 63u) & ~63u;
    request->allocation_bytes = response_offset + response_bytes;
    request->command = dma_alloc_coherent(vg->dev, request->allocation_bytes,
                                          &request->dma_handle, GFP_KERNEL);
    if (!request->command) {
        kfree(request);
        if (pinned) module_put(THIS_MODULE);
        return NULL;
    }
    if(command)__builtin_memcpy(request->command,command,bytes);
    request->command_bytes = bytes;
    request->response = (void *)((uint8_t *)request->command+response_offset);
    return request;
}

/** @brief Atomically publish a staged packet with a unique fenced identity.
 * @param request Prepared owned request. @return Zero or errno; task/execution
 * context. A published request remains on the device list until completion/reset.
 */
int vg_request_submit(struct vg_request *request)
{
    struct vg_device *vg = request ? request->gpu : NULL;
    if (!request || request->fence || vg->fault || !vg->vqs_ready) return -EIO;
    struct virtio_gpu_ctrl_hdr *header = request->command;
    request->context=header->ctx_id;
    if (vg->next_fence == UINT64_MAX) return -EOVERFLOW;
    request->fence = ++vg->next_fence;
    if (!request->cursor) { header->flags |= VIRTIO_GPU_FLAG_FENCE; header->fence_id=request->fence; }
    struct virtio_gpu_vq *q = request->cursor ? &vg->cursorq : &vg->ctrlq;
    struct scatterlist out, in, *sgs[] = { &out, &in };
    sg_init_one(&out, request->command, request->command_bytes);
    sg_dma_address(&out) = request->dma_handle;
    sg_dma_len(&out) = request->command_bytes;
    if (!request->cursor) {
        sg_init_one(&in, request->response, request->response_bytes);
        sg_dma_address(&in) = request->dma_handle + (uintptr_t)request->response -
                              (uintptr_t)request->command;
        sg_dma_len(&in) = request->response_bytes;
    }
    request->submitted_us = vg_clock_us();
    unsigned long flags;
    spin_lock_irqsave(&q->qlock, flags);
    int rc = virtqueue_add_sgs(q->vq, sgs, 1, !request->cursor, request, GFP_ATOMIC);
    if (!rc && !virtqueue_kick(q->vq))
        WRITE_ONCE(vg->fault, true);
    spin_unlock_irqrestore(&q->qlock, flags);
    if (rc) { request->fence=0; return rc; }
    request->next=vg->requests; vg->requests=request; ++vg->request_count;
    return 0;
}

/** @brief Poll a synchronous control command with a bounded reset-on-timeout path.
 * @param request Published request. @return Response errno; failed reset retains
 * all memory. Task context; queue locks are dropped before polling device state.
 */
int vg_request_wait(struct vg_request *request)
{
    struct vg_device *vg = request->gpu;
    for (unsigned n=0; n<50000000; ++n) {
        vg_poll(vg);
        if (__atomic_load_n(&request->done,__ATOMIC_ACQUIRE)) return request->result;
        if (vg->fault || vg_clock_us()-request->submitted_us >= 3000000) break;
        cpu_relax();
    }
    console_error("[virtio-gpu] request timeout/fault fence=%llu; resetting device\n",
                  (unsigned long long)request->fence);
    (void)vg_device_fault(vg, -EIO);
    return -EIO;
}

/** @brief Consume a prepared/completed request after device DMA has ended.
 * @param request Owned request. Live DMA is deliberately retained on reset failure.
 * Task/execution context; asynchronous completion callbacks run separately.
 */
void vg_request_free(struct vg_request *request)
{
    struct vg_device *vg = request ? request->gpu : NULL;
    if (!request || (request->fence && !__atomic_load_n(&request->done,__ATOMIC_ACQUIRE))) return;
    if (request->fence) {
        struct vg_request **link=&vg->requests;
        while (*link && *link!=request) link=&(*link)->next;
        if (*link) { *link=request->next; --vg->request_count; }
    }
    bool pinned=request->pinned;
    dma_free_coherent(vg->dev, request->allocation_bytes, request->command, request->dma_handle);
    kfree(request);
    if (pinned) module_put(THIS_MODULE);
}

/** @brief Run a fenced control request and copy only its validated response.
 * @param command Kernel packet. @param bytes Packet bytes. @param response Optional
 * response output. @param response_bytes Capacity. @param expected Required type.
 * @return Zero or errno, retaining live DMA on an unresettable device.
 */
int vg_command(struct vg_device *vg, const void *command,uint32_t bytes,void *response,uint32_t response_bytes,uint32_t expected)
{
    if (!response_bytes) response_bytes=sizeof(struct virtio_gpu_ctrl_hdr);
    struct vg_request *request=vg_request_create(vg, command,bytes,response_bytes,expected,false);
    if(!request)return vg->fault ? -EIO : -ENOMEM;
    int rc=vg_request_submit(request);
    if(!rc)rc=vg_request_wait(request);
    if(!rc && response)__builtin_memcpy(response,request->response,response_bytes);
    vg_request_free(request);return rc;
}
