/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/compiler.h>
#include <linux/cred.h>
#include <linux/err.h>
#include <linux/export.h>
#include <linux/file.h>
#include <linux/init.h>
#include <linux/nsfs.h>
#include <linux/pid_namespace.h>
#include <linux/proc_ns.h>
#include <linux/sched.h>
#include <linux/sprintf.h>
#include <linux/stat.h>
#include <linux/statfs.h>
#include <linux/uaccess.h>
#include <linux/user_namespace.h>
#include <uapi/linux/magic.h>
#include "internal.h"
#include "vfs/mount_internal.h"

#define NSFS_DEVICE 204u
static struct vfsmount *nsfs_mnt;
static long ns_ioctl(struct file *file, unsigned int cmd, unsigned long arg);

static const struct file_operations ns_file_operations = {
    .unlocked_ioctl = ns_ioctl,
    .compat_ioctl = ns_ioctl,
};

static char *ns_dname(struct dentry *dentry, char *buf, int size)
{
    struct ns_common *ns = get_proc_ns(d_inode(dentry));
    int len = snprintf(buf, size, "%s:[%u]", ns->ops->name, ns->inum);
    return len >= size ? ERR_PTR(-ENAMETOOLONG) : buf;
}

const struct dentry_operations ns_dentry_operations = {
    .d_prune = stashed_dentry_prune,
    .d_dname = ns_dname,
};

static void nsfs_put_data(void *data)
{
    struct ns_common *ns = data;
    ns->ops->put(ns);
}

static void nsfs_evict(struct inode *inode)
{
    nsfs_put_data(get_proc_ns(inode));
}

static int nsfs_init_inode(struct inode *inode, void *data)
{
    struct ns_common *ns = data;
    inode->i_ino = ns->inum;
    inode->i_fop = &ns_file_operations;
    inode->i_mode |= 0444;
    inode->i_private = ns;
    return 0;
}

static const struct super_operations nsfs_ops = {
    .evict_inode = nsfs_evict,
};
static const struct stashed_operations nsfs_stashed_ops = {
    .put_data = nsfs_put_data, .init_inode = nsfs_init_inode,
};
static struct super_block nsfs_sb = {
    .s_dev = NSFS_DEVICE, .s_magic = NSFS_MAGIC, .s_blocksize = 4096,
    .s_op = &nsfs_ops, .s_d_op = &ns_dentry_operations, .s_fs_info = (void *)&nsfs_stashed_ops,
};

/** @brief A detached namespace backend has no named children. */
static int nsfs_lookup(void *context, const struct storage_node *parent,
                       const char *name, struct storage_node *out)
{
    (void)context; (void)parent; (void)name; (void)out;
    return -ENOENT;
}

static int nsfs_retain(void *context, const struct storage_node *node, void **pin)
{
    (void)context;
    (void)node;
    *pin = NULL;
    return 0;
}

static void nsfs_release(void *context, const struct storage_node *node, void *pin)
{
    (void)context; (void)node; (void)pin;
}

/** @brief Compare inode identities in the same retained namespace. */
static bool nsfs_same(void *context, const struct storage_node *a, const struct storage_node *b)
{
    (void)context;
    return a->type == b->type && a->entry_id == b->entry_id;
}

/** @brief Namespace handles have metadata and ioctls, not a byte stream. */
static int nsfs_read(void *context, const struct storage_node *node, uint64_t offset,
                     void *buffer, uint32_t capacity, uint32_t *read, uint64_t flags)
{
    (void)context; (void)node; (void)offset; (void)buffer; (void)capacity; (void)flags;
    *read = 0;
    return -EINVAL;
}

/** @brief Report immutable root-owned permissions on the synthetic inode. */
static int nsfs_permissions(void *context, const struct path *path,
                            struct reliefos_permissions *value, bool write)
{
    (void)context;
    if (write) return -EPERM;
    *value = (struct reliefos_permissions){vfs_path_node(path)->type == RELIEFOS_FS_TYPE_DIR ? 0555 : 0444, 0, 0};
    return 0;
}

