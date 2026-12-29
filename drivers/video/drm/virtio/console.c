/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <reliefnt/framebuffer.h>


/** @brief Convert only damaged boot pixels into the retained 2D backing.
 * @param rect Valid damage bounds in destination resource coordinates.
 * Caller holds execution ownership; no GPU command occurs during the copy.
 */
static void copy_pixels(struct vg_device *vg, struct virtio_gpu_rect rect)
{
    const struct framebuffer *fb=framebuffer_get();
    uint32_t *pixels=vg->console.pixels;
    bool native=fb->available && fb->pixels && fb->bytes_per_pixel==4 &&
        fb->red_field_position==16 && fb->green_field_position==8 && !fb->blue_field_position &&
        fb->red_mask_size==8 && fb->green_mask_size==8 && fb->blue_mask_size==8 &&
        rect.x+rect.width<=fb->width && rect.y+rect.height<=fb->height;
    for(uint32_t y=rect.y;y<rect.y+rect.height;++y) {
        uint32_t *dst=pixels+(size_t)y*vg->console.width+rect.x;
        if(native) {
            const uint8_t *src=(const uint8_t *)fb->pixels+(size_t)y*fb->pitch+rect.x*4u;
            /* The boot pixels may live in uncached MMIO. Read native words. */
            size_t count=rect.width;
            __asm__ volatile("cld; rep movsl" : "+D"(dst), "+S"(src), "+c"(count)
                             : : "memory", "cc");
        } else {
            for(uint32_t x=0;x<rect.width;++x)
                dst[x]=framebuffer_get_pixel_public(rect.x+x,y);
        }
    }
}

/** @brief Preallocate the text console independently of any user GEM namespace.
 * @return Zero or errno. Init context before vg->ready; cleanup follows reset.
 */
int vg_console_start(struct vg_device *vg)
{
    const struct framebuffer *fb=framebuffer_get();
    if(!fb->available || !fb->pixels || !fb->width || !fb->height ||
       fb->width>VG_MAX_WIDTH || fb->height>VG_MAX_HEIGHT)return 0;
    vg->console.pixels = dma_alloc_coherent(vg->dev, (size_t)fb->width * fb->height * 4,
                                         &vg->console.pixels_dma, GFP_KERNEL);
    if (!vg->console.pixels) return -ENOMEM;
    vg->console.width=fb->width;vg->console.height=fb->height;
    vg->console.resource=++vg->next_resource;
    struct virtio_gpu_resource_create_2d create={
        .hdr.type=VIRTIO_GPU_CMD_RESOURCE_CREATE_2D,.resource_id=vg->console.resource,
        .format=VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM,.width=fb->width,.height=fb->height};
    int rc=vg_command(vg, &create,sizeof(create),NULL,0,VIRTIO_GPU_RESP_OK_NODATA);
    if(rc)return rc;
    struct {struct virtio_gpu_resource_attach_backing command;struct virtio_gpu_mem_entry entry;} attach={
        .command={.hdr.type=VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING,
            .resource_id=vg->console.resource,.nr_entries=1},
        .entry={.addr=vg->console.pixels_dma,.length=vg->console.width*vg->console.height*4}};
    return vg_command(vg, &attach,sizeof(attach),NULL,0,VIRTIO_GPU_RESP_OK_NODATA);
}

/** @brief Release the kernel text surface after observed device reset only.
 * Task context; the module cleanup ledger preserves this storage on failure.
 */
void vg_console_stop(struct vg_device *vg)
{
    if(vg->transport.live)return;
    dma_free_coherent(vg->dev, (size_t)vg->console.width * vg->console.height * 4,
                      vg->console.pixels, vg->console.pixels_dma);
    vg->console=(__typeof__(vg->console)){0};
}

/** @brief Read the permanent console surface after fatal execution takes over.
 * @param pixels CPU pointer output. @param resource Host ID output.
 * @param width Surface width output. @param height Surface height output.
 * @return True for a completely initialized surface; no reference escapes a
 * resumable execution path. Cleanup cannot run after the fatal owner parks peers.
 */
bool vg_console_snapshot(struct vg_device *vg, void **pixels,uint32_t *resource,uint32_t *width,uint32_t *height)
{
    if(!vg->console.pixels || !vg->console.resource || !vg->console.width || !vg->console.height)return false;
    *pixels=vg->console.pixels;*resource=vg->console.resource;
    *width=vg->console.width;*height=vg->console.height;return true;
}

/** @brief Upload current text pixels, restoring scanout zero on a VT handoff.
 * @param restore True to bind this console; false only refreshes an active one.
 * @return Zero or hardware errno. Task context, never called from a console IRQ.
 */
int vg_console_update(struct vg_device *vg, bool restore)
{
    if(!vg->console.resource || vg->fault || !vg->transport.live)return 0;
    if(vg_kms_active(vg->drm)) {
        vg->console.active=false;
        vg->console.restore_pending=false;
        vg->console.pending=(struct framebuffer_damage){0};
        return 0;
    }
    vg->console.restore_pending |= restore;
    if(!vg->console.active && !vg->console.restore_pending)return 0;
    struct framebuffer_damage damage;
    if(framebuffer_take_damage(&vg->console.generation,&damage)) {
        if(damage.x2>vg->console.width)damage.x2=vg->console.width;
        if(damage.y2>vg->console.height)damage.y2=vg->console.height;
        if(damage.x1<damage.x2 && damage.y1<damage.y2)
            framebuffer_damage_union(&vg->console.pending,damage);
    }
    if(vg->console.restore_pending)
        vg->console.pending=(struct framebuffer_damage){0,0,vg->console.width,vg->console.height};
    if(vg->console.pending.x1==vg->console.pending.x2)return 0;
    damage=vg->console.pending;
    struct virtio_gpu_rect rect={damage.x1,damage.y1,damage.x2-damage.x1,damage.y2-damage.y1};
    copy_pixels(vg, rect);
    struct virtio_gpu_transfer_to_host_2d upload={.hdr.type=VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D,
        .r=rect,.resource_id=vg->console.resource,.offset=((uint64_t)rect.y*vg->console.width+rect.x)*4};
    int rc=vg_command(vg, &upload,sizeof(upload),NULL,0,VIRTIO_GPU_RESP_OK_NODATA);
    if(!rc && vg->console.restore_pending)rc=vg_scanout(vg, 0,vg->console.resource,rect);
    struct virtio_gpu_resource_flush flush={.hdr.type=VIRTIO_GPU_CMD_RESOURCE_FLUSH,
        .r=rect,.resource_id=vg->console.resource};
    if(!rc)rc=vg_command(vg, &flush,sizeof(flush),NULL,0,VIRTIO_GPU_RESP_OK_NODATA);
    if(!rc) {
        vg->console.active=true;
        vg->console.restore_pending=false;
        vg->console.pending=(struct framebuffer_damage){0};
    }
    return rc;
}
