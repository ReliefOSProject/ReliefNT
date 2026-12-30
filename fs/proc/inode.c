/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/uio.h>
#include <linux/completion.h>

struct pde_opener {
    struct file *file;
    struct list_head lh;
    bool closing;
    struct completion *c;
};

static bool use_pde(struct proc_dir_entry *de)
{
    mutex_lock(&de->pde_unload_lock);
    bool live = !READ_ONCE(de->removed);
    if (live) atomic_inc(&de->in_use);
    mutex_unlock(&de->pde_unload_lock);
    return live;
}

static void unuse_pde(struct proc_dir_entry *de)
{
    if (atomic_dec_and_test(&de->in_use) && READ_ONCE(de->removed))
        wake_up_all(&de->pde_unload_wait);
}

/* File close and teardown can both find the opener. The winner calls into
 * the driver without the PDE lock. Its peer keeps the file alive until then. */
static void close_pdeo(struct proc_dir_entry *de, struct pde_opener *opener)
{
    if (opener->closing) {
        DECLARE_COMPLETION_ONSTACK(done);
        opener->c = &done;
        mutex_unlock(&de->pde_unload_lock);
        wait_for_completion(&done);
        return;
    }
    opener->closing = true;
    struct file *file = opener->file;
    mutex_unlock(&de->pde_unload_lock);
    de->proc_ops->proc_release(file_inode(file), file);
    mutex_lock(&de->pde_unload_lock);
    list_del(&opener->lh);
    struct completion *done = opener->c;
    mutex_unlock(&de->pde_unload_lock);
    if (done) complete(done);
    kfree(opener);
}

void proc_entry_rundown(struct proc_dir_entry *de)
{
    mutex_lock(&de->pde_unload_lock);
    WRITE_ONCE(de->removed, true);
    mutex_unlock(&de->pde_unload_lock);
    wait_event(de->pde_unload_wait, !atomic_read(&de->in_use));
    mutex_lock(&de->pde_unload_lock);
    while (!list_empty(&de->pde_openers)) {
        struct pde_opener *p = list_first_entry(&de->pde_openers, struct pde_opener, lh);
        close_pdeo(de, p);
        mutex_lock(&de->pde_unload_lock);
    }
    mutex_unlock(&de->pde_unload_lock);
}

static int proc_reg_open(struct inode *inode, struct file *file)
{
    struct proc_dir_entry *de = PDE(inode);
    if (!use_pde(de)) return -ENOENT;
    const struct proc_ops *ops = de->proc_ops;
    int rc = -ENOMEM;
    struct pde_opener *opener = NULL;
    if (ops->proc_release) {
        opener = kzalloc(sizeof(*opener), GFP_KERNEL);
        if (!opener) goto out;
        opener->file = file;
    }
    if (!ops->proc_lseek) file->f_mode &= ~FMODE_LSEEK;
    rc = ops->proc_open ? ops->proc_open(inode, file) : 0;
    if (rc) kfree(opener);
    else if (opener) {
        mutex_lock(&de->pde_unload_lock);
        list_add(&opener->lh, &de->pde_openers);
        mutex_unlock(&de->pde_unload_lock);
    }
out:
    unuse_pde(de);
    return rc;
}

static int proc_reg_release(struct inode *inode, struct file *file)
{
    struct proc_dir_entry *de = PDE(inode);
    mutex_lock(&de->pde_unload_lock);
    struct pde_opener *opener;
    list_for_each_entry(opener, &de->pde_openers, lh) {
        if (opener->file != file) continue;
        close_pdeo(de, opener);
        return 0;
    }
    mutex_unlock(&de->pde_unload_lock);
    return 0;
}

static ssize_t proc_reg_read_iter(struct kiocb *iocb, struct iov_iter *iter)
{
    struct proc_dir_entry *de = PDE(file_inode(iocb->ki_filp));
    if (!use_pde(de)) return -EIO;
    ssize_t rc = de->proc_ops->proc_read_iter ? de->proc_ops->proc_read_iter(iocb, iter) : -EIO;
    unuse_pde(de);
    return rc;
}

static ssize_t proc_reg_read(struct file *file, char __user *buf, size_t len, loff_t *pos)
{
    struct proc_dir_entry *de = PDE(file_inode(file));
    if (!use_pde(de)) return -EIO;
    ssize_t rc = de->proc_ops->proc_read ? de->proc_ops->proc_read(file, buf, len, pos) : -EIO;
    unuse_pde(de);
    return rc;
}

static ssize_t proc_reg_write(struct file *file, const char __user *buf, size_t len, loff_t *pos)
{
    struct proc_dir_entry *de = PDE(file_inode(file));
    if (!use_pde(de)) return -EIO;
    ssize_t rc = de->proc_ops->proc_write ? de->proc_ops->proc_write(file, buf, len, pos) : -EIO;
    unuse_pde(de);
    return rc;
}

