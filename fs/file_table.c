/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/file.h>
#include <linux/dcache.h>
#include <reliefnt/mount.h>
#include <reliefnt/syscall_internal.h>
#include <linux/compiler.h>
#include <linux/capability.h>
#include <linux/init.h>
#include <linux/sysctl.h>
#include <reliefnt/memory_stats.h>
#include <linux/cred.h>
#include <linux/err.h>
#include <linux/export.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <reliefnt/proc_stats.h>
#include <reliefnt/task/types.h>

static atomic_long_t nr_files = ATOMIC_LONG_INIT(0);
static struct files_stat_struct files_stat = { .max_files = NR_FILE };

/** @copydoc get_max_files */
unsigned long get_max_files(void)
{
    return READ_ONCE(files_stat.max_files);
}

/** @copydoc proc_open_file_count */
uint64_t proc_open_file_count(void)
{
    return atomic_long_read(&nr_files);
}

/** @copydoc proc_account_file */
void proc_account_file(int delta)
{
    atomic_long_add_return(delta, &nr_files);
}

/** @copydoc file_max_reached */
bool file_max_reached(void)
{
    return proc_open_file_count() >= get_max_files() && !capable(CAP_SYS_ADMIN);
}

/* Kernel-created files and descriptor-backed files share the same final
 * release path. The provider pins an external inode for the lifetime of its
 * file, or uses the embedded inode for an anonymous object. */
static struct file *alloc_pseudo(struct inode *inode, const char *name, int flags,
                                 const struct file_operations *ops, fmode_t mode)
{
    if (!ops || !name)
        return ERR_PTR(-EINVAL);
    if (!(mode & FMODE_NOACCOUNT) && file_max_reached()) return ERR_PTR(-ENFILE);
    if (!fops_get(ops))
        return ERR_PTR(-ENOENT);
    struct task_file *desc = kzalloc(sizeof(*desc), GFP_KERNEL_ACCOUNT);
    if (!desc)
        goto fail;
    struct file *file = &desc->filp;
    struct task_struct *task = sched_current_task();
    if (task) {
        file->f_cred = get_task_cred(task);
        if (!file->f_cred) {
            kfree(desc);
            goto fail;
        }
    }
    atomic_long_set(&file->f_count, 1);
    desc->used = 1;
    desc->flags = flags & (O_ACCMODE | O_NONBLOCK | O_APPEND | O_DIRECT | O_DSYNC | O_SYNC);
    desc->node.type = RELIEFOS_FS_TYPE_FILE;
    strscpy(desc->path, name, sizeof(desc->path));
    task_file_init_filp(desc);
    if (inode)
        file->f_inode = inode;
    file->f_mapping = file->f_inode->i_mapping;
    file->f_flags = flags;
    file->f_mode = OPEN_FMODE(flags) | FMODE_OPENED | mode;
    if (ops->read || ops->read_iter)
        file->f_mode |= FMODE_CAN_READ;
    if (ops->write || ops->write_iter)
        file->f_mode |= FMODE_CAN_WRITE;
    file->f_op = ops;
    if (!(mode & FMODE_NOACCOUNT)) {
        desc->proc_counted = true;
        proc_account_file(1);
    }
    return file;
fail:
    fops_put(ops);
    return ERR_PTR(-ENOMEM);
}

struct file *alloc_file_pseudo(struct inode *inode, struct vfsmount *mnt, const char *name,
                               int flags, const struct file_operations *ops)
{
    (void)mnt;
    return alloc_pseudo(inode, name, flags, ops, 0);
}
EXPORT_SYMBOL(alloc_file_pseudo);

struct file *alloc_file_pseudo_noaccount(struct inode *inode, struct vfsmount *mnt,
                                         const char *name, int flags,
                                         const struct file_operations *ops)
{
    (void)mnt;
    return alloc_pseudo(inode, name, flags, ops, FMODE_NOACCOUNT);
}
EXPORT_SYMBOL_GPL(alloc_file_pseudo_noaccount);

#ifdef CONFIG_PROC_SYSCTL
static int proc_nr_files(const struct ctl_table *table, int write, void *buffer,
                         size_t *lenp, loff_t *ppos)
{
    if (write) return -EPERM;
    struct files_stat_struct snapshot = {
        .nr_files = proc_open_file_count(), .max_files = get_max_files(),
    };
    struct ctl_table tmp = *table;
    tmp.data = &snapshot;
    return proc_doulongvec_minmax(&tmp, 0, buffer, lenp, ppos);
}

static struct ctl_table fs_stat_sysctls[] = {
    { .procname = "file-nr", .data = &files_stat, .maxlen = sizeof(files_stat),
      .mode = 0444, .proc_handler = proc_nr_files },
    { .procname = "file-max", .data = &files_stat.max_files, .maxlen = sizeof(unsigned long),
      .mode = 0644, .proc_handler = proc_doulongvec_minmax, .extra1 = SYSCTL_LONG_ZERO,
      .extra2 = SYSCTL_LONG_MAX },
    { .procname = "nr_open", .data = &sysctl_nr_open, .maxlen = sizeof(sysctl_nr_open),
      .mode = 0644, .proc_handler = proc_dointvec_minmax, .extra1 = &sysctl_nr_open_min,
      .extra2 = &sysctl_nr_open_max },
};
#endif

static int __init files_maxfiles_init(void)
{
    struct memory_snapshot m;
    memory_snapshot_get(&m);
    unsigned long used = m.total_kib > m.free_kib ? m.total_kib - m.free_kib : 0;
    unsigned long reserve = (used / 4 * 3 / 2) * 4;
    if (m.total_kib > reserve && (m.total_kib - reserve) / 10 > NR_FILE)
        files_stat.max_files = (m.total_kib - reserve) / 10;
#ifdef CONFIG_PROC_SYSCTL
    register_sysctl_init("fs", fs_stat_sysctls);
#endif
    return 0;
}
fs_initcall(files_maxfiles_init);

struct file *dentry_open(const struct path *path, int flags, const struct cred *cred)
{
    if (!path || !path->mnt || !path->dentry || !cred) return ERR_PTR(-EINVAL);
    if (file_max_reached()) return ERR_PTR(-ENFILE);
    struct task_file *desc = kzalloc(sizeof(*desc), GFP_KERNEL_ACCOUNT);
    if (!desc) return ERR_PTR(-ENOMEM);
    struct file *file = &desc->filp;
    desc->used = 1;
    desc->flags = flags & O_PATH ?
        TASK_FILE_FLAG_PATH | (flags & (O_DIRECTORY | O_NOFOLLOW)) : flags & ~O_CLOEXEC;
    desc->node = *vfs_path_node(path);
    desc->proc_counted = true;
    proc_account_file(1);
    atomic_long_set(&file->f_count, 1);
    file->f_cred = get_cred(cred);
    file->f_path = *path;
    path_get(path);
    task_file_init_filp(desc);
    if (flags & O_PATH) {
        file->f_mode = FMODE_PATH | FMODE_OPENED;
        file->f_flags = flags & (O_DIRECTORY | O_NOFOLLOW | O_PATH);
        if (d_inode(path->dentry)) file->f_inode = d_inode(path->dentry);
        return file;
    }
    int rc = vfs_open(path, file);
    if (rc) {
        fput(file);
        return ERR_PTR(rc);
    }
    if (!file->f_op) task_regular_file_init(desc);
    return file;
}
EXPORT_SYMBOL(dentry_open);
