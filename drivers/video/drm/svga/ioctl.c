/* SPDX-License-Identifier: Apache-2.0 */
#include "kms.h"
#include "mksstat.h"
#include "render.h"
#include <drm/vmwgfx_drm.h>

/* The preserved upstream UAPI supplies types and command numbers. The
 * shape and permissions of these entries follow vmwgfx_drv.c. */
#define VMW_GET_PARAM DRM_IOWR(DRM_COMMAND_BASE + DRM_VMW_GET_PARAM, struct drm_vmw_getparam_arg)
#define VMW_ALLOC_BO DRM_IOWR(DRM_COMMAND_BASE + DRM_VMW_ALLOC_BO, union drm_vmw_alloc_bo_arg)
#define VMW_HANDLE_CLOSE DRM_IOW(DRM_COMMAND_BASE + DRM_VMW_HANDLE_CLOSE, struct drm_vmw_handle_close_arg)
#define VMW_UPDATE_LAYOUT SVGA_VMW_IOW(UPDATE_LAYOUT, struct drm_vmw_update_layout_arg)
#define VMW_CURSOR_BYPASS SVGA_VMW_IOW(CURSOR_BYPASS, struct drm_vmw_cursor_bypass_arg)
#define VMW_CLAIM_STREAM DRM_IOR(DRM_COMMAND_BASE + DRM_VMW_CLAIM_STREAM, struct drm_vmw_stream_arg)
#define VMW_CONTROL_STREAM SVGA_VMW_IOW(CONTROL_STREAM, struct drm_vmw_control_stream_arg)
#define VMW_UNREF_STREAM SVGA_VMW_IOW(UNREF_STREAM, struct drm_vmw_stream_arg)
#define VMW_MSG DRM_IOWR(DRM_COMMAND_BASE + DRM_VMW_MSG, struct drm_vmw_msg_arg)

static int get_param(struct drm_file *file, struct drm_vmw_getparam_arg *arg)
{
    switch (arg->param) {
    case DRM_VMW_PARAM_DEVICE_ID:
        arg->value = svga.pci.device_id;
        break;
    case DRM_VMW_PARAM_MAX_FB_SIZE:
        arg->value = svga_screen_max_primary();
        break;
    case DRM_VMW_PARAM_SCREEN_TARGET:
        arg->value = svga_screen_type() == SVGA_DISPLAY_TARGET;
        break;
    case DRM_VMW_PARAM_HW_CAPS:
        arg->value = svga_render_supported() ? svga.caps :
            svga.caps & (SVGA_CAP_EXTENDED_FIFO | SVGA_CAP_8BIT_EMULATION);
        break;
    case DRM_VMW_PARAM_FIFO_CAPS:
        arg->value = svga_render_supported() ? svga.fifo.caps :
            svga.fifo.caps & (SVGA_FIFO_CAP_RESERVE | SVGA_FIFO_CAP_FENCE);
        break;
    case DRM_VMW_PARAM_HW_CAPS2:
        arg->value = svga_render_supported() ? svga.caps2 : 0;
        break;
    case DRM_VMW_PARAM_NUM_STREAMS:
        arg->value = svga_overlay_supported();
        break;
    case DRM_VMW_PARAM_NUM_FREE_STREAMS:
        arg->value = svga_overlay_free();
        break;
    default:
        return svga_render_param(file, arg);
    }
    return 0;
}

/* Once the FIFO faults, handles still belong to their opening file. Releasing
 * them and querying previously submitted fences must remain possible. */
enum vmw_access { VMW_CLEANUP, VMW_FENCE_QUERY, VMW_LIVE, VMW_DISPLAY, VMW_RENDER };

static int vmw_ioctl_check(enum vmw_access access)
{
    if (!svga.ready) return -EIO;
    if (access == VMW_CLEANUP) return 0;
    if (access == VMW_FENCE_QUERY)
        return svga.fifo.fault || svga_render_supported() ? 0 : -EOPNOTSUPP;
    if (svga.fifo.fault) return -EIO;
    if (access == VMW_RENDER && !svga_render_supported()) return -EOPNOTSUPP;
    if (access == VMW_DISPLAY) svga_atomic_drain();
    return 0;
}