static loff_t proc_reg_llseek(struct file *file, loff_t offset, int whence)
{
    struct proc_dir_entry *de = PDE(file_inode(file));
    if (!use_pde(de)) return -EINVAL;
    loff_t rc = de->proc_ops->proc_lseek ? de->proc_ops->proc_lseek(file, offset, whence) : -ESPIPE;
    unuse_pde(de);
    return rc;
}

static __poll_t proc_reg_poll(struct file *file, poll_table *wait)
{
    struct proc_dir_entry *de = PDE(file_inode(file));
    if (!use_pde(de)) return DEFAULT_POLLMASK;
    __poll_t rc = de->proc_ops->proc_poll ? de->proc_ops->proc_poll(file, wait) : DEFAULT_POLLMASK;
    unuse_pde(de);
    return rc;
}

static long proc_reg_unlocked_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    struct proc_dir_entry *de = PDE(file_inode(file));
    if (!use_pde(de)) return -ENOTTY;
    long rc = de->proc_ops->proc_ioctl ? de->proc_ops->proc_ioctl(file, cmd, arg) : -ENOTTY;
    unuse_pde(de);
    return rc;
}

static int proc_reg_mmap(struct file *file, struct vm_area_struct *vma)
{
    struct proc_dir_entry *de = PDE(file_inode(file));
    if (!use_pde(de)) return -EIO;
    int rc = de->proc_ops->proc_mmap ? de->proc_ops->proc_mmap(file, vma) : -EIO;
    unuse_pde(de);
    return rc;
}

#define PROC_REG_OPS \
    .open = proc_reg_open, .release = proc_reg_release, .llseek = proc_reg_llseek, \
    .write = proc_reg_write, .poll = proc_reg_poll, .unlocked_ioctl = proc_reg_unlocked_ioctl, \
    .mmap = proc_reg_mmap
static const struct file_operations proc_reg_file_ops = {
    PROC_REG_OPS, .read = proc_reg_read,
};
static const struct file_operations proc_iter_file_ops = {
    PROC_REG_OPS, .read_iter = proc_reg_read_iter, .splice_read = copy_splice_read,
};

void proc_get_inode(struct proc_inode *ei, struct proc_dir_entry *de)
{
    struct inode *inode = &ei->vfs_inode;
    ei->pde = de;
    inode->i_private = de->data;
    umode_t mode;
    proc_sys_getattr(de, &mode, &inode->i_uid, &inode->i_gid);
    inode->i_mode = mode;
    inode->i_ino = de->low_ino;
    i_size_write(inode, READ_ONCE(de->size));
    if (!S_ISDIR(de->mode) && use_pde(de)) {
        inode->i_fop = de->proc_ops->proc_read_iter ? &proc_iter_file_ops : &proc_reg_file_ops;
        unuse_pde(de);
    }
}

static int proc_seq_open(struct inode *inode, struct file *file)
{
    struct proc_dir_entry *de = PDE(inode);
    if (de->state_size) return seq_open_private(file, de->seq_ops, de->state_size);
    return seq_open(file, de->seq_ops);
}

static int proc_seq_release(struct inode *inode, struct file *file)
{
    if (PDE(inode)->state_size) return seq_release_private(inode, file);
    return seq_release(inode, file);
}

const struct proc_ops proc_seq_ops = {
    .proc_open = proc_seq_open,
    .proc_read_iter = seq_read_iter,
    .proc_lseek = seq_lseek,
    .proc_release = proc_seq_release,
};

static int proc_single_open(struct inode *inode, struct file *file)
{
    return single_open(file, PDE(inode)->single_show, pde_data(inode));
}

const struct proc_ops proc_single_ops = {
    .proc_open = proc_single_open,
    .proc_read_iter = seq_read_iter,
    .proc_lseek = seq_lseek,
    .proc_release = single_release,
};

int proc_read_de(struct proc_dir_entry *de, u64 offset, void *buffer, u32 len, u32 *done)
{
    struct proc_inode ei = {0};
    proc_get_inode(&ei, de);
    struct inode *inode = &ei.vfs_inode;
    if (!inode->i_fop || !inode->i_fop->read_iter) return -EOPNOTSUPP;
    struct file file = { .f_inode = inode, .f_op = inode->i_fop, .f_mode = FMODE_READ | FMODE_CAN_READ };
    int rc = proc_reg_open(inode, &file);
    if (rc) return rc;
    struct kvec vec = { .iov_base = buffer, .iov_len = len };
    struct iov_iter iter;
    loff_t pos = offset;
    iov_iter_kvec(&iter, ITER_DEST, &vec, 1, len);
    ssize_t n = vfs_iter_read(&file, &iter, &pos, 0);
    proc_reg_release(inode, &file);
    if (n < 0) return n;
    if (done) *done = n;
    return 0;
}
