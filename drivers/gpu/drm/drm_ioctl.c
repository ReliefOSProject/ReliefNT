/* SPDX-License-Identifier: Apache-2.0 */
#include <asm/current.h>
#include "drm_internal.h"
#include <linux/array_size.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/futex.h>
#include <linux/pid.h>
#include <linux/export.h>
#include <reliefnt/console.h>

#include <drm/drm_mode.h>
#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/errno.h>
#include <reliefnt/heap.h>
#include <reliefnt/sched.h>
#include <reliefnt/syscall_internal.h>
#include <linux/sprintf.h>
#include <reliefnt/usercopy.h>
#ifdef CONFIG_SWAP
#include <reliefnt/swap.h>
#include <reliefnt/paging.h>

/** @brief Prepare an actual DRM operand at the outer execution boundary.
 * @param task Current user owner. @param address First user byte.
 * @param length Actual byte count. @param writing True for a destination.
 * @return Zero, EFAULT, or prerequisite wait; each preparation is at most 32 KiB.
 */
int drm_user_prepare(struct task_struct *task,uint64_t address,uint64_t length,bool writing)
{
    if (!length) return 0;
    if (address<RELIEFNT_USER_BASE || address>=RELIEFNT_USER_TOP ||
        length>RELIEFNT_USER_TOP-address) return -LINUX_EFAULT;
    while(length) {
        uint64_t take=length<32768u ? length : 32768u;
        int ret=swap_prepare_user_range(task,address,take,writing);
        if(ret==SWAP_STORAGE_CONTENDED)return KERNEL_SYSCALL_SWAP_CONTENDED;
        if(ret<0)return -LINUX_EFAULT;
        address+=take;length-=take;
    }
    return 0;
}

/** @brief Import a DRM input into kernel storage using the retry-owned snapshot.
 * @param task Current owner. @param destination Kernel buffer. @param address
 * User source. @param length Actual input size. @return Zero, errno or wait.
 */
int drm_user_import(struct task_struct *task,void *destination,uint64_t address,uint32_t length)
{
    if(!length)return 0;
    struct task_user_text snapshot;
    int ret=task_lookup_user_bytes(task,address,length,&snapshot);
    if(ret)return ret;
    __builtin_memcpy(destination,snapshot.text,length);kernel_free(snapshot.allocation);
    return 0;
}
#endif

#define DRM_IOCTL_INTERFACE_MAJOR 1
#define DRM_IOCTL_INTERFACE_MINOR 4

/** @brief Require initial user namespace CAP_SYS_ADMIN for privileged DRM ioctls. */
static bool drm_ioctl_is_admin(const struct task_struct *task)
{
    return task && cred_capable(__task_cred(task), NULL, CAP_SYS_ADMIN);
}

static int drm_ioctl_check_permission(const struct task_struct *task,
                                      struct drm_file *file,
                                      uint32_t permission)
{
    if ((permission & DRM_ROOT_ONLY) && !drm_ioctl_is_admin(task))
        return -LINUX_EACCES;
    if ((permission & DRM_AUTH) && !drm_is_render_client(file) &&
        !file->authenticated)
        return -LINUX_EACCES;
    if ((permission & DRM_MASTER) && !drm_is_current_master(file))
        return -LINUX_EACCES;
    if (drm_is_render_client(file) && !(permission & DRM_RENDER_ALLOW))
        return -LINUX_EACCES;
    return 0;
}

static int drm_copy_field(struct task_struct *task, uint64_t address, size_t *length,
                          const char *value)
{
    size_t copy_length;
    size_t actual_length = __builtin_strlen(value);
    if (!length) return -LINUX_EFAULT;
    copy_length = *length < actual_length ? *length : actual_length;
    *length = actual_length;
    /* Linux drm_copy_field deliberately treats a NULL sub-buffer as omitted. */
    if (copy_length && address &&
        user_copy_to_task(task, address, value, copy_length) < 0)
        return -LINUX_EFAULT;
    return 0;
}

