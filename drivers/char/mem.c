/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/device.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/major.h>
#include <linux/mm.h>
#include <linux/shmem_fs.h>
#include <linux/splice.h>
#include <linux/uio.h>

extern const struct file_operations random_fops, urandom_fops, kmsg_fops;

/* These devices have no meaningful position. Even SEEK_CUR resets f_pos. */
static loff_t null_lseek(struct file *file, loff_t offset, int whence)
{
    (void)offset;
    (void)whence;
    return file->f_pos = 0;
}

static ssize_t read_iter_null(struct kiocb *iocb, struct iov_iter *to)
{
    (void)iocb;
    (void)to;
    return 0;
}

static ssize_t write_iter_null(struct kiocb *iocb, struct iov_iter *from)
{
    (void)iocb;
    size_t n = iov_iter_count(from);
    iov_iter_advance(from, n);
    return n;
}

static int pipe_to_null(struct pipe_inode_info *pipe, struct pipe_buffer *buf,
                        struct splice_desc *sd)
{
    (void)pipe;
    (void)buf;
    return sd->len;
}

static ssize_t splice_write_null(struct pipe_inode_info *pipe, struct file *out,
                                 loff_t *ppos, size_t len, unsigned int flags)
{
    return splice_from_pipe(pipe, out, ppos, len, flags, pipe_to_null);
}

static ssize_t read_iter_zero(struct kiocb *iocb, struct iov_iter *to)
{
    size_t done = 0;
    while (iov_iter_count(to)) {
        size_t bytes = iov_iter_count(to);
        if (bytes > PAGE_SIZE)
            bytes = PAGE_SIZE;
        size_t n = iov_iter_zero(bytes, to);
        if (!n)
            return done ? (ssize_t)done : -EFAULT;
        done += n;
        if (n < bytes || (iocb->ki_flags & IOCB_NOWAIT))
            break;
    }
    return done;
}

static int mmap_zero(struct file *file, struct vm_area_struct *vma)
{
    (void)file;
    if (vma->vm_flags & VM_SHARED)
        return shmem_zero_setup(vma);
    vma_set_anonymous(vma);
    return 0;
}

static ssize_t write_full(struct file *file, const char __user *buf, size_t count, loff_t *pos)
{
    (void)file;
    (void)buf;
    (void)count;
    (void)pos;
    return -ENOSPC;
}

static const struct file_operations null_fops = {
    .llseek = null_lseek, .read_iter = read_iter_null, .write_iter = write_iter_null,
    .splice_write = splice_write_null,
};
static const struct file_operations zero_fops = {
    .llseek = null_lseek, .read_iter = read_iter_zero, .write_iter = write_iter_null,
    .splice_read = copy_splice_read, .splice_write = splice_write_null,
    .mmap = mmap_zero,
};
static const struct file_operations full_fops = {
    .llseek = null_lseek, .read_iter = read_iter_zero, .write = write_full,
    .splice_read = copy_splice_read,
};

static const struct memdev {
    const char *name;
    const struct file_operations *fops;
    umode_t mode;
    fmode_t fmode;
} devlist[] = {
    [3] = { "null", &null_fops, 0666, FMODE_NOWAIT },
    [5] = { "zero", &zero_fops, 0666, FMODE_NOWAIT },
    [7] = { "full", &full_fops, 0666, 0 },
    [8] = { "random", &random_fops, 0666, 0 },
    [9] = { "urandom", &urandom_fops, 0666, 0 },
    [11] = { "kmsg", &kmsg_fops, 0600, 0 },
};

static int memory_open(struct inode *inode, struct file *file)
{
    unsigned int n = iminor(inode);
    if (n >= sizeof(devlist) / sizeof(devlist[0]) || !devlist[n].fops)
        return -ENXIO;
    replace_fops(file, devlist[n].fops);
    file->f_mode |= devlist[n].fmode;
    return file->f_op->open ? file->f_op->open(inode, file) : 0;
}

static char *mem_devnode(const struct device *dev, umode_t *mode)
{
    if (mode)
        *mode = devlist[MINOR(dev->devt)].mode;
    return NULL;
}

static const struct file_operations memory_fops = { .open = memory_open };
static const struct class mem_class = { .name = "mem", .devnode = mem_devnode };

static int __init chr_dev_init(void)
{
    int rc = register_chrdev(MEM_MAJOR, "mem", &memory_fops);
    if (rc)
        return rc;
    rc = class_register(&mem_class);
    if (rc)
        goto unregister;
    for (unsigned int i = 0; i < sizeof(devlist) / sizeof(devlist[0]); ++i) {
        if (!devlist[i].name)
            continue;
        struct device *dev = device_create(&mem_class, NULL, MKDEV(MEM_MAJOR, i),
                                           NULL, "%s", devlist[i].name);
        if (IS_ERR(dev)) {
            rc = PTR_ERR(dev);
            while (i--)
                if (devlist[i].name)
                    device_destroy(&mem_class, MKDEV(MEM_MAJOR, i));
            class_unregister(&mem_class);
            goto unregister;
        }
    }
    return 0;
unregister:
    unregister_chrdev(MEM_MAJOR, "mem");
    return rc;
}
fs_initcall(chr_dev_init);
