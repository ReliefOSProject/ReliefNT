/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_FS_H
#define RELIEFNT_LINUX_FS_H
#include <linux/kdev_t.h>
#include <uapi/linux/fs.h>
#include <linux/types.h>
#include <linux/fcntl.h>
#include <linux/errno.h>

typedef unsigned int fmode_t;
typedef unsigned int __poll_t;
typedef __kernel_rwf_t rwf_t;

#define FMODE_READ      ((fmode_t)1 << 0)
#define FMODE_WRITE     ((fmode_t)1 << 1)
#define FMODE_LSEEK     ((fmode_t)1 << 2)
#define FMODE_PREAD     ((fmode_t)1 << 3)
#define FMODE_PWRITE    ((fmode_t)1 << 4)
#define FMODE_PATH      ((fmode_t)1 << 14)
#define FMODE_ATOMIC_POS ((fmode_t)1 << 15)
#define FMODE_NOWAIT    ((fmode_t)1 << 27)
#define FMODE_CAN_ATOMIC_WRITE ((fmode_t)1 << 7)
#define FMODE_CAN_READ  ((fmode_t)1 << 17)
#define FMODE_CAN_WRITE ((fmode_t)1 << 18)
#define FMODE_OPENED    ((fmode_t)1 << 19)
#define FMODE_STREAM    ((fmode_t)1 << 21)
#define OPEN_FMODE(flags) ((fmode_t)(((flags) + 1) & LINUX_O_ACCMODE))

struct module;
struct file;
struct iov_iter;
struct task;
struct kiocb {
    struct file *ki_filp;
    loff_t ki_pos;
    void (*ki_complete)(struct kiocb *, long);
    void *private;
    int ki_flags;
    /* Only native syscall dispatch may preserve an in-flight page stage. */
    struct task *native_task;
    bool native_shared_pos, native_replay;
};
#define IOCB_HIPRI RWF_HIPRI
#define IOCB_DSYNC RWF_DSYNC
#define IOCB_SYNC RWF_SYNC
#define IOCB_NOWAIT RWF_NOWAIT
#define IOCB_APPEND RWF_APPEND
#define IOCB_DIRECT (1 << 17)
#define IOCB_WRITE (1 << 18)
#define MAX_RW_COUNT 0x7ffff000UL
struct vm_area_struct;
struct inode {
    uint32_t i_rdev;
    unsigned int i_mode;
    unsigned long i_ino;
    loff_t i_size;
};
typedef struct poll_table_struct {
    __poll_t _key;
} poll_table;

static inline __poll_t poll_requested_events(const poll_table *p)
{
    return p ? p->_key : ~(__poll_t)0;
}
struct file_operations {
    struct module *owner;
    loff_t (*llseek)(struct file *, loff_t, int);
    ssize_t (*read)(struct file *, char __user *, size_t, loff_t *);
    ssize_t (*write)(struct file *, const char __user *, size_t, loff_t *);
    ssize_t (*read_iter)(struct kiocb *, struct iov_iter *);
    ssize_t (*write_iter)(struct kiocb *, struct iov_iter *);
    __poll_t (*poll)(struct file *, struct poll_table_struct *);
    long (*unlocked_ioctl)(struct file *, unsigned int, unsigned long);
    int (*mmap)(struct file *, struct vm_area_struct *);
    int (*open)(struct inode *, struct file *);
    int (*release)(struct inode *, struct file *);
};

/* Embedded in the canonical open file description. The descriptor table
 * owns close-on-exec and the native layer owns the single reference count. */
struct file {
    struct inode *f_inode;
    const struct file_operations *f_op;
    const struct cred *f_cred;
    void *private_data;
    unsigned int f_flags;
    fmode_t f_mode;
    union {
        loff_t f_pos;
        uint64_t f_pos_bits; /* Unsigned native directory cookies and storage offsets. */
    };
};

static inline struct inode *file_inode(const struct file *file) { return file->f_inode; }
static inline loff_t i_size_read(const struct inode *inode) { return __atomic_load_n(&inode->i_size, __ATOMIC_ACQUIRE); }
static inline void i_size_write(struct inode *inode, loff_t size) { __atomic_store_n(&inode->i_size, size, __ATOMIC_RELEASE); }
static inline int iocb_flags(const struct file *file)
{
    unsigned int flags = file->f_flags;
    return (flags & LINUX_O_APPEND ? IOCB_APPEND : 0) |
           (flags & LINUX_O_DSYNC ? IOCB_DSYNC : 0) |
           ((flags & LINUX_O_SYNC) == LINUX_O_SYNC ? IOCB_SYNC : 0) |
           (flags & LINUX_O_DIRECT ? IOCB_DIRECT : 0);
}
static inline bool is_sync_kiocb(const struct kiocb *iocb) { return !iocb->ki_complete; }
static inline int kiocb_set_rw_flags(struct kiocb *iocb, rwf_t flags, int writing)
{
    if (flags & ~RWF_SUPPORTED) return -EOPNOTSUPP;
    if ((flags & RWF_APPEND) && (flags & RWF_NOAPPEND)) return -EINVAL;
    if ((flags & RWF_NOWAIT) && !(iocb->ki_filp->f_mode & FMODE_NOWAIT)) return -EOPNOTSUPP;
    if ((flags & RWF_ATOMIC) && (!writing || !(iocb->ki_filp->f_mode & FMODE_CAN_ATOMIC_WRITE)))
        return -EOPNOTSUPP;
    if (flags & RWF_NOAPPEND) iocb->ki_flags &= ~IOCB_APPEND;
    if (flags & RWF_SYNC) iocb->ki_flags |= IOCB_DSYNC;
    iocb->ki_flags |= flags;
    return 0;
}
struct task *sched_current_task(void);
static inline void init_sync_kiocb(struct kiocb *iocb, struct file *file)
{
    *iocb = (struct kiocb){.ki_filp = file, .ki_flags = iocb_flags(file),
                           .native_task = sched_current_task()};
}
ssize_t vfs_iter_read(struct file *file, struct iov_iter *iter, loff_t *pos, rwf_t flags);
ssize_t vfs_iter_write(struct file *file, struct iov_iter *iter, loff_t *pos, rwf_t flags);
ssize_t vfs_read(struct file *file, char __user *buf, size_t count, loff_t *pos);
ssize_t vfs_write(struct file *file, const char __user *buf, size_t count, loff_t *pos);
ssize_t kernel_read(struct file *file, void *buf, size_t count, loff_t *pos);
ssize_t kernel_write(struct file *file, const void *buf, size_t count, loff_t *pos);
loff_t vfs_llseek(struct file *file, loff_t offset, int whence);
static inline unsigned int imajor(const struct inode *inode) { return MAJOR(inode->i_rdev); }
static inline unsigned int iminor(const struct inode *inode) { return MINOR(inode->i_rdev); }
struct file *get_file(struct file *file);
long file_count(const struct file *file);
loff_t noop_llseek(struct file *file, loff_t offset, int whence);
int nonseekable_open(struct inode *inode, struct file *file);
int stream_open(struct inode *inode, struct file *file);
#endif