static int vmw_alloc_bo(struct drm_file *file, union drm_vmw_alloc_bo_arg *arg)
{
    uint64_t offset;
    uint32_t *handle = file->ioctl_call->handle;
    int ret = drm_bo_create(file, NULL, arg->req.size, handle, &offset);
    if (!ret)
        arg->rep = (struct drm_vmw_bo_rep){
            .map_handle = offset, .handle = *handle, .cur_gmr_id = *handle,
        };
    return ret;
}

static int vmw_create_extended_context(struct drm_file *file, union drm_vmw_extended_context_arg *arg)
{
    if (arg->req != drm_vmw_context_legacy && arg->req != drm_vmw_context_dx)
        return -EINVAL;
    return svga_context_create(file, arg->req == drm_vmw_context_dx, &arg->rep);
}

/* vmwgfx defines command offsets in its UAPI and encodes sizes in the
 * driver. Bind each encoding to a Linux drm_ioctl_t at compile time. */
#define VMW_HANDLER(op, access, operation) \
    static int vmw_ioctl_##op(struct drm_device *dev, void *data, struct drm_file *file) \
    { \
        (void)dev; (void)file; \
        int ret = vmw_ioctl_check(access); \
        if (ret) return ret; \
        return (operation); \
    }
#define VMW_SURFACE(op, access) \
    VMW_HANDLER(op, access, svga_surface_ioctl(file->ioctl_call->task, file, VMW_##op, data, \
                                              file->ioctl_call->handle, file->ioctl_call->object))
