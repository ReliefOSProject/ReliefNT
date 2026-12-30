/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/anon_inodes.h>
#include <linux/cred.h>
#include <linux/err.h>
#include <linux/export.h>
#include <linux/file.h>
#include <linux/slab.h>
#include <linux/sprintf.h>
#include <reliefnt/task/types.h>

static struct super_block anon_inode_sb = {
    .s_magic = ANON_INODE_FS_MAGIC, .s_blocksize = PAGE_SIZE,
};
static unsigned long anon_inode_number;

/** @brief Create one stable open file. A later fd_install transfers its initial reference. */
struct file *anon_inode_getfile_fmode(const char *name, const struct file_operations *fops,
                                      void *priv, int flags, fmode_t f_mode)
{
    if (!name || !fops) return ERR_PTR(-EINVAL);
    struct file *file = alloc_file_pseudo(NULL, NULL, name, flags & (O_ACCMODE | O_NONBLOCK), fops);
    if (IS_ERR(file))
        return file;
    struct task_file *description = task_file_from_filp(file);
    snprintf(description->path, sizeof(description->path), "anon_inode:%s", name);
    file->f_mode |= f_mode;
    file->private_data = priv;
    file->f_inode->i_mode = 0600;
    file->f_inode->i_sb = &anon_inode_sb;
    file->f_inode->i_ino = __atomic_add_fetch(&anon_inode_number, 1UL, __ATOMIC_RELAXED);
    if (file->f_cred) {
        file->f_inode->i_uid = file->f_cred->fsuid;
        file->f_inode->i_gid = file->f_cred->fsgid;
    }
    return file;
}
EXPORT_SYMBOL_GPL(anon_inode_getfile_fmode);

struct file *anon_inode_getfile(const char *name, const struct file_operations *fops,
                                void *priv, int flags)
{
    return anon_inode_getfile_fmode(name, fops, priv, flags, 0);
}
EXPORT_SYMBOL_GPL(anon_inode_getfile);

int anon_inode_getfd(const char *name, const struct file_operations *fops,
                     void *priv, int flags)
{
    int fd = get_unused_fd_flags(flags);
    if (fd < 0) return fd;
    struct file *file = anon_inode_getfile(name, fops, priv, flags);
    if (IS_ERR(file)) {
        put_unused_fd(fd);
        return PTR_ERR(file);
    }
    fd_install(fd, file);
    return fd;
}
EXPORT_SYMBOL_GPL(anon_inode_getfd);