int drm_version(struct drm_device *dev, void *data, struct drm_file *file)
{
    (void)file;
    struct drm_version *version = data;
    const struct drm_driver *driver = dev->driver;
    const char *name = driver->name ? driver->name : "";
    const char *description = driver->desc ? driver->desc : "";
#ifdef CONFIG_SWAP
    /* Prepare every actually used output before the first field is copied. */
    const uint64_t addresses[]={(uint64_t)(uintptr_t)version->name,
        (uint64_t)(uintptr_t)version->date,(uint64_t)(uintptr_t)version->desc};
    const size_t lengths[]={version->name_len,version->date_len,version->desc_len};
    const size_t actual[]={__builtin_strlen(name),1,__builtin_strlen(description)};
    for(unsigned i=0;i<3;++i) {
        size_t n=lengths[i]<actual[i] ? lengths[i] : actual[i];
        if(!addresses[i] || !n)continue;
        int prep=drm_user_prepare(current,addresses[i],n,true);
        if(prep==KERNEL_SYSCALL_SWAP_CONTENDED)return prep;
        if(prep<0 || !user_range_writable(addresses[i],n))break;
    }
#endif
    int ret = drm_copy_field(current, (uint64_t)(uintptr_t)version->name,
                             &version->name_len, name);
    if (!ret)
        ret = drm_copy_field(current, (uint64_t)(uintptr_t)version->date,
                             &version->date_len, "0");
    if (!ret)
        ret = drm_copy_field(current, (uint64_t)(uintptr_t)version->desc,
                             &version->desc_len,
                             description);
    version->version_major = driver->major;
    version->version_minor = driver->minor;
    version->version_patchlevel = driver->patchlevel;
    return ret;
}

int drm_getunique(struct drm_device *dev, void *data, struct drm_file *file)
{
    struct drm_unique *arg = data;
    int ret = 0;
    mutex_lock(&dev->master_mutex);
    struct drm_master *master = file->master;
    if (!master) {
        ret = -EINVAL;
    } else {
        size_t len = master->unique_len;
        if (len && arg->unique_len >= len && copy_to_user(arg->unique, master->unique, len))
            ret = -EFAULT;
        else
            arg->unique_len = len;
    }
    mutex_unlock(&dev->master_mutex);
    return ret;
}

int drm_setversion(struct drm_device *dev, void *data, struct drm_file *file)
{
    struct drm_set_version *version = data;
    const struct drm_driver *driver = dev->driver;
    int ret = 0;
    if (version->drm_di_major != -1) {
        if (version->drm_di_major != DRM_IOCTL_INTERFACE_MAJOR ||
            version->drm_di_minor < 0 ||
            version->drm_di_minor > DRM_IOCTL_INTERFACE_MINOR) {
            ret = -LINUX_EINVAL;
            goto out;
        }
        if (version->drm_di_minor >= 1) {
            mutex_lock(&dev->master_mutex);
            struct drm_master *master = file->master;
            if (!master) {
                ret = -EINVAL;
            } else if (!master->unique) {
                master->unique = kasprintf(GFP_KERNEL, "pci:%s", dev_name(dev->dev));
                if (!master->unique) ret = -ENOMEM;
                else master->unique_len = __builtin_strlen(master->unique);
            }
            mutex_unlock(&dev->master_mutex);
            if (ret) goto out;
        }
    }
    if (version->drm_dd_major != -1 &&
        (version->drm_dd_major != driver->major ||
         version->drm_dd_minor < 0 ||
         version->drm_dd_minor > driver->minor))
        ret = -LINUX_EINVAL;
out:
    version->drm_di_major = DRM_IOCTL_INTERFACE_MAJOR;
    version->drm_di_minor = DRM_IOCTL_INTERFACE_MINOR;
    version->drm_dd_major = driver->major;
    version->drm_dd_minor = driver->minor;
    return ret;
}

