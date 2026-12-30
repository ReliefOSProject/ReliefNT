#ifndef RELIEFNT_DRM_INTERNAL_H
#define RELIEFNT_DRM_INTERNAL_H

#ifndef __KERNEL__
#define RELIEFNT_DRM_RESTORE_KERNEL_MACRO
#define __KERNEL__
#endif
#include <drm/drm.h>
#ifdef RELIEFNT_DRM_RESTORE_KERNEL_MACRO
#undef __KERNEL__
#undef RELIEFNT_DRM_RESTORE_KERNEL_MACRO
#endif
#include <linux/errno.h>
#include <drm/drm_gem.h>
#include <linux/pci.h>
#include <drm/drm_gem_dma_helper.h>
#include <reliefnt/wait.h>

struct drm_device;
struct drm_file;
struct task_file;

#ifdef CONFIG_SWAP
#include <reliefnt/syscall_internal.h>
/** @brief Prepare actual DRM user bytes at the outer execution writer.
 * @param task Live syscall owner. @param address Original user address.
 * @param length Actual bytes; internally sliced at 32KiB. @param writing
 * True for output. @return Zero, EFAULT or the private contention marker.
 * No user pointer or borrowed object survives a returned marker.
 */
int drm_user_prepare(struct task_struct *task,uint64_t address,uint64_t length,bool writing);
/** @brief Import a bounded operand into owned syscall-scope storage.
 * @param task Live syscall owner. @param destination Required kernel bytes.
 * @param address Original user address. @param length Counted bytes.
 * @return Zero, an allocation/fault errno, or private contention. Scoped
 * prefixes survive a matching retry and common cancellation owns them.
 */
int drm_user_import(struct task_struct *task,void *destination,uint64_t address,uint32_t length);
#endif

#include <drm/drm_auth.h>
#include <drm/drm_lease.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_vblank.h>

int drm_events_read(struct task_struct *task, struct drm_file *file, uint64_t address, uint32_t length);
void drm_events_release(struct drm_file *file);

#include <drm/drm_drv.h>
#include "drm_modeset.h"

struct device *drm_resource_owner(struct drm_device *dev);
struct drm_minor *drm_minor_lookup(unsigned int index);
struct drm_device *drm_next_device(unsigned int first);
struct drm_file *drm_file_alloc(struct drm_minor *minor);
void drm_file_free(struct drm_file *file);
int drm_file_open_minor(struct file *filp, unsigned int minor);
void drm_file_close(struct drm_file *file);
#include <drm/drm_probe_helper.h>

int drm_master_open(struct drm_file *file);
void drm_master_release(struct drm_file *file);

int drm_mode_create_dumb(struct drm_device *dev, struct drm_mode_create_dumb *args,
                         struct drm_file *file);
int drm_mode_create_dumb_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_mode_mmap_dumb_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_mode_destroy_dumb(struct drm_device *dev, u32 handle, struct drm_file *file);
int drm_mode_destroy_dumb_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
void drm_gem_release(struct drm_file *file);
/** @brief Import a same-device BO into the file's GEM namespace, deduplicating it.
 * @param file Live target. @param bo Retained source. @param handle Output handle.
 * @return Zero or errno. Task context, allocation occurs before the BO lock.
 */
int drm_gem_handle_import(struct drm_file *file, struct drm_gem_object *bo, uint32_t *handle);
bool drm_gem_find_dma_buf(struct drm_file *file, struct dma_buf *buf, uint32_t *handle);
int drm_kms_copy_array(struct task_struct *task, uint64_t address, uint32_t capacity,
                       const void *data, uint32_t count, uint32_t size);
void drm_kms_file_release(struct drm_file *file);

/* Core ioctl callbacks use the same prototype as driver callbacks. */
int drm_version(struct drm_device *dev, void *data, struct drm_file *file);
int drm_getunique(struct drm_device *dev, void *data, struct drm_file *file);
int drm_getmagic(struct drm_device *dev, void *data, struct drm_file *file);
int drm_getclient(struct drm_device *dev, void *data, struct drm_file *file);
int drm_getstats(struct drm_device *dev, void *data, struct drm_file *file);
int drm_getcap(struct drm_device *dev, void *data, struct drm_file *file);
int drm_setclientcap(struct drm_device *dev, void *data, struct drm_file *file);
int drm_setversion(struct drm_device *dev, void *data, struct drm_file *file);
int drm_authmagic(struct drm_device *dev, void *data, struct drm_file *file);
int drm_setmaster_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_dropmaster_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_gem_close_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_gem_flink_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_gem_open_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_mode_getresources(struct drm_device *dev, void *data, struct drm_file *file);
int drm_prime_handle_to_fd_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_prime_fd_to_handle_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_mode_getplane_res(struct drm_device *dev, void *data, struct drm_file *file);
int drm_mode_getcrtc(struct drm_device *dev, void *data, struct drm_file *file);
int drm_mode_setcrtc(struct drm_device *dev, void *data, struct drm_file *file);
int drm_mode_getplane(struct drm_device *dev, void *data, struct drm_file *file);
int drm_mode_setplane(struct drm_device *dev, void *data, struct drm_file *file);
int drm_mode_gamma_get_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_mode_gamma_set_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_mode_getencoder(struct drm_device *dev, void *data, struct drm_file *file);
int drm_mode_getconnector(struct drm_device *dev, void *data, struct drm_file *file);
int drm_mode_getproperty_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_mode_getblob_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_mode_getfb(struct drm_device *dev, void *data, struct drm_file *file);
int drm_mode_getfb2_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_mode_addfb_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_mode_addfb2_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_mode_rmfb_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_mode_closefb_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_mode_page_flip_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_mode_dirtyfb_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_mode_obj_get_properties_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_mode_atomic_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_mode_createblob_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_mode_destroyblob_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_syncobj_create_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_syncobj_destroy_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_syncobj_handle_to_fd_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_syncobj_fd_to_handle_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_syncobj_transfer_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_syncobj_wait_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_syncobj_timeline_wait_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_syncobj_eventfd_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_syncobj_reset_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_syncobj_signal_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_syncobj_timeline_signal_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_syncobj_query_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_mode_create_lease_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_mode_list_lessees_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_mode_get_lease_ioctl(struct drm_device *dev, void *data, struct drm_file *file);
int drm_mode_revoke_lease_ioctl(struct drm_device *dev, void *data, struct drm_file *file);

#endif