#define VMW_FENCE_OP(op, access) \
    VMW_HANDLER(op, access, svga_fence_ioctl(file->ioctl_call->task, file, VMW_##op, data))
#define VMW_STATS(op) \
    VMW_HANDLER(op, VMW_CLEANUP, svga_mksstat_ioctl(file->ioctl_call->task, file, VMW_##op, data))

VMW_HANDLER(GET_PARAM, VMW_LIVE, get_param(file, data))
VMW_HANDLER(ALLOC_BO, VMW_LIVE, vmw_alloc_bo(file, data))
VMW_HANDLER(HANDLE_CLOSE, VMW_CLEANUP,
            drm_gem_handle_delete(file, ((const struct drm_vmw_handle_close_arg *)data)->handle))
VMW_HANDLER(CREATE_CONTEXT, VMW_RENDER, svga_context_create(file, false, data))
VMW_HANDLER(UNREF_CONTEXT, VMW_CLEANUP,
            svga_object_unref(file, SVGA_CONTEXT, ((const struct drm_vmw_context_arg *)data)->cid))
VMW_HANDLER(CREATE_EXTENDED_CONTEXT, VMW_RENDER, vmw_create_extended_context(file, data))
VMW_SURFACE(CREATE_SURFACE, VMW_RENDER)
VMW_SURFACE(UNREF_SURFACE, VMW_CLEANUP)
VMW_SURFACE(REF_SURFACE, VMW_RENDER)
VMW_SURFACE(GB_SURFACE_CREATE, VMW_RENDER)
VMW_SURFACE(GB_SURFACE_REF, VMW_RENDER)
VMW_SURFACE(GB_SURFACE_CREATE_EXT, VMW_RENDER)
VMW_SURFACE(GB_SURFACE_REF_EXT, VMW_RENDER)
VMW_HANDLER(CREATE_SHADER, VMW_RENDER, svga_shader_create(file, data))
VMW_HANDLER(UNREF_SHADER, VMW_CLEANUP,
            svga_object_unref(file, SVGA_SHADER, ((const struct drm_vmw_shader_arg *)data)->handle))
VMW_HANDLER(EXECBUF, VMW_RENDER, svga_execbuf(file->ioctl_call->task, file, data))
VMW_HANDLER(GET_3D_CAP, VMW_LIVE, svga_render_caps(file->ioctl_call->task, file, data))
VMW_FENCE_OP(FENCE_WAIT, VMW_FENCE_QUERY)
VMW_FENCE_OP(FENCE_SIGNALED, VMW_FENCE_QUERY)
VMW_FENCE_OP(FENCE_UNREF, VMW_FENCE_QUERY)
VMW_FENCE_OP(FENCE_EVENT, VMW_RENDER)
VMW_HANDLER(SYNCCPU, VMW_CLEANUP, svga_synccpu(file->ioctl_call->task, file, data))
VMW_HANDLER(PRESENT, VMW_DISPLAY, svga_kms_present_ioctl(file->ioctl_call->task, file, data))
VMW_HANDLER(PRESENT_READBACK, VMW_DISPLAY, svga_kms_readback_ioctl(file->ioctl_call->task, file, data))
VMW_HANDLER(UPDATE_LAYOUT, VMW_DISPLAY, svga_update_layout(file->ioctl_call->task, file, data))
VMW_HANDLER(CURSOR_BYPASS, VMW_DISPLAY, svga_cursor_bypass(data))
VMW_HANDLER(CLAIM_STREAM, VMW_LIVE, svga_overlay_claim(file, data))
VMW_HANDLER(CONTROL_STREAM, VMW_DISPLAY, svga_overlay_control(file, data))
VMW_HANDLER(UNREF_STREAM, VMW_CLEANUP, svga_overlay_unref(file, data))
VMW_HANDLER(MSG, VMW_CLEANUP, svga_host_message(file->ioctl_call->task, data))
VMW_STATS(MKSSTAT_RESET)
VMW_STATS(MKSSTAT_ADD)
VMW_STATS(MKSSTAT_REMOVE)

#define VMW_ENTRY(op, permissions) \
    [DRM_VMW_##op] = { .cmd = VMW_##op, .func = vmw_ioctl_##op, \
                       .flags = (permissions), .name = "VMW_" #op }
static const struct drm_ioctl_desc ioctls[] = {
    VMW_ENTRY(GET_PARAM, DRM_RENDER_ALLOW),
    VMW_ENTRY(ALLOC_BO, DRM_RENDER_ALLOW),
    VMW_ENTRY(HANDLE_CLOSE, DRM_RENDER_ALLOW),
    VMW_ENTRY(CREATE_CONTEXT, DRM_RENDER_ALLOW),
    VMW_ENTRY(UNREF_CONTEXT, DRM_RENDER_ALLOW),
    VMW_ENTRY(CREATE_EXTENDED_CONTEXT, DRM_RENDER_ALLOW),
    VMW_ENTRY(CREATE_SURFACE, DRM_RENDER_ALLOW),
    VMW_ENTRY(UNREF_SURFACE, DRM_RENDER_ALLOW),
    VMW_ENTRY(REF_SURFACE, DRM_RENDER_ALLOW),
    VMW_ENTRY(GB_SURFACE_CREATE, DRM_RENDER_ALLOW),
    VMW_ENTRY(GB_SURFACE_REF, DRM_RENDER_ALLOW),
    VMW_ENTRY(GB_SURFACE_CREATE_EXT, DRM_RENDER_ALLOW),
    VMW_ENTRY(GB_SURFACE_REF_EXT, DRM_RENDER_ALLOW),
    VMW_ENTRY(CREATE_SHADER, DRM_RENDER_ALLOW),
    VMW_ENTRY(UNREF_SHADER, DRM_RENDER_ALLOW),
    VMW_ENTRY(EXECBUF, DRM_RENDER_ALLOW),
    VMW_ENTRY(GET_3D_CAP, DRM_RENDER_ALLOW),
    VMW_ENTRY(FENCE_WAIT, DRM_RENDER_ALLOW),
    VMW_ENTRY(FENCE_SIGNALED, DRM_RENDER_ALLOW),
    VMW_ENTRY(FENCE_UNREF, DRM_RENDER_ALLOW),
    VMW_ENTRY(FENCE_EVENT, DRM_RENDER_ALLOW),
    VMW_ENTRY(SYNCCPU, DRM_RENDER_ALLOW),
    VMW_ENTRY(PRESENT, DRM_MASTER | DRM_AUTH),
    VMW_ENTRY(PRESENT_READBACK, DRM_MASTER | DRM_AUTH),
    VMW_ENTRY(UPDATE_LAYOUT, DRM_RENDER_ALLOW),
    VMW_ENTRY(CURSOR_BYPASS, DRM_MASTER),
    VMW_ENTRY(CLAIM_STREAM, DRM_MASTER),
    VMW_ENTRY(CONTROL_STREAM, DRM_MASTER),
    VMW_ENTRY(UNREF_STREAM, DRM_MASTER),
    VMW_ENTRY(MSG, DRM_RENDER_ALLOW),
    VMW_ENTRY(MKSSTAT_RESET, DRM_RENDER_ALLOW),
    VMW_ENTRY(MKSSTAT_ADD, DRM_RENDER_ALLOW),
    VMW_ENTRY(MKSSTAT_REMOVE, DRM_RENDER_ALLOW),
};

static int dumb_init(struct drm_gem_object *bo, uint32_t width, uint32_t height,
                     uint32_t bpp, uint32_t pitch)
{
    (void)bo;
    (void)pitch;
    if (!svga.ready || svga.fifo.fault)
        return -EIO;
    return (bpp == 24 || bpp == 32) && svga_mode_fits(width, height) ? 0 : -EINVAL;
}

static int get_cap(struct drm_get_cap *arg)
{
    switch (arg->capability) {
    case DRM_CAP_DUMB_PREFERRED_DEPTH:
        arg->value = 24;
        return 0;
    case DRM_CAP_ADDFB2_MODIFIERS:
    case DRM_CAP_ASYNC_PAGE_FLIP:
        arg->value = 0;
        return 0;
    case DRM_CAP_CRTC_IN_VBLANK_EVENT:
        arg->value = 1;
        return 0;
    case DRM_CAP_CURSOR_WIDTH:
    case DRM_CAP_CURSOR_HEIGHT:
        arg->value = svga_cursor_limit();
        return 0;
    default:
        return -EOPNOTSUPP;
    }
}

static void svga_ioctl_rollback(struct drm_file *file, uint32_t command, const void *data, uint32_t object)
{
    if (command == VMW_CLAIM_STREAM)
        (void)svga_overlay_unref(file, data);
    else if (command == VMW_MKSSTAT_ADD)
        svga_mksstat_rollback(file, ((const struct drm_vmw_mksstat_add_arg *)data)->id);
    else
        svga_render_rollback(file, command, data, object);
}

static void svga_file_release(struct drm_device *dev, struct drm_file *file)
{
    (void)dev;
    svga_mksstat_file_release(file);
    svga_render_file_release(file);
}

static void stop_display(struct drm_device *dev)
{
    (void)dev;
    svga_device_stop();
}

static bool render_ready(struct drm_device *dev)
{
    (void)dev;
    return svga_render_supported();
}

static bool kms_active(struct drm_device *dev)
{
    (void)dev;
    return svga_kms_active();
}

static void vt_release(struct drm_device *dev)
{
    (void)dev;
    svga_kms_vt_release();
}

static int connector_info(struct drm_device *dev, uint32_t index, struct graphics_connector_info *out)
{
    (void)dev;
    return svga_connector_info(index, out);
}

static uint32_t service_retirements(struct drm_device *dev, uint32_t budget)
{
    (void)dev;
    uint32_t retired = svga_render_retire(budget);
    svga_console_update();
    return retired;
}

static const struct pci_device_id svga_pci_ids[] = {
    {PCI_DEVICE(0x15ad, 0x0405)}, {0},
};
MODULE_DEVICE_TABLE(pci, svga_pci_ids);

const struct drm_driver svga_driver = {
    .name = "vmwgfx", .desc = "VMware SVGA II",
    .major = 2, .minor = 21,
    .stop = stop_display,
    .render_ready = render_ready, .postclose = svga_file_release,
    .ioctl_rollback = svga_ioctl_rollback,
    .prime_bo = true, .prime_export = svga_prime_export, .prime_import = svga_prime_import,
    .ioctls = ioctls, .num_ioctls = sizeof(ioctls) / sizeof(ioctls[0]),
    .dumb_init = dumb_init, .get_cap = get_cap,
    .bo_cpu_access = svga_surface_cpu_access,
    .driver_features = DRIVER_GEM | DRIVER_MODESET | DRIVER_RENDER | DRIVER_ATOMIC |
                       DRIVER_CURSOR_HOTSPOT,
    .kms_ioctl = svga_kms_ioctl, .kms_file_release = svga_kms_file_release,
    .modeset_init = svga_modeset_init, .kms_active = kms_active,
    .kms_vt_release = vt_release, .connector_info = connector_info,
    .retire = service_retirements,
};

/** @brief Bind a matched PCI function before publishing its primary node. */
static int probe_display(struct pci_dev *pdev, const struct pci_device_id *id)
{
    return drm_pci_single_probe(pdev, id, &svga_driver, svga_device_probe);
}

const struct pci_driver svga_pci_driver = {
    .name = "vmwgfx", .id_table = svga_pci_ids, .probe = probe_display,
};
