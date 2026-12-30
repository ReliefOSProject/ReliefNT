/* SPDX-License-Identifier: Apache-2.0 */
#include "kms.h"
#include <reliefnt/framebuffer.h>

#define VG_DIRTY_SPLIT_MAX 4u
/* Each additional 2D upload and flush must avoid at least 256 KiB of pixels. */
#define VG_DIRTY_SPLIT_SAVED_PIXELS (64u * 1024u)

static struct virtio_gpu_rect damage_rect(struct framebuffer_damage bounds)
{
    return (struct virtio_gpu_rect){bounds.x1,bounds.y1,bounds.x2-bounds.x1,bounds.y2-bounds.y1};
}

/** @brief Merge overlapping damage or upload widely separated rectangles separately. */
int vg_dirty_fb(struct drm_framebuffer *fb, struct drm_file *file, unsigned int flags,
                unsigned int color, struct drm_clip_rect *clips, unsigned int count)
{
    (void)file;
    (void)flags;
    (void)color;
    if (!count) return vg_resource_flush(fb->obj[0], (struct virtio_gpu_rect){0,0,fb->width,fb->height});
    int rc = 0;
    struct framebuffer_damage bounds={0};
    uint64_t pixels=0;
    bool separate=count>1 && count<=VG_DIRTY_SPLIT_MAX;
    if(!rc)for(unsigned i=0;i<count;++i) {
        struct drm_clip_rect r=clips[i];
        if(r.x1>=r.x2 || r.y1>=r.y2 || r.x2>fb->width || r.y2>fb->height) {
            rc=-EINVAL;
            break;
        }
        framebuffer_damage_union(&bounds,(struct framebuffer_damage){r.x1,r.y1,r.x2,r.y2});
        if(separate) {
            pixels+=(uint64_t)(r.x2-r.x1)*(r.y2-r.y1);
            for(unsigned j=0;j<i;++j) {
                struct drm_clip_rect a=clips[j];
                if(r.x1<a.x2 && a.x1<r.x2 && r.y1<a.y2 && a.y1<r.y2) {
                    separate=false;
                    break;
                }
            }
        }
    }
    if(rc)return rc;

    struct virtio_gpu_rect combined=damage_rect(bounds);
    if(separate && (uint64_t)combined.width*combined.height >=
       pixels+(uint64_t)(count-1)*VG_DIRTY_SPLIT_SAVED_PIXELS) {
        const struct vg_resource *resource=virtio_gpu_resource(fb->obj[0]);
        if(resource && !resource->virgl) {
            for(unsigned i=0;i<count;++i) {
                struct drm_clip_rect r=clips[i];
                rc=vg_resource_flush(fb->obj[0],damage_rect((struct framebuffer_damage){r.x1,r.y1,r.x2,r.y2}));
                if(rc)return rc;
            }
            return 0;
        }
    }
    return vg_resource_flush(fb->obj[0],combined);
}
