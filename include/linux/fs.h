/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_FS_H
#define RELIEFNT_LINUX_FS_H
#include <linux/kdev_t.h>
#include <linux/path.h>
#include <linux/atomic.h>
#include <linux/uidgid.h>
#include <linux/xarray.h>
#include <linux/module.h>
#include <uapi/linux/fs.h>
#include <linux/types.h>
#include <linux/fcntl.h>
#include <linux/errno.h>

#define MNT_FORCE       1
#define MNT_DETACH      2
#define MNT_EXPIRE      4
#define UMOUNT_NOFOLLOW 8

typedef unsigned int fmode_t;
typedef unsigned int __poll_t;
typedef __kernel_rwf_t rwf_t;

#define FMODE_READ      ((fmode_t)1 << 0)
#define FMODE_WRITE     ((fmode_t)1 << 1)
#define FMODE_LSEEK     ((fmode_t)1 << 2)
#define FMODE_PREAD     ((fmode_t)1 << 3)
#define FMODE_PWRITE    ((fmode_t)1 << 4)
#define FMODE_WRITE_RESTRICTED ((fmode_t)1 << 6)
#define FMODE_CAN_ODIRECT ((fmode_t)1 << 22)
#define FMODE_NOACCOUNT ((fmode_t)1 << 29)
#define FMODE_PATH      ((fmode_t)1 << 14)
#define FMODE_ATOMIC_POS ((fmode_t)1 << 15)
#define FMODE_NEED_UNMOUNT ((fmode_t)1 << 28)
#define FMODE_NOWAIT    ((fmode_t)1 << 27)
#define FMODE_CAN_ATOMIC_WRITE ((fmode_t)1 << 7)
#define FMODE_CAN_READ  ((fmode_t)1 << 17)
#define FMODE_CAN_WRITE ((fmode_t)1 << 18)
#define FMODE_OPENED    ((fmode_t)1 << 19)
#define FMODE_STREAM    ((fmode_t)1 << 21)
#define OPEN_FMODE(flags) ((fmode_t)(((flags) + 1) & LINUX_O_ACCMODE))

