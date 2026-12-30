/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_VIRTGPU_INTERNAL_H
#define RELIEFNT_VIRTGPU_INTERNAL_H
#include <linux/workqueue.h>
#include <drm/drm_client.h>
#include "../drm_internal.h"
#include <linux/slab.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_prime.h>
#include <reliefnt/framebuffer.h>
#include <linux/virtio_config.h>
#include <linux/dma-mapping.h>
#include <linux/dma-resv.h>
#include <linux/virtio_gpu.h>
#include <drm/virtgpu_drm.h>
#include <drm/drm_mode.h>

#define VG_MAX_CAPSETS 16u
#define VG_MAX_COMMAND (16u * 1024u * 1024u)
#define VG_MAX_RESOURCES 4096u
#define VG_MAX_WIDTH 8192u
#define VG_MAX_HEIGHT 8192u

struct vg_device;
struct vg_request {
    struct vg_device *gpu;
    struct vg_request *next;
    void *command;
    dma_addr_t dma_handle;
    uint32_t command_bytes, allocation_bytes;
    struct virtio_gpu_ctrl_hdr *response;
    uint64_t fence, submitted_us;
    uint32_t response_bytes, used_bytes, expected;
    uint32_t context;
    int result;
    bool done, automatic, pinned, cursor;
    void (*complete)(struct vg_request *request);
    void *private;
};
struct vg_capset { uint32_t id, version, size; };
struct virtio_gpu_output {
    struct drm_crtc crtc;
    struct drm_plane primary, cursor_plane;
    struct drm_encoder encoder;
    struct drm_connector connector;
    struct drm_framebuffer *fb;
    struct drm_display_mode mode;
    struct drm_gem_object *cursor;
    uint32_t hot_x, hot_y, x, y, sequence;
    bool enabled;
};
struct vg_console {
    void *pixels;
    dma_addr_t pixels_dma;
    uint32_t resource,width,height;
    uint64_t generation;
    struct framebuffer_damage pending;
    bool active, restore_pending;
};
struct vg_panic {
    struct drm_gem_object *scanout_bo;
    void *command;
    dma_addr_t command_dma;
    uint8_t *pixels;
    uint32_t resource,width,height,pitch,x,y,scanout;
    uint32_t left[VG_MAX_HEIGHT],right[VG_MAX_HEIGHT];
    bool active,virgl,bind,failed;
};
struct virtio_gpu_vq {
    struct virtqueue *vq;
    spinlock_t qlock;
};
struct vg_device {
    struct drm_client_dev client;
    struct delayed_work retire_work;
    struct drm_device *drm;
    struct virtio_gpu_output outputs[VIRTIO_GPU_MAX_SCANOUTS];
    struct vg_console console;
    struct vg_panic fatal;
    struct device *dev;
    struct virtio_device *vdev;
    struct virtio_gpu_vq ctrlq, cursorq;
    bool vqs_ready;
    struct vg_request *requests;
    struct vg_capset capsets[VG_MAX_CAPSETS];
    struct virtio_gpu_resp_display_info display;
    struct virtio_gpu_resp_edid edid[VIRTIO_GPU_MAX_SCANOUTS];
    u64 fence_context, fence_seqno;
    uint64_t next_fence;
    uint32_t next_resource, next_context, capset_count, scanout_count, request_count;
    bool ready, virgl, fault, resetting, display_changed, reaping;
};
struct vg_resource {
    struct vg_device *gpu;
    uint32_t id, width, height, depth, format, target, levels, array_size;
    uint32_t stride;
    bool virgl, attached;
    uint64_t last_fence;
    int error;
    struct vg_file_resource *contexts;
};
struct dma_fence *virtio_gpu_fence_create(u64 context, u64 seqno);
struct virtio_gpu_object {
    struct drm_gem_shmem_object base;
    struct vg_resource resource;
};
#define gem_to_virtio_gpu_obj(obj) container_of(obj, struct virtio_gpu_object, base.base)
struct drm_gem_object *virtio_gpu_object_create(struct drm_device *dev, size_t size);
struct drm_gem_object *virtio_gpu_gem_prime_import_sg_table(struct drm_device *dev,
                                   struct dma_buf_attachment *attach, struct sg_table *sgt);

