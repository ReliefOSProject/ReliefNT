/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/file.h>
#include <reliefnt/export.h>
#include <reliefnt/sched.h>

/** @brief Pin a live Linux file under the native execution transaction.
 * @param file Stable canonical open file, never a descriptor slot.
 * @return The same file with one additional owned reference.
 */
struct file *get_file(struct file *file)
{
    struct task_file *backing = task_file_get(task_file_from_filp(file));
    return backing ? &backing->filp : NULL;
}
EXPORT_SYMBOL(get_file);

/** @brief Return a snapshot of the canonical OFD reference count.
 * @param file Borrowed stable file. @return Number of outstanding references.
 */
long file_count(const struct file *file)
{
    const struct task_file *backing =
        (const struct task_file *)((const char *)file - offsetof(struct task_file, filp));
    return backing->references;
}
EXPORT_SYMBOL(file_count);

/** @brief Consume one reference, including final provider release if necessary.
 * @param file Owned stable file. Execution context may perform backend I/O.
 */
void fput(struct file *file)
{
    if (file)
        task_file_put(task_file_from_filp(file));
}
EXPORT_SYMBOL(fput);

/** @brief Resolve and retain an fd, with optional exclusion of path-only opens.
 * @param task Borrowed table owner, serialized with close and reuse.
 * @param fd Native unsigned descriptor. @param raw Include O_PATH.
 * @return One pinned file, or NULL on absent descriptor or failed promotion.
 */
static struct file *get_fd_file(struct task *task, unsigned int fd, bool raw)
{
    if (!task || fd >= SCHED_NR_OPEN)
        return NULL;
    struct task_file *file = task_file_for_fd(task, (int)fd);
    if (!file || (!raw && (file->flags & TASK_FILE_FLAG_PATH)))
        return NULL;
    file = task_file_get(file);
    if (!file)
        return NULL;
    task_file_init_filp(file);
    file->filp.f_mode |= FMODE_OPENED;
    return &file->filp;
}

/** @brief Pin a descriptor, including O_PATH, from a live borrowed task.
 * @param task Borrowed task. @param fd Descriptor. @return File for fput or NULL.
 */
struct file *fget_task(struct task *task, unsigned int fd)
{
    return get_fd_file(task, fd, true);
}
EXPORT_SYMBOL(fget_task);

/** @brief Pin a non-O_PATH descriptor in the current task.
 * @param fd Descriptor. @return File for fput or NULL.
 */
struct file *fget(unsigned int fd)
{
    return get_fd_file(sched_current_task(), fd, false);
}
EXPORT_SYMBOL(fget);

/** @brief Pin any file descriptor in the current task, including O_PATH.
 * @param fd Descriptor. @return File for fput or NULL.
 */
struct file *fget_raw(unsigned int fd)
{
    return fget_task(sched_current_task(), fd);
}
EXPORT_SYMBOL(fget_raw);

/** @brief Acquire a non-path fd with an explicit reference across execution waits.
 * @param fd Descriptor. @return Handle for fdput, possibly empty.
 */
struct fd fdget(unsigned int fd)
{
    struct file *file = fget(fd);
    return file ? CLONED_FD(file) : EMPTY_FD;
}
EXPORT_SYMBOL(fdget);

/** @brief Acquire an fd including O_PATH, safe across close and reuse.
 * @param fd Descriptor. @return Handle for fdput, possibly empty.
 */
struct fd fdget_raw(unsigned int fd)
{
    struct file *file = fget_raw(fd);
    return file ? CLONED_FD(file) : EMPTY_FD;
}
EXPORT_SYMBOL(fdget_raw);

/** @brief Report f_pos without moving it. The VFS has validated whence.
 * @param file Pinned file. @param offset Ignored. @param whence Ignored.
 * @return Current shared file position.
 */
loff_t noop_llseek(struct file *file, loff_t offset, int whence)
{
    (void)offset;
    (void)whence;
    return file->f_pos;
}
EXPORT_SYMBOL(noop_llseek);

/** @brief Disable seek and positional I/O before file publication.
 * @param inode Borrowed inode. @param file Opening file. @return Zero.
 */
int nonseekable_open(struct inode *inode, struct file *file)
{
    (void)inode;
    file->f_mode &= ~(FMODE_LSEEK | FMODE_PREAD | FMODE_PWRITE);
    return 0;
}
EXPORT_SYMBOL(nonseekable_open);

/** @brief Select positionless I/O for an opening stream.
 * @param inode Borrowed inode. @param file Opening file. @return Zero.
 */
int stream_open(struct inode *inode, struct file *file)
{
    nonseekable_open(inode, file);
    file->f_mode |= FMODE_STREAM;
    return 0;
}
EXPORT_SYMBOL(stream_open);
