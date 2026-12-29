/* SPDX-License-Identifier: Apache-2.0 */
#include "kms.h"
#include <reliefnt/console.h>
#include <reliefnt/time.h>
#include <reliefnt/deferred.h>
#include <reliefnt/module.h>

/* Only the unload ledger is shared. Commands and IRQs always carry their
 * exact controller. A failed reset keeps a transport reference for retry. */
static struct vg_device *active_devices;
static bool cleanup_registered;

/** @brief Stop DMA and mark outstanding work failed without releasing callbacks.
 * @param error Negative request status. @return Zero or reset errno.
 * Task/execution ownership excludes submission; IRQ dispatch drains before reset.
 */
int vg_device_fault(struct vg_device *vg, int error)
{
    __atomic_store_n(&vg->fault,true,__ATOMIC_RELEASE);
    int rc=vg->transport.common ? virtio_pci_reset(&vg->transport) : 0;
    if(!rc)for(struct vg_request *r=vg->requests;r;r=r->next) {
        if(!__atomic_load_n(&r->done,__ATOMIC_ACQUIRE)) {
            r->result=error;__atomic_store_n(&r->done,true,__ATOMIC_RELEASE);
        }
    }
    return rc;
}

/** @brief Refuse module teardown while any transport can still DMA. */
static int quiesce(void *context)
{
    (void)context;
    for (struct vg_device *gpu = active_devices; gpu; gpu = gpu->next) {
        int rc = vg_device_fault(gpu, -EIO);
        if (rc) return rc;
    }
    return 0;
}

static void release(void *context)
{
    (void)context;
    while (active_devices)
        vg_device_stop(active_devices->drm);
    cleanup_registered = false;
}

/** @brief Coalesce graphics work after draining completions and config events.
 * @param context Retained controller; IRQ context, no allocation or sleep.
 */
static void interrupt(void *context)
{
    struct vg_device *vg = context;
    vg_poll(vg);
    if (*(volatile uint32_t *)(vg->transport.config) & VIRTIO_GPU_EVENT_DISPLAY)
        __atomic_store_n(&vg->display_changed,true,__ATOMIC_RELEASE);
    kernel_deferred_schedule(DEFERRED_GRAPHICS);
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
    if (vg->transport.features & (1ULL << VIRTIO_GPU_F_EDID)) {
        for(unsigned i=0;i<vg->scanout_count;++i) {
            vg->edid[i]=(struct virtio_gpu_resp_edid){0};
            if(!display.pmodes[i].enabled)continue;
            struct virtio_gpu_cmd_get_edid request={.hdr.type=VIRTIO_GPU_CMD_GET_EDID,.scanout=i};
            struct virtio_gpu_resp_edid edid;
            rc=vg_command(vg, &request,sizeof(request),&edid,sizeof(edid),VIRTIO_GPU_RESP_OK_EDID);
            if(rc || edid.size<128 || edid.size>sizeof(edid.edid) || (edid.size&127)) continue;
            static const uint8_t magic[]={0,255,255,255,255,255,255,0};
            if(__builtin_memcmp(edid.edid,magic,sizeof(magic)))continue;
            bool valid=true;
            for(unsigned block=0;block<edid.size;block+=128) {
                uint8_t checksum=0;for(unsigned j=0;j<128;++j)checksum+=edid.edid[block+j];
                if(checksum)valid=false;
            }
            if(valid)vg->edid[i]=edid;
        }
    }
    *(volatile uint32_t *)(vg->transport.config+4)=VIRTIO_GPU_EVENT_DISPLAY;
    struct drm_device *dev = vg->drm;
    if (vg->ready && dev->registered) {
        rc = vg_modeset_refresh(dev);
        if (rc)
            return rc;
        drm_device_hotplug(dev);
    }
    return 0;
}