struct vg_file_resource {
    struct vg_file_resource *next, *resource_next;
    struct vg_resource *resource;
    struct vg_file *owner;
};
struct vg_file {
    uint32_t context;
    struct vg_file_resource *resources;
};

static inline struct vg_file *vg_file_priv(const struct drm_file *file)
{
    return file->driver_priv;
}

static inline struct vg_device *to_vg(const struct drm_device *dev)
{
    return dev->dev_private;
}

/** @brief Discover/initialize one modern GPU; task context, no borrowed identity.
 * @param dev Unpublished card. @param id Driver ID entry. @return Zero or device/protocol errno.
 */
int vg_device_probe(struct drm_device *dev, struct virtio_device *vdev);
void virtio_gpu_config_changed(struct virtio_device *vdev);
/** @brief Reset and release hardware only after all external provider users drain. */
void vg_device_stop(struct drm_device *dev);
/** @brief Fault/reset the GPU and complete requests only after observed DMA stop.
 * @param error Negative completion result. @return Zero if reset stopped DMA,
 * otherwise a negative errno with all exposed pages and callbacks retained.
 * Task/execution context; no resource callbacks or allocations under IRQ locks.
 */
int vg_device_fault(struct vg_device *vg, int error);
/** @brief Poll completions and retire bounded work from the execution owner.
 * @param budget Desired retirement count. @return Work retired.
 */
uint32_t vg_process_retirements(struct drm_device *dev, uint32_t budget);
/** @brief Allocate/stage a kernel command in owned coherent storage.
 * @param command Kernel packet or NULL for zero-filled staging. @param bytes Packet length.
 * @param response_bytes Response capacity, zero for cursorq. @param expected
 * Expected response type. @param cursor Use independent cursor queue.
 * @return Owned request or NULL. Task/execution context, no user pointer escapes.
 */
struct vg_request *vg_request_create(struct vg_device *vg, const void *command, uint32_t bytes,
    uint32_t response_bytes, uint32_t expected, bool cursor);
/** @brief Submit a staged request, keeping all DMA and its module pin alive.
 * @param request Owned prepared request. @return Zero or submission errno.
 */
int vg_request_submit(struct vg_request *request);
/** @brief Poll one synchronous request; timeout resets before releasing DMA.
 * @param request Submitted request. @return Zero or protocol/device errno.
 */
int vg_request_wait(struct vg_request *request);
/** @brief Free a completed/unsubmitted request; live requests are retained.
 * @param request Owned request, consumed only when no device access remains.
 */
void vg_request_free(struct vg_request *request);
/** @brief Execute one kernel command and copy a bounded response after fencing.
 * @param command Kernel packet. @param bytes Packet bytes. @param response
 * Optional output. @param response_bytes Capacity. @param expected Response type.
 * @return Zero or errno. Task context; no device or spinlock held across waiting.
 */
int vg_command(struct vg_device *vg, const void *command, uint32_t bytes, void *response,
                 uint32_t response_bytes, uint32_t expected);
/** @brief Drain both rings without allocation, resource release or task pointers. */
void vg_poll(struct vg_device *vg);
/** @brief Read the kernel's cross-CPU CLOCK_MONOTONIC for GPU deadlines.
 * @return Monotonic microseconds. IRQ/task safe; no GPU lock or allocation.
 */
uint64_t vg_clock_us(void);
/** @brief Refresh display info/EDID after a device display-change notification.
 * @return Zero or errno. Task context, cached data published after response.
 */
int vg_display_refresh(struct vg_device *vg);
/** @brief Allocate kernel-owned console DMA and its 2D resource before ready.
 * @return Zero or errno; init task context, no persistent external module pin.
 */
int vg_console_start(struct vg_device *vg);
/** @brief Free console backing after observed GPU reset; task context only. */
void vg_console_stop(struct vg_device *vg);
/** @brief Publish retained console pixels from task context.
 * @param restore Bind scanout zero after KMS releases all outputs.
 * @return Zero or hardware errno; ordinary updates coalesce CPU damage.
 */
int vg_console_update(struct vg_device *vg, bool restore);
/** @brief Borrow the retained console's immutable geometry for fatal output.
 * @param pixels CPU DMA pointer output. @param resource Host ID output.
 * @param width Surface width output. @param height Surface height output.
 * @return True when initialized; fatal owner only, peers stopped, never resumes.
 */
