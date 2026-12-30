/* SPDX-License-Identifier: Apache-2.0 */
#include "kms.h"
#include <asm/processor.h>
#include <drm/drm_panic.h>
#include <reliefnt/paging.h>

#define PANIC_REPLY_OFFSET 256u

/** @brief Reserve coherent command/reply storage before DRIVER_OK.
 * @return Zero or errno. Init task context, no ordinary request can race this.
 */
int vg_panic_start(struct vg_device *vg)
{
    vg->fatal.command = dma_alloc_coherent(vg->dev, 4096, &vg->fatal.command_dma, GFP_KERNEL);
    return vg->fatal.command ? 0 : -ENOMEM;
}

/** @brief Consume fatal DMA only after hardware has acknowledged reset.
 * Task cleanup context, idempotent; unresettable devices retain all storage.
 */
void vg_panic_stop(struct vg_device *vg)
{
    if(vg->vqs_ready)return;
    dma_free_coherent(vg->dev, 4096, vg->fatal.command, vg->fatal.command_dma);
    vg->fatal=(__typeof__(vg->fatal)){0};
}

/* The scanout can span discontiguous GEM pages. With set_pixel installed
 * the map describes the retained tiled or scatter/gather backing. */
static void vg_panic_set_pixel(struct drm_scanout_buffer *sb, unsigned int x, unsigned int y, u32 color)
{
    struct vg_panic *fatal = sb->map[0].vaddr;
    uint64_t offset = (uint64_t)(y + fatal->y) * fatal->pitch + (x + fatal->x) * 4ULL;
    uint32_t *dst;
    if (fatal->scanout_bo) {
        struct drm_gem_shmem_object *shmem = to_drm_gem_shmem_obj(fatal->scanout_bo);
        if (offset >= fatal->scanout_bo->size || !shmem->pages) return;
        struct page *page = shmem->pages[offset >> PAGE_SHIFT];
        if (!page) return;
        dst = (void *)((u8 *)page_address(page) + (offset & ~PAGE_MASK));
    } else {
        dst = (void *)(fatal->pixels + offset);
    }
    *dst = color;
    if (x < fatal->left[y]) fatal->left[y] = x;
    if (x + 1 > fatal->right[y]) fatal->right[y] = x + 1;
}

/** @brief Select the actual primary's retained backing with all peer CPUs stopped. */
int vg_get_scanout_buffer(struct drm_plane *plane, struct drm_scanout_buffer *sb)
{
    struct vg_device *vg = to_vg(plane->dev);
    struct virtio_gpu_output *pipe = container_of(plane, struct virtio_gpu_output, primary);
    unsigned int i = drm_crtc_index(&pipe->crtc);
    struct vg_panic *fatal = &vg->fatal;
    if (!vg->ready || vg->fault || !vg->vqs_ready || !fatal->command ||
        fatal->failed || i >= vg->scanout_count) return -ENODEV;
    const struct virtio_gpu_output *out = &vg->outputs[i];
    const struct drm_framebuffer *fb = out->fb;
    fatal->active = false;
    fatal->scanout_bo = NULL;
    fatal->scanout = i;
    if (out->enabled && fb) {
        const struct vg_resource *resource = virtio_gpu_resource(fb->obj[0]);
        if (!resource || (fb->format->format != DRM_FORMAT_XRGB8888 &&
                          fb->format->format != DRM_FORMAT_ARGB8888) ||
            out->x > fb->width || out->y > fb->height ||
            out->mode.hdisplay > fb->width - out->x ||
            out->mode.vdisplay > fb->height - out->y) return -EINVAL;
        fatal->scanout_bo = fb->obj[0];
        fatal->resource = resource->id;
        fatal->width = out->mode.hdisplay;
        fatal->height = out->mode.vdisplay;
        fatal->pitch = fb->pitches[0];
        fatal->x = out->x;
        fatal->y = out->y;
        fatal->virgl = resource->virgl;
        fatal->bind = false;
        sb->format = fb->format;
    } else {
        void *pixels;
        if (i || !vg_console_snapshot(vg, &pixels, &fatal->resource, &fatal->width,
                                      &fatal->height)) return -ENODEV;
        fatal->pixels = pixels;
        fatal->pitch = fatal->width * 4;
        fatal->x = fatal->y = 0;
        fatal->virgl = false;
        fatal->bind = true;
        sb->format = drm_format_info(DRM_FORMAT_XRGB8888);
    }
    if (fatal->height > VG_MAX_HEIGHT || fatal->width > VG_MAX_WIDTH) return -EINVAL;
    for (u32 row = 0; row < fatal->height; ++row) {
        fatal->left[row] = UINT32_MAX;
        fatal->right[row] = 0;
    }
    fatal->active = true;
    sb->width = fatal->width;
    sb->height = fatal->height;
    sb->pitch[0] = fatal->pitch;
    iosys_map_set_vaddr(&sb->map[0], fatal);
    sb->set_pixel = vg_panic_set_pixel;
    return 0;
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
    struct scatterlist out, in, *sgs[] = { &out, &in };
    sg_init_one(&out, header, bytes);
    sg_dma_address(&out) = vg->fatal.command_dma;
    sg_dma_len(&out) = bytes;
    sg_init_one(&in, reply, sizeof(*reply));
    sg_dma_address(&in) = vg->fatal.command_dma + PANIC_REPLY_OFFSET;
    sg_dma_len(&in) = sizeof(*reply);
    struct virtio_gpu_vq *q = &vg->ctrlq;
    if (!spin_trylock(&q->qlock))
        return false;
    /* Other CPUs have stopped. Never call normal request callbacks here. */
    while (q->vq->num_free < 2 && virtqueue_get_buf(q->vq, &length))
        cpu_relax();
    int rc = virtqueue_add_sgs(q->vq, sgs, 1, 1, &vg->fatal, GFP_ATOMIC);
    if (!rc) {
        rc = -ETIMEDOUT;
        virtqueue_kick(q->vq);
        for (unsigned int i = 0; i < 1000000; ++i) {
            if (virtqueue_get_buf(q->vq, &length) == &vg->fatal) {
                rc = 0;
                break;
            }
            if (virtqueue_is_broken(q->vq))
                break;
            cpu_relax();
        }
    }
    spin_unlock(&q->qlock);
    if(rc || length<sizeof(*reply) || reply->type!=VIRTIO_GPU_RESP_OK_NODATA ||
       !(reply->flags&VIRTIO_GPU_FLAG_FENCE) || reply->fence_id!=header->fence_id) {
        vg->fatal.failed=true;return false;
    }
    return true;
}

/** @brief Upload painted row spans, preserving every other host-rendered pixel.
 * Fatal owner only; all DMA was allocated before panic, polling is bounded, and
 * the queue trylock never waits for an interrupted CPU.
 */
void vg_panic_flush(struct drm_plane *plane)
{
    struct vg_device *vg = to_vg(plane->dev);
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
