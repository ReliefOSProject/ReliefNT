/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/compiler.h>
#include "kms.h"
#include <reliefnt/console.h>
#include <reliefnt/time.h>
/** @brief Stop DMA and mark outstanding work failed without releasing callbacks.
 * @param error Negative request status. @return Zero or reset errno.
 * Task/execution ownership excludes submission; IRQ dispatch drains before reset.
 */
int vg_device_fault(struct vg_device *vg, int error)
{
    __atomic_store_n(&vg->fault,true,__ATOMIC_RELEASE);
    virtio_reset_device(vg->vdev);
    int rc = vg->vdev->config->get_status(vg->vdev) ? -EIO : 0;
    if (!rc)
        WRITE_ONCE(vg->vqs_ready, false);
    if(!rc)for(struct vg_request *r=vg->requests;r;r=r->next) {
        if(!__atomic_load_n(&r->done,__ATOMIC_ACQUIRE)) {
            r->result=error;__atomic_store_n(&r->done,true,__ATOMIC_RELEASE);
        }
    }
    return rc;
}

/** @brief Service the console and commands even on polling-only hardware. */
static void virtio_gpu_dequeue_ctrl_func(struct work_struct *work)
{
    struct vg_device *vg = container_of(to_delayed_work(work), struct vg_device, retire_work);
    if (!READ_ONCE(vg->ready)) return;
    vg_process_retirements(vg->drm, 64);
    if (READ_ONCE(vg->ready))
        schedule_delayed_work(&vg->retire_work, 1);
}

static void virtio_gpu_dequeue(struct virtqueue *vq)
{
    struct drm_device *dev = READ_ONCE(vq->vdev->priv);
    if (!dev)
        return;
    struct vg_device *vg = to_vg(dev);
    if (READ_ONCE(vg->ready))
        schedule_delayed_work(&vg->retire_work, 0);
}

void virtio_gpu_config_changed(struct virtio_device *vdev)
{
    struct drm_device *dev = READ_ONCE(vdev->priv);
    if (!dev)
        return;
    struct vg_device *vg = to_vg(dev);
    u32 events;
    virtio_cread_le(vdev, struct virtio_gpu_config, events_read, &events);
    if (events & VIRTIO_GPU_EVENT_DISPLAY) {
        WRITE_ONCE(vg->display_changed, true);
        if (READ_ONCE(vg->ready))
            schedule_delayed_work(&vg->retire_work, 0);
    }
}

/** @brief Refresh host-advertised outputs and validated EDID blocks.
 * @return Zero or errno. Task context; no unvalidated EDID is published.
 */
int vg_display_refresh(struct vg_device *vg)
{
    struct virtio_gpu_ctrl_hdr command={.type=VIRTIO_GPU_CMD_GET_DISPLAY_INFO};
    struct virtio_gpu_resp_display_info display;
    int rc=vg_command(vg, &command,sizeof(command),&display,sizeof(display),VIRTIO_GPU_RESP_OK_DISPLAY_INFO);
    if(rc)return rc;
    vg->display=display;
    if (virtio_has_feature(vg->vdev, VIRTIO_GPU_F_EDID)) {
        for(unsigned i=0;i<vg->scanout_count;++i) {
            vg->edid[i]=(struct virtio_gpu_resp_edid){0};
            if(!display.pmodes[i].enabled)continue;
            struct virtio_gpu_cmd_get_edid request={.hdr.type=VIRTIO_GPU_CMD_GET_EDID,.scanout=i};
            struct virtio_gpu_resp_edid edid;
            rc=vg_command(vg, &request,sizeof(request),&edid,sizeof(edid),VIRTIO_GPU_RESP_OK_EDID);
            if (!rc && edid.size <= sizeof(edid.edid)) vg->edid[i] = edid;
        }
    }
    u32 clear = VIRTIO_GPU_EVENT_DISPLAY;
    virtio_cwrite_le(vg->vdev, struct virtio_gpu_config, events_clear, &clear);
    struct drm_device *dev = vg->drm;
    if (vg->ready && dev->registered) {
        rc = vg_modeset_refresh(dev);
        if (rc)
            return rc;
        drm_kms_helper_hotplug_event(dev);
    }
    return 0;
}

/** @brief Initialize a matched modern VirtIO GPU independently of boot VGA.
 * @param dev Unpublished card. @param vdev Matched VirtIO device. @return Zero or initialization errno.
 * Task context; only negotiated VirGL and EDID features are exposed.
 */
