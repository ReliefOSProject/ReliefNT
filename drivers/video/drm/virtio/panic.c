/* SPDX-License-Identifier: Apache-2.0 */
#include "kms.h"
#include <reliefnt/framebuffer.h>
#include <reliefnt/paging.h>

#define PANIC_REPLY_OFFSET 256u

/** @brief Reserve a chain and coherent command/reply storage before DRIVER_OK.
 * @return Zero or errno. Init task context, no ordinary request can race this.
 */
int vg_panic_start(struct vg_device *vg)
{
    int rc=virtio_queue_reserve_emergency(&vg->queues[0]);
    if(rc)return rc;
    vg->fatal.command = dma_alloc_coherent(vg->dev, 4096, &vg->fatal.command_dma, GFP_KERNEL);
    return vg->fatal.command ? 0 : -ENOMEM;
}

/** @brief Consume fatal DMA only after hardware has acknowledged reset.
 * Task cleanup context, idempotent; unresettable devices retain all storage.
 */
void vg_panic_stop(struct vg_device *vg)
{
    if(vg->transport.live)return;
    dma_free_coherent(vg->dev, 4096, vg->fatal.command, vg->fatal.command_dma);
    vg->fatal=(__typeof__(vg->fatal)){0};
}

/** @brief Snapshot the retained current scanout while normal execution is frozen.
 * Fatal owner only, all peers parked; no lock, module operation or allocation.
 * GUI uses its existing BO so pixels outside painted terminal cells survive.
 */
void vg_panic_prepare(struct drm_device *dev)
{
    struct vg_device *vg = to_vg(dev);
    vg->fatal.active=false;
    vg->fatal.scanout_bo = NULL;
    if(!vg->ready || vg->fault || !vg->transport.live || !vg->fatal.command)return;
    for(unsigned i=0;i<vg->scanout_count;++i) {
        const struct vg_output *out=&vg->outputs[i];
        const struct drm_framebuffer *fb=out->fb;
        if(!out->enabled || !fb)continue;
        const struct vg_resource *resource=drm_bo_virtio(fb->obj[0]);
        uint64_t physical=drm_bo_page_physical(fb->obj[0],0);
        if(!resource || !physical || (fb->format->format!=DRM_FORMAT_XRGB8888 && fb->format->format!=DRM_FORMAT_ARGB8888) ||
           out->x>fb->width || out->y>fb->height ||
           out->mode.hdisplay>fb->width-out->x || out->mode.vdisplay>fb->height-out->y)continue;
        vg->fatal.pixels=paging_kernel_direct_map(physical);
        if(!vg->fatal.pixels)continue;
        vg->fatal.scanout_bo = fb->obj[0];
        vg->fatal.resource=resource->id;vg->fatal.width=out->mode.hdisplay;
        vg->fatal.height=out->mode.vdisplay;vg->fatal.pitch=fb->pitches[0];
        vg->fatal.x=out->x;vg->fatal.y=out->y;vg->fatal.scanout=i;vg->fatal.virgl=resource->virgl;
        vg->fatal.bind=false;vg->fatal.active=true;break;
    }
    if(!vg->fatal.active) {
        void *pixels;
        if(!vg_console_snapshot(vg, &pixels,&vg->fatal.resource,&vg->fatal.width,&vg->fatal.height))return;
        vg->fatal.pixels=pixels;vg->fatal.pitch=vg->fatal.width*4;vg->fatal.x=vg->fatal.y=vg->fatal.scanout=0;
        vg->fatal.bind=true;vg->fatal.virgl=false;vg->fatal.active=true;
    }
    for(uint32_t row=0;row<vg->fatal.height;++row){vg->fatal.left[row]=UINT32_MAX;vg->fatal.right[row]=0;}
}

/** @brief Copy an exact painted rectangle and retain a bounded row damage span.
 * @param x Boot-console left. @param y Top. @param width Width. @param height Height.
 * Fatal owner only; CPU backing stays retained forever after peers are stopped.
 */
void vg_panic_damage(struct drm_device *dev, uint32_t x,uint32_t y,uint32_t width,uint32_t height)
{
    struct vg_device *vg = to_vg(dev);
    const struct framebuffer *source=framebuffer_get();
    if(!vg->fatal.active || vg->fatal.failed || x>=vg->fatal.width || y>=vg->fatal.height ||
       x>=source->width || y>=source->height)return;
    if(width>vg->fatal.width-x)width=vg->fatal.width-x;
    if(width>source->width-x)width=source->width-x;
    if(height>vg->fatal.height-y)height=vg->fatal.height-y;
    if(height>source->height-y)height=source->height-y;
    for(uint32_t row=y;row<y+height;++row) {
        uint64_t offset = (uint64_t)(row + vg->fatal.y) * vg->fatal.pitch +
                          (uint64_t)(x + vg->fatal.x) * 4;
        for (uint32_t column = x; column < x + width;) {
            uint32_t pixels = x + width - column;
            uint32_t *dst;
            if (vg->fatal.scanout_bo) {
                uint64_t phys = drm_bo_page_physical(vg->fatal.scanout_bo, offset & PAGE_MASK);
                unsigned int within = offset & (PAGE_SIZE - 1);
                if (!phys) return;
                dst = paging_kernel_direct_map(phys + within);
                if (!dst) return;
                if (pixels > (PAGE_SIZE - within) / 4) pixels = (PAGE_SIZE - within) / 4;
            } else {
                dst = (void *)(vg->fatal.pixels + offset);
            }
            for (uint32_t k = 0; k < pixels; ++k)
                dst[k] = 0xff000000u | framebuffer_get_pixel_public(column + k, row);
            column += pixels;
            offset += (uint64_t)pixels * 4;
        }
        if(x<vg->fatal.left[row])vg->fatal.left[row]=x;
        if(x+width>vg->fatal.right[row])vg->fatal.right[row]=x+width;
    }
}

