/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_CHRDEV_H
#define RELIEFNT_CHRDEV_H
#include <reliefnt/module.h>
struct device_mapping;
struct iovec;

struct character_file;
struct task_struct;
struct task_file;
uint64_t character_file_poll_generation(const struct character_file *handle);
/** @brief Admit an exact dev_t and enter its original callback with code pinned.
 * @param device Linux encoded dev_t, bounded to kernel major/minor widths.
 * @param task Borrowed current task.
 * @param file Borrowed OFD passed through without retaining its slot address.
 * @param out Empty handle output, kept empty on failure.
 * @return Zero or negative errno. Execution-owned task context; partial open
 * closes before dropping code, no character/module lock spans any callback.
 */
int character_file_open(uint64_t device,struct task_struct *task,struct task_file *file,struct character_file **out);
/** @brief Consume one final OFD handle after all in-flight file users drain.
 * @param handle Owned admitted handle, nullable.
 * @param file Current canonical OFD, borrowed through the callback.
 * Execution-owned task context; close completes before provider pin release.
 */
void character_file_close(struct character_file *handle,struct task_file *file);
/** @brief Dispatch read through an OFD-pinned provider.
 * @param handle Borrowed admitted handle.
 * @param task Borrowed current task.
 * @param file Borrowed current canonical OFD.
 * @param buffer Caller-validated user/kernel destination, according to backend.
 * @param length Requested byte bound.
 * @return Backend bytes/errno, EINVAL when absent. Execution ownership required;
 * handle retained by caller, no registry locks or ownership transfer.
 */
int64_t character_file_read(struct character_file *handle,struct task_struct *task,struct task_file *file,void *buffer,uint64_t length);
/** @brief Dispatch write through the retained provider.
 * @param handle Borrowed admitted handle.
 * @param task Borrowed current task.
 * @param file Borrowed canonical OFD.
 * @param buffer Caller-validated input.
 * @param length Requested bytes.
 * @return Backend bytes/errno, EINVAL when absent. Execution ownership required;
 * no registry lock, allocation or new provider reference in the adapter.
 */
int64_t character_file_write(struct character_file *handle,struct task_struct *task,struct task_file *file,const void *buffer,uint64_t length);
/** @brief Dispatch ioctl while the original OFD keeps provider code mapped.
 * @param handle Borrowed admitted handle.
 * @param task Current task, borrowed.
 * @param file Canonical OFD, borrowed.
 * @param request Linux ioctl selector.
 * @param argument Backend-validated ioctl argument.
 * @return Backend result or ENOTTY when absent. Execution ownership required;
 * no registry lock or reference transfer across the backend callback.
 */
int64_t character_file_ioctl(struct character_file *handle,struct task_struct *task,struct task_file *file,uint64_t request,uint64_t argument);
/** @brief Poll an admitted OFD without reacquiring a potentially reused dev_t.
 * @param handle Borrowed admitted handle.
 * @param file Borrowed canonical OFD.
 * @param events Requested readiness bits.
 * @return Backend readiness or standard default readable/writable mask filtered
 * by events. Execution ownership required; no registry lock or reference change.
 */
short character_file_poll(struct character_file *handle,struct task_file *file,short events);
/** @brief Seek an admitted OFD using its own provider's policy.
 * @param handle Borrowed admitted handle.
 * @param file Canonical OFD, borrowed.
 * @param offset Signed requested position.
 * @param whence Linux seek selector.
 * @return New offset or errno, ESPIPE when unsupported. Execution ownership
 * required; handle retained by caller, no registry lock or ownership transfer.
 */
int64_t character_file_seek(struct character_file *handle,struct task_file *file,int64_t offset,unsigned whence);
/** @brief Query whether this retained provider handles vectored reads itself.
 * @param handle Borrowed admitted handle, required.
 * @return True exactly when readv is present. Execution-owned pure snapshot;
 * no allocation, lock, callback or change in provider ownership.
 */
bool character_file_has_readv(const struct character_file *handle);
/** @brief Delegate imported vectors to their original OFD-pinned provider.
 * @param handle Borrowed admitted handle. @param task Current task.
 * @param file Canonical OFD. @param vectors Borrowed validated kernel iovecs.
 * @param count Vector count. @param positional Use the explicit offset.
 * @param position Explicit offset, ignored when nonpositional.
 * @param flags Native Linux RWF flags, validated by this backend.
 * @return Bytes/backend errno, or EOPNOTSUPP when absent. Execution ownership
 * required; no registry lock spans the callback, and no reference is transferred.
 */
int64_t character_file_readv(struct character_file *handle,struct task_struct *task,struct task_file *file,
                             const struct iovec *vectors,uint64_t count,bool positional,
                             uint64_t position,uint64_t flags);
/** @brief Check whether the provider accepts vectors as one write operation.
 * @param handle Borrowed admitted handle. @return True if it implements writev. */
bool character_file_has_writev(const struct character_file *handle);
/** @brief Deliver an imported vector as one logical write to its admitted OFD.
 * @param handle Borrowed retained provider. @param task Current caller.
 * @param file Canonical OFD. @param vectors Imported kernel vector descriptors.
 * @param count Number of vectors. @param positional Whether to use position.
 * @param position Explicit offset if positional. @param flags Native RWF flags.
 * @return Bytes or negative errno; the provider validates actual user pages. */
int64_t character_file_writev(struct character_file *handle,struct task_struct *task,struct task_file *file,
                              const struct iovec *vectors,uint64_t count,bool positional,
                              uint64_t position,uint64_t flags);
#endif