int drm_getcap(struct drm_device *dev, void *data, struct drm_file *file)
{
    (void)file;
    struct drm_get_cap *cap = data;
    const struct drm_driver *driver = dev->driver;
    cap->value = 0;
    /* These core capabilities are independent of a display pipeline. */
    switch (cap->capability) {
    case DRM_CAP_TIMESTAMP_MONOTONIC:
        cap->value = 1;
        return 0;
    case DRM_CAP_PRIME:
        cap->value = DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT;
        return 0;
    case DRM_CAP_SYNCOBJ:
        cap->value = drm_core_check_feature(dev, DRIVER_SYNCOBJ);
        return 0;
    case DRM_CAP_SYNCOBJ_TIMELINE:
        cap->value = drm_core_check_feature(dev, DRIVER_SYNCOBJ_TIMELINE);
        return 0;
    }
    if (!drm_core_check_feature(dev, DRIVER_MODESET))
        return -LINUX_EOPNOTSUPP;

    const struct drm_mode_config *mode = &dev->mode_config;
    switch (cap->capability) {
    case DRM_CAP_DUMB_BUFFER:
        cap->value = !!driver->dumb_create;
        return 0;
    case DRM_CAP_VBLANK_HIGH_CRTC:
    case DRM_CAP_CRTC_IN_VBLANK_EVENT:
        cap->value = 1;
        return 0;
    case DRM_CAP_ADDFB2_MODIFIERS:
        cap->value = !dev->mode_config.fb_modifiers_not_supported;
        return 0;
    case DRM_CAP_PAGE_FLIP_TARGET: {
        cap->value = 1;
        struct drm_crtc *crtc;
        drm_for_each_crtc(crtc, dev)
            if (!crtc->funcs->page_flip_target) cap->value = 0;
        break;
    }
    case DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP:
        cap->value = drm_core_check_feature(dev, DRIVER_ATOMIC) && mode->async_page_flip;
        break;
    case DRM_CAP_CURSOR_WIDTH:
        cap->value = mode->cursor_width ? mode->cursor_width : 64;
        break;
    case DRM_CAP_CURSOR_HEIGHT:
        cap->value = mode->cursor_height ? mode->cursor_height : 64;
        break;
    case DRM_CAP_DUMB_PREFERRED_DEPTH:
        cap->value = mode->preferred_depth;
        break;
    case DRM_CAP_DUMB_PREFER_SHADOW:
        cap->value = mode->prefer_shadow;
        break;
    case DRM_CAP_ASYNC_PAGE_FLIP:
        cap->value = mode->async_page_flip;
        break;
    default:
        return -EINVAL;
    }
    return 0;
}

int drm_setclientcap(struct drm_device *dev, void *data, struct drm_file *file)
{
    const struct drm_set_client_cap *cap = data;
    if (!drm_core_check_feature(dev, DRIVER_MODESET))
        return -LINUX_EOPNOTSUPP;

    switch (cap->capability) {
    case DRM_CLIENT_CAP_STEREO_3D:
        if (cap->value > 1) return -LINUX_EINVAL;
        file->stereo_allowed = cap->value;
        break;
    case DRM_CLIENT_CAP_UNIVERSAL_PLANES:
        if (cap->value > 1) return -LINUX_EINVAL;
        file->universal_planes = cap->value;
        break;
    case DRM_CLIENT_CAP_ATOMIC:
        if (!drm_core_check_feature(dev, DRIVER_ATOMIC))
            return -LINUX_EOPNOTSUPP;
        /* Linux 6.12 excludes the old X modesetting DDX's value-1 probe.
         * Value 2 explicitly opts in even for those clients. */
        if (current->name && current->name[0] == 'X' && cap->value == 1)
            return -LINUX_EOPNOTSUPP;
        if (cap->value > 2) return -LINUX_EINVAL;
        file->atomic = cap->value != 0;
        file->universal_planes = file->aspect_ratio_allowed = file->atomic;
        break;
    case DRM_CLIENT_CAP_ASPECT_RATIO:
        if (cap->value > 1) return -LINUX_EINVAL;
        file->aspect_ratio_allowed = cap->value;
        break;
    case DRM_CLIENT_CAP_WRITEBACK_CONNECTORS:
        if (!file->atomic || cap->value > 1) return -LINUX_EINVAL;
        file->writeback_connectors = cap->value;
        break;
    case DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT:
        if (!drm_core_check_feature(dev, DRIVER_CURSOR_HOTSPOT)) return -LINUX_EOPNOTSUPP;
        if (!file->atomic || cap->value > 1) return -LINUX_EINVAL;
        file->supports_virtualized_cursor_plane = cap->value;
        break;
    default:
        return -LINUX_EINVAL;
    }
    return 0;
}