/** @brief Exchange one fatal packet without normal queue or request locks.
 * @param command Small kernel packet. @param bytes Exact packet bytes.
 * @return True only for a matching completed fence and successful response.
 * An unresponsive device permanently disables further fatal exchanges.
 */
static bool exchange(struct vg_device *vg, const void *command,uint32_t bytes)
{
    if(vg->fatal.failed || bytes>PANIC_REPLY_OFFSET || vg->next_fence==UINT64_MAX)return false;
    __builtin_memcpy(vg->fatal.command,command,bytes);
    struct virtio_gpu_ctrl_hdr *header=vg->fatal.command;
    struct virtio_gpu_ctrl_hdr *reply=(void *)((uint8_t *)vg->fatal.command+PANIC_REPLY_OFFSET);
    __builtin_memset(reply,0,sizeof(*reply));
    header->flags=VIRTIO_GPU_FLAG_FENCE;header->fence_id=++vg->next_fence;
    uint32_t length=0;
    int rc=virtio_queue_emergency(&vg->queues[0],
        (struct virtio_segment){vg->fatal.command_dma,bytes,false},
        (struct virtio_segment){vg->fatal.command_dma+PANIC_REPLY_OFFSET,sizeof(*reply),true},&length);
    if(rc || length<sizeof(*reply) || reply->type!=VIRTIO_GPU_RESP_OK_NODATA ||
       !(reply->flags&VIRTIO_GPU_FLAG_FENCE) || reply->fence_id!=header->fence_id) {
        vg->fatal.failed=true;return false;
    }
    return true;
}

/** @brief Upload painted row spans, preserving every other host-rendered pixel.
 * Fatal owner only; all DMA was allocated before panic, polling is bounded, and
 * no allocation, normal request callback, lock or user mapping is accessed.
 */
void vg_panic_present(struct drm_device *dev)
{
    struct vg_device *vg = to_vg(dev);
    if(!vg->fatal.active || vg->fatal.failed)return;
    if(vg->fatal.bind) {
        struct virtio_gpu_set_scanout bind={.hdr.type=VIRTIO_GPU_CMD_SET_SCANOUT,
            .r={0,0,vg->fatal.width,vg->fatal.height},.scanout_id=vg->fatal.scanout,.resource_id=vg->fatal.resource};
        if(!exchange(vg, &bind,sizeof(bind)))return;
        vg->fatal.bind=false;
    }
    for(uint32_t row=0;row<vg->fatal.height;) {
        if(vg->fatal.left[row]>=vg->fatal.right[row]){++row;continue;}
        uint32_t end=row+1;
        while(end<vg->fatal.height && vg->fatal.left[end]==vg->fatal.left[row] && vg->fatal.right[end]==vg->fatal.right[row])++end;
        struct virtio_gpu_rect rect={vg->fatal.x+vg->fatal.left[row],vg->fatal.y+row,
            vg->fatal.right[row]-vg->fatal.left[row],end-row};
        uint64_t offset=(uint64_t)rect.y*vg->fatal.pitch+(uint64_t)rect.x*4;
        if(vg->fatal.virgl) {
            struct virtio_gpu_transfer_host_3d transfer={.hdr.type=VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D,
                .box={rect.x,rect.y,0,rect.width,rect.height,1},.offset=offset,
                .resource_id=vg->fatal.resource,.stride=vg->fatal.pitch};
            if(!exchange(vg, &transfer,sizeof(transfer)))return;
        } else {
            struct virtio_gpu_transfer_to_host_2d transfer={.hdr.type=VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D,
                .r=rect,.offset=offset,.resource_id=vg->fatal.resource};
            if(!exchange(vg, &transfer,sizeof(transfer)))return;
        }
        struct virtio_gpu_resource_flush flush={.hdr.type=VIRTIO_GPU_CMD_RESOURCE_FLUSH,
            .r=rect,.resource_id=vg->fatal.resource};
        if(!exchange(vg, &flush,sizeof(flush)))return;
        for(uint32_t y=row;y<end;++y){vg->fatal.left[y]=UINT32_MAX;vg->fatal.right[y]=0;}
        row=end;
    }
}