int vg_device_probe(struct drm_device *dev, struct virtio_device *vdev)
{
    struct vg_device *vg = to_vg(dev);
    struct virtqueue *vqs[2];
    /* Keep control submissions allocation-free for the panic plane. */
    struct virtqueue_info info[] = {
        { .name = "control", .callback = virtio_gpu_dequeue, .ctx = true },
        { .name = "cursor", .callback = virtio_gpu_dequeue },
    };
    INIT_DELAYED_WORK(&vg->retire_work, virtio_gpu_dequeue_ctrl_func);
    vg->vdev = vdev;
    vg->dev = vdev->dev.parent;
    vg->fence_context = dma_fence_context_alloc(1);
    spin_lock_init(&vg->ctrlq.qlock);
    spin_lock_init(&vg->cursorq.qlock);
    int rc = virtio_find_vqs(vdev, 2, vqs, info, NULL);
    if (rc)
        return rc;
    vg->ctrlq.vq = vqs[0];
    vg->cursorq.vq = vqs[1];
    drm_dev_get(dev);
    rc = virtqueue_set_dma_premapped(vg->ctrlq.vq);
    if (!rc)
        rc = virtqueue_set_dma_premapped(vg->cursorq.vq);
    if (!rc)
        rc = vg_panic_start(vg);
    if (rc)
        goto failed;
    virtio_device_ready(vdev);
    WRITE_ONCE(vg->vqs_ready, true);
    vg->virgl = virtio_has_feature(vdev, VIRTIO_GPU_F_VIRGL);
    virtio_cread_le(vdev, struct virtio_gpu_config, num_scanouts, &vg->scanout_count);
    if (vg->scanout_count > VIRTIO_GPU_MAX_SCANOUTS)
        vg->scanout_count = VIRTIO_GPU_MAX_SCANOUTS;
    u32 count;
    virtio_cread_le(vdev, struct virtio_gpu_config, num_capsets, &count);
    if(count>VG_MAX_CAPSETS)count=VG_MAX_CAPSETS;
    for(unsigned i=0;vg->virgl && i<count;++i) {
        struct virtio_gpu_get_capset_info command={.hdr.type=VIRTIO_GPU_CMD_GET_CAPSET_INFO,.capset_index=i};
        struct virtio_gpu_resp_capset_info info;
        rc=vg_command(vg, &command,sizeof(command),&info,sizeof(info),VIRTIO_GPU_RESP_OK_CAPSET_INFO);
        if(rc)goto failed;
        if((info.capset_id!=VIRTIO_GPU_CAPSET_VIRGL && info.capset_id!=VIRTIO_GPU_CAPSET_VIRGL2) ||
            !info.capset_max_size || info.capset_max_size>1048576)continue;
        vg->capsets[vg->capset_count++]=(struct vg_capset){info.capset_id,info.capset_max_version,info.capset_max_size};
    }
    if(vg->virgl && !vg->capset_count){rc=-EOPNOTSUPP;goto failed;}
    rc=vg_display_refresh(vg);if(rc)goto failed;
    if (!dev->primary->index) {
        rc = vg_console_start(vg);
        if (rc) goto failed;
    }
    WRITE_ONCE(vg->ready, true);
    console_info("[virtio-gpu] ready %s outputs=%u virgl=%u capsets=%u\n",
                 virtio_bus_name(vdev), vg->scanout_count, vg->virgl, vg->capset_count);
    if (READ_ONCE(vg->ready)) schedule_delayed_work(&vg->retire_work, 0);
    return 0;
failed:
    vg_device_stop(dev);return rc;
}

/** @brief Reset hardware before consuming any remaining ring or DMA allocation.
 * Exit/failed-init task context; unresettable devices retain all allocations.
 */
void vg_device_stop(struct drm_device *dev)
{
    struct vg_device *vg = to_vg(dev);
    if (!vg || !vg->ctrlq.vq) return;
    WRITE_ONCE(vg->ready, false);
    cancel_delayed_work_sync(&vg->retire_work);
    if ((!vg->fault || vg->vqs_ready) && vg_device_fault(vg, -EIO)) return;
    vg->vdev->config->del_vqs(vg->vdev);
    vg->cursorq.vq = vg->ctrlq.vq = NULL;
    while(vg->requests) {
        struct vg_request *r=vg->requests;r->done=true;r->result=-EIO;
        if(r->complete)r->complete(r);vg_request_free(r);
    }
    for (unsigned i = 0; i < vg->scanout_count; ++i) {
        vg_output_unbind(vg, i);
        drm_gem_object_put(vg->outputs[i].cursor);
        vg->outputs[i] = (struct virtio_gpu_output){0};
    }
    vg_console_stop(vg);
    vg_panic_stop(vg);
    drm_dev_put(dev);
}

/** @brief Retire asynchronous submissions and service coalesced display changes.
 * @param budget Work target. @return Actual requests retired; task/execution
 * context, request-specific resource callbacks never run inside an IRQ lock.
 */
uint32_t vg_process_retirements(struct drm_device *dev, uint32_t budget)
{
    struct vg_device *vg = to_vg(dev);
    if(!vg->ready || vg->reaping)return 0;
    vg->reaping=true;
    vg_poll(vg);unsigned count=0;
    uint64_t now=vg_clock_us();
    bool timed_out=false;
    for(struct vg_request *r=vg->requests;r;r=r->next)
        if(!__atomic_load_n(&r->done,__ATOMIC_ACQUIRE) && now-r->submitted_us>=3000000)timed_out=true;
    if(timed_out || (vg->fault && vg->vqs_ready))(void)vg_device_fault(vg, -EIO);
    while(count<budget+2) {
        struct vg_request *r=vg->requests;
        while(r && (!r->automatic || !__atomic_load_n(&r->done,__ATOMIC_ACQUIRE)))r=r->next;
        if(!r)break;
        /* A final BO put may synchronously add and consume control requests.
         * Restart the search after each callback; never retain a list cursor
         * across resource teardown or a recursively completed host command. */
        if(r->complete)r->complete(r);
        vg_request_free(r);++count;
    }
    if(!vg->fault) {
        if(__atomic_exchange_n(&vg->display_changed,false,__ATOMIC_ACQ_REL)) (void)vg_display_refresh(vg);
        (void)vg_console_update(vg, false);
    }
    vg->reaping=false;return count;
}
