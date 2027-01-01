/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_FUSE_H
#define RELIEFNT_FUSE_H

#include <reliefnt/types.h>

struct task;
struct vfs_mount;
struct storage_node;
struct vfs_path;
struct task_file;
struct fuse_connection;

#define FUSE_DEV_MINOR 229u
#define FUSE_DEV_MAJOR 10u

#ifdef CONFIG_FUSE_FS
/** @brief Classify a Linux FUSE filesystem type including an optional subtype.
 * @param type NUL-terminated filesystem name.
 * @return 1 for fuse, 2 for fuseblk, or zero for any other name. */
int fuse_mount_type(const char *type);

/** @brief Admit a userspace filesystem mount using the caller's open FUSE FD.
 * @param task Borrowed authorized mount caller in the initial user namespace.
 * @param source Borrowed NUL-terminated mount source label.
 * @param type Exact fuse/fuseblk type, optionally followed by a subtype.
 * @param options Borrowed NUL-terminated Linux FUSE mount data.
 * @param flags Authorized Linux mount flags.
 * @param block Borrowed native block source for fuseblk, otherwise NULL.
 * @param out Required owned detached mount output; empty on failure.
 * @return Zero or negative errno. Execution writer required; queues INIT
 * without waiting so the caller can enter the daemon loop after mounting. */
int fuse_mount(struct task *task,const char *source,const char *type,
               const char *options,uint64_t flags,const struct storage_node *block,
               struct vfs_mount **out);

/** @brief Test for an active fuseblk claim under execution ownership.
 * @param disk Native disk identity. @param partition Partition index or -1 for whole disk.
 * @return True if the requested extent conflicts with a live FUSE mount. */
bool fuse_disk_busy(uint32_t disk,int32_t partition);

/** @brief Protect a mounted fuseblk extent from unrelated raw writers.
 * @param disk Native disk identity. @param partition Target partition or -1 for the disk.
 * @return True for an unclaimed target or the daemon's exact writable extent. */
bool fuse_disk_write_allowed(uint32_t disk,int32_t partition);

/** @brief Serialize a FUSE write and any preceding append-size query.
 * @param path Borrowed path retaining the exact filesystem and inode.
 * @return Zero, internal retry, or negative errno. The syscall releases ownership. */
int fuse_file_write_lock(const struct vfs_path *path);

/** @brief Get the negotiated data limit for one regular file request.
 * @param path Borrowed path retaining the filesystem under execution ownership.
 * @param writing True for a write request, false for a read request.
 * @return Maximum payload in bytes, or zero if no FUSE limit is available. */
uint32_t fuse_file_io_limit(const struct vfs_path *path,bool writing);

/** @brief Distinguish a daemon's EAGAIN reply from an internal wait.
 * @param task Borrowed current task under execution ownership, nullable.
 * @return True if this attempt received a daemon EAGAIN reply. */
bool fuse_daemon_replied_eagain(const struct task *task);

/** @brief Drain mapped writes and flush the file after removing its descriptor.
 * @param file Held original file description. @param owner POSIX lock owner token.
 * @return Zero, an internal wait, or a negative writeback or daemon error.
 * Reporting a writeback error here does not consume any fsync error cursor. */
int fuse_file_flush(struct task_file *file,uint64_t owner);

/** @brief Queue the protocol flush for an implicit close that cannot wait.
 * @param file Borrowed canonical OFD. @param owner Closing table's POSIX lock owner.
 */
void fuse_file_flush_implicit(struct task_file *file,uint64_t owner);

/** @brief Check an authorized open handle's FUSE mmap policy.
 * @param file Held original file description. @param shared True for MAP_SHARED.
 * @return Zero for cached mappings, or negative errno for direct I/O.
 */
int fuse_mmap_check(const struct task_file *file,bool shared);

/** @brief Retain backing state before admitting a shared mapped write.
 * @param file Held writable file description. @return Zero or negative errno.
 */
int fuse_mmap_dirty(const struct task_file *file);

/** @brief Synchronize a shared mapped byte range and its filesystem barrier.
 * @param file Retained original OFD. @param start First byte. @param end Exclusive end.
 * @return Zero, pending retry, or a negative writeback or persistence error.
 */
int fuse_mmap_sync(const struct task_file *file,uint64_t start,uint64_t end);

/** @brief Queue a bounded slice of background mapped writeback under execution ownership.
 * @return True when a full slice was processed.
 */
bool fuse_writeback_run(void);

/** @brief Check whether the retained mount has permanently lost its daemon or media.
 * @param path Borrowed mounted path. @return True for a disconnected FUSE mount. */
bool fuse_mount_disconnected(const struct vfs_path *path);

/** @brief Retain the connection across ordinary mount teardown.
 * @param path Actual mount root. @return Owned FUSE connection, or NULL. */
struct fuse_connection *fuse_unmount_hold(const struct vfs_path *path);

/** @brief Transfer a successful detach receipt to the syscall and wait if final.
 * @param task Current syscall owner. @param connection Owned connection or NULL.
 * @param status Detach result. @return Status or internal retry.
 * On retry the caller passes NULL and zero to observe the existing receipt. */
int fuse_unmount_finish(struct task *task,struct fuse_connection *connection,int status);

/** @brief Enable FUSE exchanges for this attempt of a userspace syscall.
 * @param task Borrowed current task, nullable. Preserves recorded replies from
 * a parked attempt; execution ownership required. */
void fuse_syscall_begin(struct task *task);

/** @brief Register a pending FUSE wait after provider call stacks have unwound.
 * @param task Borrowed current task, nullable.
 * @param retry True if the dispatcher returned an internal EAGAIN.
 * @return True if the dispatcher must park/retry the current invocation. */
bool fuse_syscall_end(struct task *task,bool retry);

/** @brief Notify the daemon of a caught signal while retaining the syscall.
 * @param task Borrowed signaled task under execution ownership.
 * @return True when delivery must wait for the original syscall result. */
bool fuse_defer_caught_signal(struct task *task);

/** @brief Enter the retry scope of a hardware fault, retaining same-fault replies.
 * @param task Current task. @param address Fault address. @param ip Faulting instruction. */
void fuse_fault_begin(struct task *task,uint64_t address,uint64_t ip);

/** @brief Retire a hardware fault scope or park on its outstanding exchange.
 * @param task Current task. @param retry True on a temporary backing error.
 * @return True when scheduling should wait for a FUSE state change. */
bool fuse_fault_end(struct task *task,bool retry);

/** @brief Release all FUSE exchanges owned by a finishing or interrupted task.
 * @param task Borrowed live task, nullable. Must hold the execution writer. */
void fuse_task_cancel(struct task *task);
#else
/** @copydoc fuse_daemon_replied_eagain */
static inline bool fuse_daemon_replied_eagain(const struct task *task)
{
    (void)task;
    return false;
}
#endif

#endif