/** @brief Export the stable namespace inode on the common nsfs device. */
static int nsfs_getattr(void *context, const struct path *path, struct kstat *out)
{
    (void)context;
    int rc = vfs_stat_basic(vfs_path_node(path), out);
    if (rc) return rc;
    struct reliefos_permissions mode;
    nsfs_permissions(context, path, &mode, false);
    out->mode |= mode.mode;
    out->dev = NSFS_DEVICE;
    return 0;
}

/** @brief Report the nsfs filesystem type without exposing a backing device. */
static int nsfs_statfs(void *context, const struct storage_node *node, struct kstatfs *out)
{
    (void)context; (void)node;
    *out = (struct kstatfs){.f_type = NSFS_MAGIC, .f_bsize = 4096,
        .f_frsize = 4096, .f_namelen = VFS_NAME_MAX, .f_fsid.val = {NSFS_DEVICE, 0}};
    return 0;
}

static const struct vfs_backend_ops nsfs_backend = {
    .lookup = nsfs_lookup, .retain = nsfs_retain, .release = nsfs_release,
    .same_node = nsfs_same, .read = nsfs_read, .permissions = nsfs_permissions,
    .getattr = nsfs_getattr, .statfs = nsfs_statfs,
};

static int __init nsfs_init(void)
{
    struct storage_node root = { .type = RELIEFOS_FS_TYPE_DIR };
    struct mount *mount;
    int ret = vfs_mount_new(&nsfs_backend, NULL, NULL, &root, &mount);
    if (ret) return ret;
    nsfs_mnt = &mount->mnt;
    nsfs_sb.s_root = nsfs_mnt->mnt_root;
    nsfs_sb.s_user_ns = &init_user_ns;
    INIT_LIST_HEAD(&nsfs_sb.s_mounts);
    list_del_init(&mount->mnt_instance);
    list_add_tail(&mount->mnt_instance, &nsfs_sb.s_mounts);
    nsfs_mnt->mnt_sb = &nsfs_sb;
    nsfs_mnt->mnt_root->d_sb = &nsfs_sb;
    nsfs_mnt->mnt_flags |= MNT_INTERNAL;
    return 0;
}
fs_initcall(nsfs_init);

static int ns_path(struct path *path, struct ns_common *ns)
{
    if (!ns) return -ENOENT;
    if (IS_ERR(ns)) return PTR_ERR(ns);
    if (!nsfs_mnt) {
        ns->ops->put(ns);
        return -ENODEV;
    }
    return path_from_stashed(&ns->stashed, nsfs_mnt, ns, path);
}

int ns_get_path_cb(struct path *path, ns_get_path_helper_t get, void *data)
{
    return ns_path(path, get(data));
}

int ns_get_path(struct path *path, struct task_struct *task, const struct proc_ns_operations *ops)
{
    return ns_path(path, ops->get(task));
}

int ns_get_name(char *buf, size_t size, struct task_struct *task, const struct proc_ns_operations *ops)
{
    struct ns_common *ns = ops->get(task);
    if (!ns) return -ENOENT;
    const char *name = ops->real_ns_name ? ops->real_ns_name : ops->name;
    int len = snprintf(buf, size, "%s:[%u]", name, ns->inum);
    ops->put(ns);
    return len;
}

bool ns_match(const struct ns_common *ns, dev_t dev, ino_t ino)
{
    return ns && nsfs_sb.s_dev == dev && ino == ns->inum;
}

bool proc_ns_file(const struct file *file)
{
    return file && file->f_op == &ns_file_operations;
}

static int copy_mnt_info(struct ns_common *common, struct mnt_ns_info __user *out)
{
    struct mnt_namespace *ns = container_of(common, struct mnt_namespace, ns);
    struct mnt_ns_info info = {
        .size = sizeof(info), .nr_mounts = READ_ONCE(ns->nr_mounts), .mnt_ns_id = ns->seq,
    };
    if (info.nr_mounts) --info.nr_mounts;
    return copy_to_user(out, &info, sizeof(info)) ? -EFAULT : 0;
}

/* Take the reference returned by get_parent / owner / mount tree lookup.
 * Publish the fd only after all potentially faulting user copies complete. */