bool vg_console_snapshot(struct vg_device *vg, void **pixels,uint32_t *resource,uint32_t *width,uint32_t *height);
/** @brief Preallocate fatal command DMA and reserve a control chain before ready.
 * @return Zero or errno; init context before ordinary submissions.
 */
int vg_panic_start(struct vg_device *vg);
/** @brief Release fatal command DMA after observed device reset; task context. */
void vg_panic_stop(struct vg_device *vg);
struct drm_scanout_buffer;
int vg_get_scanout_buffer(struct drm_plane *plane, struct drm_scanout_buffer *sb);
void vg_panic_flush(struct drm_plane *plane);
/** @brief Create/attach a resource for a retained GEM BO.
 * @param bo Owned existing pages. @param parameters Validated dimensions/format.
 * @param virgl Use 3D allocation. @return Zero or errno; failures unwind hardware.
 */
int vg_resource_create(struct drm_gem_object *bo, const struct drm_virtgpu_resource_create *parameters, bool virgl);
/** @brief Retire a final resource before its BO pages can be returned.
 * @param resource Owned metadata. @return True if DMA stopped; false quarantines
 * the resource, pages and module pin after an unresettable device failure.
 */
struct vg_resource *virtio_gpu_resource(const struct drm_gem_object *obj);
/** @brief Transfer CPU damage, if needed, and flush one scanout resource.
 * @param bo Retained resource BO. @param rect Bounds within resource.
 * @return Zero or errno. Task context; preserves backing through completion.
 */
int vg_resource_flush(struct drm_gem_object *bo, struct virtio_gpu_rect rect);
/** @brief Upload a 2D backing rectangle before scanout/cursor publication.
 * @param bo Retained BO. @param rect Valid resource rectangle.
 * @return Zero for VirGL or completed transfer; negative errno otherwise.
 */
int vg_resource_upload(struct drm_gem_object *bo, struct virtio_gpu_rect rect);
/** @brief Select a retained resource or disable one scanout.
 * @param scanout Hardware output. @param resource Resource ID, zero to disable.
 * @param rect Resource subrectangle. @return Zero or hardware errno.
 */
int vg_scanout(struct vg_device *vg, uint32_t scanout, uint32_t resource, struct virtio_gpu_rect rect);
/** @brief Lazily create a private VirGL context for one DRM OFD.
 * @param file Live DRM OFD. @return Zero or errno, no shared process authority.
 */
int vg_context_create(struct drm_file *file);
/** @brief Attach a retained resource once to the OFD's rendering context.
 * @param file Live OFD. @param bo Retained GEM BO. @return Zero or errno.
 */
int vg_context_attach(struct drm_file *file, struct drm_gem_object *bo);
/** @brief Destroy an OFD's context and release its retained resource references.
 * @param file Closing OFD. Task context after queued submissions drain.
 */
void vg_context_close(struct drm_device *dev, struct drm_file *file);
/** @brief Detach final resource bindings before its backing pages can retire.
 * @param resource Final owned resource. @return Zero or protocol errno; task context.
 */
int vg_context_detach_resource(struct vg_resource *resource);
extern const struct drm_ioctl_desc vg_ioctls[DRM_VIRTGPU_CONTEXT_INIT + 1];
int vg_modeset_refresh(struct drm_device *dev);
/** @brief Disable user scanouts and bind the driver's retained text surface. */
void vg_kms_vt_release(struct drm_device *dev);
/** @brief Report whether any scanout is currently enabled. @return Ownership. */
bool vg_kms_active(struct drm_device *dev);
/** @brief Copy one live output's status, supported modes and validated EDID.
 * @param index Zero-based scanout. @param out Required copied destination.
 * @return Zero or errno. Task/execution context under provider admission.
 */
/* The control virtqueue orders its own submissions. CPU waits include
 * every context, including the local queue. */
static inline bool virtio_gpu_resv_busy(struct drm_gem_object *obj, enum dma_resv_usage usage,
                                         u64 ordered_context)
{
    struct dma_resv_iter it;
    struct dma_fence *fence;
    dma_resv_iter_begin(&it, obj->resv, usage);
    dma_resv_for_each_fence_unlocked(&it, fence) {
        if (!ordered_context || fence->context != ordered_context) break;
    }
    dma_resv_iter_end(&it);
    return fence != NULL;
}
#endif
