/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_FDTABLE_H
#define _LINUX_FDTABLE_H
#include <linux/atomic.h>
#include <linux/bitops.h>
#include <linux/spinlock.h>
#include <linux/compiler.h>

struct file;
struct task_struct;
#define NR_OPEN_DEFAULT BITS_PER_LONG

/** @brief Installed files and descriptor-local state, indexed from descriptor zero. */
struct fdtable {
    unsigned int max_fds;
    struct file **fd;
    unsigned long *close_on_exec;
    unsigned long *open_fds;
    unsigned long *full_fds_bits;
};

struct files_struct {
    atomic_t count;
    bool resize_in_progress;
    struct fdtable *fdt;
    struct fdtable fdtab;
    spinlock_t file_lock;
    unsigned int next_fd;
    unsigned long close_on_exec_init[1];
    unsigned long open_fds_init[1];
    unsigned long full_fds_bits_init[1];
    struct file *fd_array[NR_OPEN_DEFAULT];
    u64 lock_owner; /* Opaque POSIX lock owner for FUSE. */
};

struct fd_range { unsigned int from, to; };

#define files_fdtable(files) READ_ONCE((files)->fdt)
static inline struct file *files_lookup_fd_raw(struct files_struct *files, unsigned int fd)
{
    struct fdtable *fdt = files_fdtable(files);
    return fd < fdt->max_fds ? READ_ONCE(fdt->fd[fd]) : NULL;
}
static inline struct file *files_lookup_fd_locked(struct files_struct *files, unsigned int fd)
{
    return files_lookup_fd_raw(files, fd);
}
static inline bool close_on_exec(unsigned int fd, const struct files_struct *files)
{
    return test_bit(fd, files_fdtable(files)->close_on_exec);
}
static inline bool fd_is_open(unsigned int fd, const struct fdtable *fdt)
{
    return test_bit(fd, fdt->open_fds);
}
struct files_struct *alloc_files(void);
struct files_struct *dup_fd(struct files_struct *old, struct fd_range *punch);
void put_files_struct(struct files_struct *files);
void do_close_on_exec(struct files_struct *files);
int iterate_fd(struct files_struct *files, unsigned int start,
               int (*fn)(const void *, struct file *, unsigned int), const void *data);
int close_fd(unsigned int fd);
struct file *file_close_fd(unsigned int fd);
int replace_fd(unsigned int fd, struct file *file, unsigned int flags);
int __get_unused_fd_flags(unsigned int flags, unsigned long nofile);
void set_close_on_exec(unsigned int fd, int flag);
bool get_close_on_exec(unsigned int fd);
#endif