/** @brief Update the descriptor owner before the first grant of DRM master. */
static void drm_ioctl_update_pid(struct task_struct *task, struct drm_file *file)
{
    /* Passed descriptors follow their user until the first master grant.
     * The execution owner serializes this exchange with final file close. */
    if (file->pid && !file->was_master) {
        struct pid *owner = task_tgid(task);
        if (owner && file->pid != owner) {
            struct pid *old = file->pid;
            file->pid = get_pid(owner);
            put_pid(old);
        }
    }
}

/** @copydoc drm_ioctl_kernel */
long drm_ioctl_kernel(struct file *filp, drm_ioctl_t *func, void *data, u32 flags)
{
    struct drm_file *file = filp ? filp->private_data : NULL;
    struct task_struct *task = sched_current_task();
    if (!file || !task) return -EBADF;
    if (drm_dev_is_unplugged(file->minor->dev)) return -ENODEV;
    if (!func) return -EINVAL;
    drm_ioctl_update_pid(task, file);
    int ret = drm_ioctl_check_permission(task, file, flags);
    if (ret) return ret;
    return func(file->minor->dev, data, file);
}
EXPORT_SYMBOL(drm_ioctl_kernel);

/** @brief Preserve a deprecated command that has no remaining side effects. */
int drm_noop(struct drm_device *dev, void *data, struct drm_file *file)
{
    (void)dev; (void)data; (void)file;
    return 0;
}
EXPORT_SYMBOL(drm_noop);

/** @brief Reject a reserved legacy command after normal access checks. */
int drm_invalid_op(struct drm_device *dev, void *data, struct drm_file *file)
{
    (void)dev; (void)data; (void)file;
    return -EINVAL;
}
EXPORT_SYMBOL(drm_invalid_op);

int drm_getclient(struct drm_device *dev, void *data, struct drm_file *file)
{
    (void)dev;
    struct drm_client *client = data;
    if (client->idx) return -EINVAL;
    *client = (struct drm_client){
        .auth = file->authenticated,
        .pid = task_pid_nr_ns(current, task_active_pid_ns(current)),
        .uid = 65534,
    };
    return 0;
}

int drm_getstats(struct drm_device *dev, void *data, struct drm_file *file)
{
    (void)file;
    (void)dev;
    __builtin_memset(data, 0, sizeof(struct drm_stats));
    return 0;
}