/** @brief Initialize a matched modern VirtIO GPU independently of boot VGA.
 * @param dev Unpublished card. @param id Driver ID entry. @return Zero or initialization errno.
 * Task context; only negotiated VirGL and EDID features are exposed.
 */
int vg_device_probe(struct drm_device *dev, const struct pci_device_id *id)
{
    (void)id;
    struct pci_dev *pdev = to_pci_dev(dev->dev);
    struct pci_device pci = pci_native_identity(pdev);
    struct vg_device *vg = to_vg(dev);
    int rc;
    if (!cleanup_registered) {
        rc = module_add_resource(THIS_MODULE, quiesce, release, NULL);
        if (rc) return rc;
        cleanup_registered = true;
    }
    rc = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
    if (rc) return rc;
    vg->dev = &pdev->dev;
    rc=virtio_pci_open(&vg->transport,pdev,(1ULL<<VIRTIO_GPU_F_VIRGL)|(1ULL<<VIRTIO_GPU_F_EDID));
    if (rc && !vg->transport.common) return rc;
    drm_dev_get(dev);
    vg->next = active_devices;
    active_devices = vg;
    if (rc) goto failed;
    if(vg->transport.mappings[3].length<sizeof(struct virtio_gpu_config)){rc=-EINVAL;goto failed;}
    virtio_pci_interrupt_prepare(&vg->transport,interrupt,vg);
    rc=virtio_pci_queue_create(&vg->transport,&vg->queues[0],0,256);if(rc)goto failed;
    rc=virtio_pci_queue_create(&vg->transport,&vg->queues[1],1,64);if(rc)goto failed;
    rc=vg_panic_start(vg);if(rc)goto failed;
    rc=virtio_pci_ready(&vg->transport);if(rc)goto failed;
    vg->virgl=!!(vg->transport.features&(1ULL<<VIRTIO_GPU_F_VIRGL));
    vg->scanout_count=*(volatile uint32_t *)(vg->transport.config+8);
    if(vg->scanout_count>VIRTIO_GPU_MAX_SCANOUTS)vg->scanout_count=VIRTIO_GPU_MAX_SCANOUTS;
    unsigned count=*(volatile uint32_t *)(vg->transport.config+12);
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
    if (!drm_device_get()) {
        rc = vg_console_start(vg);
        if (rc) goto failed;
    }
    vg->ready=true;
    console_info("[virtio-gpu] ready %02x:%02x.%u outputs=%u virgl=%u capsets=%u irq=%s\n",
        pci.bus,pci.slot,pci.function,vg->scanout_count,vg->virgl,vg->capset_count,
        vg->transport.irq_mode==1 ? "msix" : vg->transport.irq_mode==2 ? "msi" : "poll");
    kernel_deferred_schedule(DEFERRED_GRAPHICS);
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
    if (!vg || !vg->transport.common) return;
    vg->ready = false;
    if ((!vg->fault || vg->transport.live) && vg_device_fault(vg, -EIO)) return;
    while(vg->requests) {
        struct vg_request *r=vg->requests;r->done=true;r->result=-EIO;
        if(r->complete)r->complete(r);vg_request_free(r);
    }
    for (unsigned i = 0; i < vg->scanout_count; ++i) {
        vg_output_unbind(vg, i);
        drm_gem_object_put(vg->outputs[i].cursor);
        vg->outputs[i] = (struct vg_output){0};
    }
    vg_console_stop(vg);
    vg_panic_stop(vg);
    (void)virtio_pci_queue_destroy(&vg->transport,&vg->queues[1]);
    (void)virtio_pci_queue_destroy(&vg->transport,&vg->queues[0]);
    virtio_pci_close(&vg->transport);
    struct vg_device **link = &active_devices;
    while (*link && *link != vg) link = &(*link)->next;
    if (*link) {
        *link = vg->next;
        vg->next = NULL;
        drm_dev_put(dev);
    }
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
    if(timed_out || (vg->fault && vg->transport.live))(void)vg_device_fault(vg, -EIO);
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