struct module;
struct file;
extern unsigned int sysctl_nr_open, sysctl_nr_open_min, sysctl_nr_open_max;
/** @brief Return the system-wide ceiling on accounted open files. */
unsigned long get_max_files(void);
struct iov_iter;
struct task_struct;
struct kiocb {
    struct file *ki_filp;
    loff_t ki_pos;
    void (*ki_complete)(struct kiocb *, long);
    void *private;
    int ki_flags;
    /* Only native syscall dispatch may preserve an in-flight page stage. */
    struct task_struct *native_task;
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
struct cdev;
struct address_space {
    struct inode *host;
    struct xarray i_pages;
    gfp_t gfp_mask;
    unsigned long nrpages;
    void *private_data;
};
struct inode;
struct seq_file;
struct fs_context;
struct fs_parameter_spec;
struct filename {
    const char *name;
    const char __user *uptr;
    atomic_t refcnt;
    struct audit_names *aname;
    const char iname[];
};

/** @brief Retain a kernel pathname for a lookup or filesystem parameter. */
struct filename *getname_kernel(const char *filename);
/** @brief Release one pathname reference. */
void putname(struct filename *name);

struct super_block;
#define FS_REQUIRES_DEV 1
#define FS_BINARY_MOUNTDATA 2
#define FS_HAS_SUBTYPE 4
#define FS_USERNS_MOUNT 8
#define FS_ALLOW_IDMAP 32
#define FS_RENAME_DOES_D_MOVE 32768

struct file_system_type {
    const char *name;
    int fs_flags;
    int (*init_fs_context)(struct fs_context *);
    const struct fs_parameter_spec *parameters;
    struct dentry *(*mount)(struct file_system_type *, int, const char *, void *);
    void (*kill_sb)(struct super_block *);
    struct module *owner;
    struct file_system_type *next;
    struct hlist_head fs_supers;
};

int register_filesystem(struct file_system_type *type);
int unregister_filesystem(struct file_system_type *type);
struct file_system_type *get_fs_type(const char *name);
struct file_system_type *get_filesystem(struct file_system_type *type);
void put_filesystem(struct file_system_type *type);
struct super_operations {
    int (*show_options)(struct seq_file *, struct dentry *);
    void (*evict_inode)(struct inode *);
};
#define SB_RDONLY      (1UL << 0)
#define SB_NOSUID      (1UL << 1)
#define SB_NODEV       (1UL << 2)
#define SB_NOEXEC      (1UL << 3)
#define SB_SYNCHRONOUS (1UL << 4)
#define SB_MANDLOCK    (1UL << 6)
#define SB_DIRSYNC     (1UL << 7)
#define SB_NOATIME     (1UL << 10)
#define SB_NODIRATIME  (1UL << 11)
#define SB_LAZYTIME    (1UL << 25)
#define SB_I_NOIDMAP 0x00002000
struct super_block {
    unsigned long s_flags;
    unsigned long s_iflags;
    struct file_system_type *s_type;
    struct dentry *s_root;
    struct list_head s_mounts;
    struct user_namespace *s_user_ns;
    const struct super_operations *s_op;
    const struct dentry_operations *s_d_op;
    unsigned long s_magic;
    dev_t s_dev;
    unsigned long s_blocksize;
    void *s_fs_info;
};
static inline bool sb_rdonly(const struct super_block *sb) { return sb->s_flags & SB_RDONLY; }

#define S_IMMUTABLE (1U << 3)
#define IS_IMMUTABLE(inode) ((inode)->i_flags & S_IMMUTABLE)
struct inode {
    unsigned int i_flags;
    struct super_block *i_sb;
    void *i_private;
    const struct file_operations *i_fop;
    kuid_t i_uid;
    kgid_t i_gid;
    struct address_space *i_mapping;
    union {
        struct cdev *i_cdev;
        struct pipe_inode_info *i_pipe;
    };
    dev_t i_rdev;
    unsigned int i_mode;
    unsigned long i_ino;
    loff_t i_size;
    unsigned char i_blkbits;
};
struct wait_queue_head;
struct poll_table_struct;
typedef void (*poll_queue_proc)(struct file *, struct wait_queue_head *, struct poll_table_struct *);
typedef struct poll_table_struct {
    poll_queue_proc _qproc;
    __poll_t _key;
} poll_table;

static inline __poll_t poll_requested_events(const poll_table *p)
{
    return p ? p->_key : ~(__poll_t)0;
}
typedef unsigned int fop_flags_t;
#define FOP_UNSIGNED_OFFSET ((fop_flags_t)(1U << 5))

struct pipe_inode_info;
struct file_operations {
    struct module *owner;
    loff_t (*llseek)(struct file *, loff_t, int);
    ssize_t (*read)(struct file *, char __user *, size_t, loff_t *);
    ssize_t (*write)(struct file *, const char __user *, size_t, loff_t *);
    ssize_t (*read_iter)(struct kiocb *, struct iov_iter *);
    ssize_t (*write_iter)(struct kiocb *, struct iov_iter *);
    __poll_t (*poll)(struct file *, struct poll_table_struct *);
    long (*unlocked_ioctl)(struct file *, unsigned int, unsigned long);
    long (*compat_ioctl)(struct file *, unsigned int, unsigned long);
    int (*mmap)(struct file *, struct vm_area_struct *);
    int (*open)(struct inode *, struct file *);
    int (*release)(struct inode *, struct file *);
    int (*fsync)(struct file *, loff_t, loff_t, int);
    ssize_t (*splice_write)(struct pipe_inode_info *, struct file *, loff_t *, size_t, unsigned int);
    ssize_t (*splice_read)(struct file *, loff_t *, struct pipe_inode_info *, size_t, unsigned int);
    fop_flags_t fop_flags;
};

ssize_t copy_splice_read(struct file *in, loff_t *ppos, struct pipe_inode_info *pipe,
                         size_t len, unsigned int flags);
ssize_t iter_file_splice_write(struct pipe_inode_info *pipe, struct file *out, loff_t *ppos,
                               size_t len, unsigned int flags);
extern const struct file_operations def_blk_fops;

/* Embedded in the canonical open file description. The descriptor table
 * owns close-on-exec and the native layer owns the single reference count. */
struct file {
    atomic_long_t f_count;
    struct path f_path;
    struct inode *f_inode;
    struct address_space *f_mapping;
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

/** @brief Reopen a file using its original credentials and status flags. */
/** @brief Open a previously resolved path and pin the caller-provided credentials. */
struct file *dentry_open(const struct path *path, int flags, const struct cred *cred);
struct kstat;
/** @brief Query inode attributes through a held mount and dentry. */
int vfs_getattr(const struct path *path, struct kstat *stat, u32 request_mask, unsigned int query_flags);
int vfs_getattr_nosec(const struct path *path, struct kstat *stat, u32 request_mask, unsigned int query_flags);
/** @brief Set the mount identity and mount-root attribute for a resolved path. */
void statx_mnt(const struct path *path, struct kstat *stat, u32 request_mask);
struct file *file_clone_open(struct file *file);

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
struct task_struct *sched_current_task(void);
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
#define CHRDEV_MAJOR_MAX 512
#define CHRDEV_MAJOR_DYN_END 234
#define CHRDEV_MAJOR_DYN_EXT_START 511
#define CHRDEV_MAJOR_DYN_EXT_END 384
int register_chrdev_region(dev_t from, unsigned int count, const char *name);
int alloc_chrdev_region(dev_t *dev, unsigned int baseminor, unsigned int count, const char *name);
void unregister_chrdev_region(dev_t from, unsigned int count);
int __register_chrdev(unsigned int major, unsigned int baseminor, unsigned int count,
                      const char *name, const struct file_operations *fops);
void __unregister_chrdev(unsigned int major, unsigned int baseminor, unsigned int count,
                         const char *name);
static inline int register_chrdev(unsigned int major, const char *name,
                                  const struct file_operations *fops)
{
    return __register_chrdev(major, 0, 256, name, fops);
}
static inline void unregister_chrdev(unsigned int major, const char *name)
{
    __unregister_chrdev(major, 0, 256, name);
}
static inline const struct file_operations *fops_get(const struct file_operations *ops)
{
    return ops && try_module_get(ops->owner) ? ops : NULL;
}
static inline void fops_put(const struct file_operations *ops)
{
    if (ops) module_put(ops->owner);
}
static inline void replace_fops(struct file *file, const struct file_operations *ops)
{
    fops_put(file->f_op);
    file->f_op = ops;
}
int nonseekable_open(struct inode *inode, struct file *file);
int stream_open(struct inode *inode, struct file *file);
#endif
