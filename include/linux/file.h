/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_FILE_H
#define RELIEFNT_LINUX_FILE_H
#include <linux/fs.h>
struct task_struct;
struct vfsmount;
struct file *alloc_file_pseudo(struct inode *inode, struct vfsmount *mnt, const char *name,
                               int flags, const struct file_operations *ops);
struct file *alloc_file_pseudo_noaccount(struct inode *inode, struct vfsmount *mnt, const char *name,
                                         int flags, const struct file_operations *ops);

int get_unused_fd_flags(unsigned int flags);
void put_unused_fd(unsigned int fd);
void fd_install(unsigned int fd, struct file *file);
void fput(struct file *file);
struct file *fget(unsigned int fd);
struct file *fget_raw(unsigned int fd);
struct file *fget_task(struct task_struct *task, unsigned int fd);

struct fd { unsigned long word; };
#define FDPUT_FPUT 1UL
#define FDPUT_POS_UNLOCK 2UL
#define EMPTY_FD ((struct fd){0})
#define fd_file(fd) ((struct file *)((fd).word & ~(FDPUT_FPUT | FDPUT_POS_UNLOCK)))
static inline bool fd_empty(struct fd fd) { return !fd.word; }
static inline struct fd BORROWED_FD(struct file *file)
{
    return (struct fd){ (unsigned long)file };
}
static inline struct fd CLONED_FD(struct file *file)
{
    return (struct fd){ (unsigned long)file | FDPUT_FPUT };
}
static inline void fdput(struct fd fd)
{
    if (fd.word & FDPUT_FPUT)
        fput(fd_file(fd));
}
struct fd fdget(unsigned int fd);
struct fd fdget_raw(unsigned int fd);
#endif