static int ns_install_fd(struct ns_common *ns, struct mnt_ns_info __user *info)
{
    struct path path;
    int ret = ns_path(&path, ns);
    if (ret) return ret;
    int fd = get_unused_fd_flags(O_CLOEXEC);
    if (fd < 0) {
        path_put(&path);
        return fd;
    }
    struct file *file = dentry_open(&path, O_RDONLY, current_cred());
    path_put(&path);
    if (IS_ERR(file)) {
        put_unused_fd(fd);
        return PTR_ERR(file);
    }
    if (info) {
        ret = copy_mnt_info(ns, info);
        if (ret) {
            fput(file);
            put_unused_fd(fd);
            return ret;
        }
    }
    fd_install(fd, file);
    return fd;
}

int open_namespace(struct ns_common *ns)
{
    return ns_install_fd(ns, NULL);
}

int open_related_ns(struct ns_common *ns, struct ns_common *(*get_ns)(struct ns_common *))
{
    return open_namespace(get_ns(ns));
}
EXPORT_SYMBOL_GPL(open_related_ns);

static long ns_pid_ioctl(struct ns_common *ns, unsigned int cmd, unsigned long arg)
{
    if (ns->ops->type != CLONE_NEWPID) return -EINVAL;
    struct pid_namespace *pid = container_of(ns, struct pid_namespace, ns);
    if (pid == &init_pid_ns) pid = NULL;
    struct pid_namespace *caller = sched_current_task()->pid_ns;
    bool into = cmd == NS_GET_PID_IN_PIDNS || cmd == NS_GET_TGID_IN_PIDNS;
    struct task_struct *task = pid_namespace_find_task(into ? caller : pid, (pid_t)arg, true);
    if (!task) return -ESRCH;
    struct pid_namespace *dest = into ? pid : caller;
    bool group = cmd == NS_GET_TGID_FROM_PIDNS || cmd == NS_GET_TGID_IN_PIDNS;
    pid_t nr = group ? pid_namespace_tgid_nr(task, dest) : pid_namespace_task_nr(task, dest);
    return nr ? nr : -ESRCH;
}

static long ns_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    struct ns_common *ns = get_proc_ns(file_inode(file));
    switch (cmd) {
    case NS_GET_NSTYPE:
        return ns->ops->type;
    case NS_GET_PARENT:
        if (!ns->ops->get_parent) return -EINVAL;
        return open_related_ns(ns, ns->ops->get_parent);
    case NS_GET_USERNS:
        return open_related_ns(ns, ns_get_owner);
    case NS_GET_OWNER_UID: {
        if (ns->ops->type != CLONE_NEWUSER) return -EINVAL;
        struct user_namespace *user = container_of(ns, struct user_namespace, ns);
        uid_t uid = from_kuid_munged(current_user_ns(), user->owner);
        return put_user(uid, (uid_t __user *)arg);
    }
    case NS_GET_MNTNS_ID:
        if (ns->ops->type != CLONE_NEWNS) return -EINVAL;
        return put_user(container_of(ns, struct mnt_namespace, ns)->seq, (u64 __user *)arg);
    case NS_GET_PID_FROM_PIDNS:
    case NS_GET_TGID_FROM_PIDNS:
    case NS_GET_PID_IN_PIDNS:
    case NS_GET_TGID_IN_PIDNS:
        return ns_pid_ioctl(ns, cmd, arg);
    }
    unsigned int nr = _IOC_NR(cmd);
    if (nr != _IOC_NR(NS_MNT_GET_INFO) && nr != _IOC_NR(NS_MNT_GET_PREV) &&
        nr != _IOC_NR(NS_MNT_GET_NEXT)) return -ENOTTY;
    if (ns->ops->type != CLONE_NEWNS || _IOC_SIZE(cmd) < MNT_NS_INFO_SIZE_VER0) return -EINVAL;
    struct mnt_ns_info __user *info = (struct mnt_ns_info __user *)arg;
    if (nr == _IOC_NR(NS_MNT_GET_INFO)) return info ? copy_mnt_info(ns, info) : -EINVAL;
    struct mnt_namespace *mnt = container_of(ns, struct mnt_namespace, ns);
    struct mnt_namespace *neighbor = __lookup_next_mnt_ns(mnt, nr == _IOC_NR(NS_MNT_GET_PREV));
    if (IS_ERR(neighbor)) return PTR_ERR(neighbor);
    return ns_install_fd(&neighbor->ns, info);
}