#define DRM_IOCTL_DEF(command, callback, access) \
    [DRM_IOCTL_NR(command)] = { .cmd = (command), .func = (callback), \
                                .flags = (access), .name = #command }
#define DRM_LEGACY_ADMIN (DRM_AUTH | DRM_MASTER | DRM_ROOT_ONLY)

static const struct drm_ioctl_desc drm_ioctls[] = {
    DRM_IOCTL_DEF(DRM_IOCTL_VERSION, drm_version, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF(DRM_IOCTL_GET_UNIQUE, drm_getunique, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_GET_MAGIC, drm_getmagic, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_GET_CLIENT, drm_getclient, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_GET_STATS, drm_getstats, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_GET_CAP, drm_getcap, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF(DRM_IOCTL_SET_CLIENT_CAP, drm_setclientcap, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_SET_VERSION, drm_setversion, DRM_MASTER),
    DRM_IOCTL_DEF(DRM_IOCTL_SET_UNIQUE, drm_invalid_op, DRM_LEGACY_ADMIN),
    DRM_IOCTL_DEF(DRM_IOCTL_BLOCK, drm_noop, DRM_LEGACY_ADMIN),
    DRM_IOCTL_DEF(DRM_IOCTL_UNBLOCK, drm_noop, DRM_LEGACY_ADMIN),
    DRM_IOCTL_DEF(DRM_IOCTL_AUTH_MAGIC, drm_authmagic, DRM_MASTER),
    DRM_IOCTL_DEF(DRM_IOCTL_SET_MASTER, drm_setmaster_ioctl, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_DROP_MASTER, drm_dropmaster_ioctl, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_ADD_DRAW, drm_noop, DRM_LEGACY_ADMIN),
    DRM_IOCTL_DEF(DRM_IOCTL_RM_DRAW, drm_noop, DRM_LEGACY_ADMIN),
    DRM_IOCTL_DEF(DRM_IOCTL_FINISH, drm_noop, DRM_AUTH),
    DRM_IOCTL_DEF(DRM_IOCTL_WAIT_VBLANK, drm_wait_vblank_ioctl, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_UPDATE_DRAW, drm_noop, DRM_LEGACY_ADMIN),
    DRM_IOCTL_DEF(DRM_IOCTL_GEM_CLOSE, drm_gem_close_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF(DRM_IOCTL_GEM_FLINK, drm_gem_flink_ioctl, DRM_AUTH),
    DRM_IOCTL_DEF(DRM_IOCTL_GEM_OPEN, drm_gem_open_ioctl, DRM_AUTH),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_GETRESOURCES, drm_mode_getresources, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_PRIME_HANDLE_TO_FD, drm_prime_handle_to_fd_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF(DRM_IOCTL_PRIME_FD_TO_HANDLE, drm_prime_fd_to_handle_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_GETPLANERESOURCES, drm_mode_getplane_res, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_GETCRTC, drm_mode_getcrtc, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_SETCRTC, drm_mode_setcrtc, DRM_MASTER),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_GETPLANE, drm_mode_getplane, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_SETPLANE, drm_mode_setplane, DRM_MASTER),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_CURSOR, drm_mode_cursor_ioctl, DRM_MASTER),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_GETGAMMA, drm_mode_gamma_get_ioctl, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_SETGAMMA, drm_mode_gamma_set_ioctl, DRM_MASTER),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_GETENCODER, drm_mode_getencoder, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_GETCONNECTOR, drm_mode_getconnector, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_ATTACHMODE, drm_noop, DRM_MASTER),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_DETACHMODE, drm_noop, DRM_MASTER),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_GETPROPERTY, drm_mode_getproperty_ioctl, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_SETPROPERTY, drm_connector_property_set_ioctl, DRM_MASTER),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_GETPROPBLOB, drm_mode_getblob_ioctl, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_GETFB, drm_mode_getfb, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_GETFB2, drm_mode_getfb2_ioctl, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_ADDFB, drm_mode_addfb_ioctl, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_ADDFB2, drm_mode_addfb2_ioctl, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_RMFB, drm_mode_rmfb_ioctl, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_CLOSEFB, drm_mode_closefb_ioctl, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_PAGE_FLIP, drm_mode_page_flip_ioctl, DRM_MASTER),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_DIRTYFB, drm_mode_dirtyfb_ioctl, DRM_MASTER),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_CREATE_DUMB, drm_mode_create_dumb_ioctl, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_MAP_DUMB, drm_mode_mmap_dumb_ioctl, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_DESTROY_DUMB, drm_mode_destroy_dumb_ioctl, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_OBJ_GETPROPERTIES, drm_mode_obj_get_properties_ioctl, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_OBJ_SETPROPERTY, drm_mode_obj_set_property_ioctl, DRM_MASTER),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_CURSOR2, drm_mode_cursor2_ioctl, DRM_MASTER),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_ATOMIC, drm_mode_atomic_ioctl, DRM_MASTER),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_CREATEPROPBLOB, drm_mode_createblob_ioctl, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_DESTROYPROPBLOB, drm_mode_destroyblob_ioctl, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_SYNCOBJ_CREATE, drm_syncobj_create_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF(DRM_IOCTL_SYNCOBJ_DESTROY, drm_syncobj_destroy_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF(DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, drm_syncobj_handle_to_fd_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF(DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, drm_syncobj_fd_to_handle_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF(DRM_IOCTL_SYNCOBJ_TRANSFER, drm_syncobj_transfer_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF(DRM_IOCTL_SYNCOBJ_WAIT, drm_syncobj_wait_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF(DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, drm_syncobj_timeline_wait_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF(DRM_IOCTL_SYNCOBJ_EVENTFD, drm_syncobj_eventfd_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF(DRM_IOCTL_SYNCOBJ_RESET, drm_syncobj_reset_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF(DRM_IOCTL_SYNCOBJ_SIGNAL, drm_syncobj_signal_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF(DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, drm_syncobj_timeline_signal_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF(DRM_IOCTL_SYNCOBJ_QUERY, drm_syncobj_query_ioctl, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF(DRM_IOCTL_CRTC_GET_SEQUENCE, drm_crtc_get_sequence_ioctl, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_CRTC_QUEUE_SEQUENCE, drm_crtc_queue_sequence_ioctl, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_CREATE_LEASE, drm_mode_create_lease_ioctl, DRM_MASTER),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_LIST_LESSEES, drm_mode_list_lessees_ioctl, DRM_MASTER),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_GET_LEASE, drm_mode_get_lease_ioctl, DRM_MASTER),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_REVOKE_LEASE, drm_mode_revoke_lease_ioctl, DRM_MASTER),
};

/** @copydoc drm_ioctl_flags */
bool drm_ioctl_flags(unsigned int nr, unsigned int *flags)
{
    if (!flags || nr >= ARRAY_SIZE(drm_ioctls) ||
        (nr >= DRM_COMMAND_BASE && nr < DRM_COMMAND_END)) return false;
    *flags = drm_ioctls[nr].flags;
    return true;
}
EXPORT_SYMBOL(drm_ioctl_flags);

static const struct drm_ioctl_desc *drm_ioctl_find(const struct drm_driver *driver, unsigned int nr)
{
    if (nr < DRM_COMMAND_BASE || nr >= DRM_COMMAND_END)
        return nr < ARRAY_SIZE(drm_ioctls) ? &drm_ioctls[nr] : NULL;

    unsigned int index = nr - DRM_COMMAND_BASE;
    if (!driver->ioctls || driver->num_ioctls <= 0 || index >= (unsigned int)driver->num_ioctls)
        return NULL;
    return &driver->ioctls[index];
}

/** @copydoc drm_ioctl */
long drm_ioctl(struct file *filp, unsigned int command, unsigned long argument)
{
    struct drm_file *file = filp->private_data;
    void __user *arg = u64_to_user_ptr(argument);
    _Alignas(u64) u8 stack[128];
    long ret = 0;

    if (!file || !current) return -EBADF;
    struct drm_device *dev = file->minor->dev;
    if (drm_dev_is_unplugged(dev)) return -ENODEV;
    if (_IOC_TYPE(command) != DRM_IOCTL_BASE) return -ENOTTY;
    const struct drm_ioctl_desc *desc = drm_ioctl_find(dev->driver, DRM_IOCTL_NR(command));
    if (!desc || !desc->func) return -EINVAL;

    /* The descriptor selects the operation. Intersect the two directions,
     * then zero extend shorter UAPI structures to the handler's layout. */
    unsigned int dir = _IOC_DIR(command) & _IOC_DIR(desc->cmd);
    size_t in = dir & _IOC_WRITE ? _IOC_SIZE(command) : 0;
    size_t out = dir & _IOC_READ ? _IOC_SIZE(command) : 0;
    size_t size = _IOC_SIZE(desc->cmd);
    if (size < in) size = in;
    if (size < out) size = out;
    void *data = size <= sizeof(stack) ? stack : kmalloc(size, GFP_KERNEL);
    if (!data) return -ENOMEM;
    if (size > in) __builtin_memset((u8 *)data + in, 0, size - in);
#ifdef CONFIG_SWAP
    if (in) ret = drm_user_import(current, data, argument, in);
    if (!ret && out && drm_user_prepare(current, argument, out, true) == KERNEL_SYSCALL_SWAP_CONTENDED)
        ret = KERNEL_SYSCALL_SWAP_CONTENDED;
#else
    if (in && copy_from_user(data, arg, in)) ret = -EFAULT;
#endif
    if (ret) goto done;
    ret = drm_ioctl_kernel(filp, desc->func, data, desc->flags);
#ifdef CONFIG_SWAP
    if (ret == KERNEL_SYSCALL_SWAP_CONTENDED) goto done;
#endif
    if (ret != KERNEL_SYSCALL_BLOCKED && out && copy_to_user(arg, data, out))
        ret = -EFAULT;
done:
    if (data != stack) kfree(data);
    return ret;
}
EXPORT_SYMBOL(drm_ioctl);
