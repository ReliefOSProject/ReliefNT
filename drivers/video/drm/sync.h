/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_SYNC_H
#define RELIEFNT_DRM_SYNC_H
#include <linux/dma-resv.h>
#include <drm/drm_syncobj.h>
struct task;
struct task_file;
int drm_syncobj_ioctl(struct task *task, struct drm_file *file, uint32_t command, void *data,
                      uint32_t *created_handle, int *created_fd);
int drm_syncobj_destroy(struct drm_file *file, uint32_t handle);
void drm_syncobj_release(struct drm_file *file);
int drm_syncobj_export_fd(struct task *task, struct drm_syncobj *obj, int *fd);
struct drm_syncobj *drm_syncobj_from_fd(struct task *task, int fd);
struct dma_fence *drm_sync_unwrap_fence(struct dma_fence *head);
struct dma_fence *drm_sync_file_get_fence(struct task *task, int fd);
/** @brief Allocate a refcounted GPU completion, retaining module code.
 * @param driver_name Driver label stored for the fence lifetime.
 * @param timeline_name Timeline label stored for the fence lifetime.
 * Both labels must have static storage in the pinned provider.
 * @return One owned pending fence or NULL. Execution-owned task context.
 */
struct dma_fence *drm_sync_fence_create(const char *driver_name,
                                            const char *timeline_name);
/** @brief Publish a CLOEXEC Linux sync_file holding its own fence reference.
 * @param task Caller. @param fence Borrowed completion. @param fd Output.
 * @return Zero or errno; caller rolls back the returned fd on copyout failure.
 */
int drm_sync_export(struct task *task,struct dma_fence *fence,int *fd);
/** @brief Export an owned snapshot of unfinished dependencies as a sync_file. */
int drm_sync_export_resv(struct task *task, struct dma_resv *resv,
                         enum dma_resv_usage usage, int *fd);
int drm_sync_import_resv(struct task *task, struct dma_resv *resv,
                         enum dma_resv_usage usage, int fd);
/** @brief Validate and wait for every completion in an imported sync_file.
 * @param task Caller. @param fd Input sync_file descriptor.
 * @return Zero, negative errno or scheduler blocked marker; no lock spans sleep.
 */
int drm_sync_wait_fd(struct task *task,int fd);
/** @brief Consume final canonical sync_file state before provider code unpins.
 * @param file Closing OFD. Execution-owned; tolerant of partial open failure.
 */
void drm_sync_close(struct task_file *file);
/** @brief Query actual terminal fence status for poll/epoll/select.
 * @param file Retained OFD. @param events Requested bits.
 * @return POLLIN only after all work terminates, including failed work.
 */
short drm_sync_poll(struct task_file *file,short events);
/** @brief Implement the Linux sync_file MERGE, FILE_INFO and deadline hint ABI.
 * @param task Caller. @param file Provider-pinned canonical OFD.
 * @param command Ioctl selector. @param argument User argument address.
 * @return Zero, errno or prerequisite retry; outputs prepared before fd mutation.
 */
int64_t drm_sync_ioctl(struct task *task,struct task_file *file,uint32_t command,uint64_t argument);
#endif
