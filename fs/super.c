/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/anon_inodes.h>
#include <linux/cred.h>
#include <linux/err.h>
#include <linux/export.h>
#include <linux/file.h>
#include <linux/fs_context.h>
#include <linux/init.h>
#include <reliefnt/pstore.h>
#include <linux/pid_namespace.h>
#include <linux/proc_ns.h>
#include <linux/mm_types.h>
#include <linux/slab.h>
#include <linux/sprintf.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/user_namespace.h>
#include <net/net_namespace.h>
#include <reliefnt/cgroup.h>
#include <reliefnt/devfs.h>
#include <reliefnt/devpts.h>
#include <reliefnt/fat_options.h>
#include <reliefnt/fuse.h>
#include <reliefnt/inventory.h>
#include <reliefnt/procfs.h>
#include <reliefnt/tmpfs.h>
#include "../kernel/syscall/internal.h"
#include "vfs/mount_internal.h"
#include "operations.h"
#include "internal.h"

/* Per-instance options and references needed by the in-tree filesystem
 * constructors. The file itself owns exactly one struct fs_context. */
struct mount_options {
    struct pid_namespace *pid_ns;
    struct cgroup_namespace *cgroup_ns;
    unsigned int umask;
    char *subtype;
    char data[VFS_PATH_MAX];
};

static struct file_system_type tmpfs_fs_type, proc_fs_type, sysfs_fs_type, cgroup2_fs_type;
static struct file_system_type devpts_fs_type, devtmpfs_fs_type;
static const struct fs_context_operations storage_context_ops;
#ifdef CONFIG_FUSE_FS
static struct file_system_type fuse_fs_type, fuseblk_fs_type;
#endif

static void free_mount_options(struct fs_context *fc)
{
    struct mount_options *opts = fc->fs_private;
    put_pid_ns(opts->pid_ns);
    put_cgroup_ns(opts->cgroup_ns);
    kfree(opts->subtype);
    kfree(opts);
}

static int init_mount_options(struct fs_context *fc, const struct fs_context_operations *ops)
{
    struct mount_options *opts = kzalloc(sizeof(*opts), GFP_KERNEL_ACCOUNT);
    if (!opts) return -ENOMEM;
    struct task_struct *task = sched_current_task();
    struct user_namespace *owner = NULL;
    opts->umask = *sched_task_umask(task);
    if (fc->fs_type == &proc_fs_type) {
        opts->pid_ns = get_pid_ns(task->pid_ns);
        if (opts->pid_ns) owner = opts->pid_ns->user_ns;
    } else if (fc->fs_type == &sysfs_fs_type) {
        if (fc->net_ns) owner = fc->net_ns->user_ns;
    } else if (fc->fs_type == &cgroup2_fs_type) {
        opts->cgroup_ns = task->nsproxy->cgroup_ns;
        get_cgroup_ns(opts->cgroup_ns);
        owner = cgroup_namespace_owner(opts->cgroup_ns);
    } else if (fc->fs_type->fs_flags & FS_USERNS_MOUNT) {
        owner = fc->cred->user_ns;
    }
    if (!fc->root && fc->user_ns != owner) {
        put_user_ns(fc->user_ns);
        fc->user_ns = get_user_ns(owner);
    }
    fc->ops = ops;
    fc->fs_private = opts;
    return 0;
}

static int parse_mount_param(struct fs_context *fc, struct fs_parameter *param)
{
    struct mount_options *opts = fc->fs_private;
    const char *key = param->key;
    if ((fc->fs_type->fs_flags & FS_HAS_SUBTYPE) && !strcmp(key, "subtype")) {
        if (opts->subtype || param->type != fs_value_is_string || !param->size ||
            param->size + strlen(fc->fs_type->name) + 1 > VFS_NAME_MAX) return -EINVAL;
        opts->subtype = param->string;
        param->string = NULL;
        return 0;
    }
    if (strchr(key, ',') || strchr(key, '=')) return -EINVAL;
    if (param->type != fs_value_is_flag && param->type != fs_value_is_string) return -EINVAL;
    const char *value = param->type == fs_value_is_string ? param->string : NULL;
    if (value && strchr(value, ',')) return -EINVAL;
    size_t n = strlen(key), size = n + 1 + (value ? strlen(value) + 1 : 0);
    if (size > VFS_PATH_MAX) return -EINVAL;
    char *option = kmalloc(size, GFP_KERNEL);
    if (!option) return -ENOMEM;
    memcpy(option, key, n + 1);
    if (value) {
        option[n] = '=';
        memcpy(option + n + 1, value, size - n - 1);
    }
    char *mapped = NULL;
    const char *type = fc->fs_type->name;
    int rc = syscall_mount_options(sched_current_task(), fc->user_ns, type, option, &mapped);
    const char *text = mapped ? mapped : option;
    if (!rc) {
        if (fc->fs_type == &proc_fs_type) rc = proc_validate_mount_options(text);
        else if (fc->fs_type == &tmpfs_fs_type) rc = tmpfs_validate_options(text);
        else if (fc->fs_type == &cgroup2_fs_type) rc = cgroup2_validate_options(text);
        else if (!strcmp(type, "vfat") || !strcmp(type, "exfat")) {
            struct fat_mount_options fat = {0};
            rc = fat_options_parse(text, &fat);
        } else if (fc->fs_type == &devpts_fs_type || fc->fs_type == &devtmpfs_fs_type) {
            /* The superblock constructor validates combined mode and ownership options. */
#ifdef CONFIG_FUSE_FS
        } else if (fc->fs_type == &fuse_fs_type || fc->fs_type == &fuseblk_fs_type) {
            rc = fuse_validate_mount_option(text, fc->fs_type == &fuseblk_fs_type);
#endif
        } else if (strcmp(type, "ext3") || strcmp(text, "data=ordered")) rc = -EINVAL;
    }
    if (!rc) {
        size_t len = strlen(opts->data), extra = strlen(text) + 1;
        if (len + !!len + extra > sizeof(opts->data)) rc = -EINVAL;
        else {
            if (len) opts->data[len++] = ',';
            memcpy(opts->data + len, text, extra);
        }
    }
    kernel_free(mapped);
    kfree(option);
    return rc;
}

static int parse_mount_options(struct fs_context *fc, void *data)
{
    struct mount_options *opts = fc->fs_private;
    char *mapped = NULL;
    int rc = syscall_mount_options(sched_current_task(), fc->user_ns, fc->fs_type->name, data, &mapped);
    if (!rc && data && strscpy(opts->data, mapped ? mapped : data, sizeof(opts->data)) < 0)
        rc = -EINVAL;
    kernel_free(mapped);
    return rc;
}

static int finish_tree(struct fs_context *fc, struct mount *mount, int rc)
{
    struct path root = {0};
    if (!rc && fc->source && *fc->source) rc = vfs_mount_set_source(mount, fc->source);
    if (!rc) rc = vfs_mount_set_user_namespace(mount, fc->user_ns);
    if (!rc) {
        mount->mnt.mnt_sb->s_type = fc->fs_type;
        rc = vfs_mount_detached_root(mount, &root);
    }
    if (!rc && fc->fs_type == &sysfs_fs_type && (fc->sb_flags & SB_RDONLY))
        rc = vfs_reconfigure_super(mount, MS_RDONLY, "");
    if (!rc) fc->root = root.dentry;
    else vfs_path_put(&root);
    vfs_mount_put(mount);
    return rc;
}

#ifdef CONFIG_FUSE_FS
static int fuse_create_tree(struct fs_context *fc, const struct storage_node *node, struct mount **out)
{
    struct mount_options *opts = fc->fs_private;
    const char *type = fc->fs_type->name;
    char full[VFS_NAME_MAX + 1];
    if (opts->subtype) {
        snprintf(full, sizeof(full), "%s.%s", type, opts->subtype);
        type = full;
    }
    return fuse_mount(sched_current_task(), fc->source, type, opts->data, fc->sb_flags, node, out);
}

static int fuse_get_tree(struct fs_context *fc)
{
    struct mount *mount = NULL;
    int rc = fuse_create_tree(fc, NULL, &mount);
    return finish_tree(fc, mount, rc);
}
#endif

static int storage_get_tree(struct fs_context *fc)
{
    if (!fc->source || !*fc->source) return -EINVAL;
    struct task_struct *task = sched_current_task();
    struct mount_options *opts = fc->fs_private;
    struct vfs_lookup_result found = {0};
    struct mount *mount = NULL;
    int rc = resolve_kernel_object_at_flags(task_lookup_namespace(task), task, LINUX_AT_FDCWD,
                                            fc->source, false, false, VFS_LOOKUP_FOLLOW, &found);
    if (!rc) {
        struct storage_node device;
        const struct storage_node *node = vfs_path_node(&found.path);
        if (node->flags & STORAGE_NODE_FLAG_RDEV) {
            struct kstat st;
            rc = vfs_path_stat(&found.path, &st);
            if (!rc && !S_ISBLK(st.mode)) rc = -ENOTBLK;
            if (!rc) rc = devfs_lookup_rdev(S_IFBLK, new_encode_dev(st.rdev), &device);
            if (!rc) node = &device;
        }
        const char *options = opts->data;
        if (!strcmp(fc->fs_type->name, "ext3") && !strcmp(options, "data=ordered")) options = "";
#ifdef CONFIG_FUSE_FS
        if (!rc && fc->fs_type == &fuseblk_fs_type)
            rc = fuse_create_tree(fc, node, &mount);
        else
#endif
        if (!rc) {
            struct fs_mount_request request = {
                .source_node = node, .options = options,
                .flags = fc->sb_flags, .uid = __kuid_val(fc->cred->fsuid),
                .gid = __kgid_val(fc->cred->fsgid), .umask = opts->umask,
            };
            rc = storage_block_get_tree(fc->fs_type->name, &request, &mount);
        }
    }
    vfs_path_put(&found.path);
    return finish_tree(fc, mount, rc);
}

static int tmpfs_get_tree(struct fs_context *fc)
{
    struct mount_options *opts = fc->fs_private;
    struct mount *mount = NULL;
    int rc = storage_new_tmpfs_mount(fc->source ? fc->source : "none", fc->sb_flags, opts->data,
                                     __kuid_val(fc->cred->fsuid), __kgid_val(fc->cred->fsgid), &mount);
    return finish_tree(fc, mount, rc);
}

static int proc_get_tree(struct fs_context *fc)
{
    struct mount_options *opts = fc->fs_private;
    if (fc->sb_flags & (VFS_SUPER_POLICY_MASK & ~SB_RDONLY)) return -EOPNOTSUPP;
    struct mount *mount = NULL;
    int rc = proc_create_vfs_mount_in_namespace(opts->pid_ns, opts->data, &mount);
    return finish_tree(fc, mount, rc);
}

#ifdef CONFIG_PSTORE
static int pstore_get_tree(struct fs_context *fc)
{
    struct mount_options *opts = fc->fs_private;
    struct mount *mount = NULL;
    int rc = pstore_create_mount(fc->source, fc->sb_flags, opts->data, &mount);
    return finish_tree(fc, mount, rc);
}
#endif

static int sysfs_get_tree(struct fs_context *fc)
{
    struct mount_options *opts = fc->fs_private;
    if (*opts->data || (fc->sb_flags & (VFS_SUPER_POLICY_MASK & ~SB_RDONLY))) return -EOPNOTSUPP;
    struct mount *mount = NULL;
    int rc = sysfs_create_vfs_mount_in_net(fc->net_ns, &mount);
    return finish_tree(fc, mount, rc);
}

static int cgroup2_get_tree(struct fs_context *fc)
{
    struct mount_options *opts = fc->fs_private;
    struct mount *mount = NULL;
    int rc = cgroup2_create_vfs_mount_in_namespace(opts->cgroup_ns, fc->source,
                                                   fc->sb_flags, opts->data, &mount);
    return finish_tree(fc, mount, rc);
}

static int devpts_get_tree(struct fs_context *fc)
{
    struct mount_options *opts = fc->fs_private;
    struct mount *mount = NULL;
    int rc = devpts_create_vfs_mount(fc->source, fc->sb_flags, opts->data,
                                      __kuid_val(fc->cred->fsuid), __kgid_val(fc->cred->fsgid), &mount);
    return finish_tree(fc, mount, rc);
}

static int devtmpfs_get_tree(struct fs_context *fc)
{
    struct mount_options *opts = fc->fs_private;
    struct mount *mount = NULL;
    int rc = devtmpfs_create_vfs_mount(fc->source, fc->sb_flags, opts->data, &mount);
    return finish_tree(fc, mount, rc);
}

static int remount_tree(struct fs_context *fc)
{
    struct mount_options *opts = fc->fs_private;
    struct path root = fs_context_root(fc);
    u64 flags = root.mnt->mnt_sb->s_flags;
    flags = (flags & ~fc->sb_flags_mask) | (fc->sb_flags & fc->sb_flags_mask);
    return vfs_reconfigure_super(real_mount(root.mnt), flags, opts->data);
}

#define MOUNT_CONTEXT_OPS(prefix) \
    { .free = free_mount_options, .parse_param = parse_mount_param, \
      .parse_monolithic = parse_mount_options, .get_tree = prefix, .reconfigure = remount_tree }

static const struct fs_context_operations storage_context_ops = MOUNT_CONTEXT_OPS(storage_get_tree);
int storage_init_fs_context(struct fs_context *fc)
{
    return init_mount_options(fc, &storage_context_ops);
}
EXPORT_SYMBOL(storage_init_fs_context);

#define DEFINE_MOUNT_TYPE(prefix, flags) \
    static int prefix##_init_fs_context(struct fs_context *fc) \
    { \
        static const struct fs_context_operations ops = MOUNT_CONTEXT_OPS(prefix##_get_tree); \
        return init_mount_options(fc, &ops); \
    } \
    static struct file_system_type prefix##_fs_type = { \
        .name = #prefix, .fs_flags = flags, .init_fs_context = prefix##_init_fs_context, \
    }

DEFINE_MOUNT_TYPE(tmpfs, FS_USERNS_MOUNT | FS_ALLOW_IDMAP);
DEFINE_MOUNT_TYPE(proc, FS_USERNS_MOUNT);
DEFINE_MOUNT_TYPE(sysfs, FS_USERNS_MOUNT);
DEFINE_MOUNT_TYPE(cgroup2, FS_USERNS_MOUNT);
DEFINE_MOUNT_TYPE(devpts, FS_USERNS_MOUNT);
DEFINE_MOUNT_TYPE(devtmpfs, 0);
#ifdef CONFIG_PSTORE
DEFINE_MOUNT_TYPE(pstore, 0);
#endif
#ifdef CONFIG_FUSE_FS
DEFINE_MOUNT_TYPE(fuse, FS_HAS_SUBTYPE | FS_USERNS_MOUNT | FS_ALLOW_IDMAP);
static int fuseblk_init_fs_context(struct fs_context *fc)
{
    return init_mount_options(fc, &storage_context_ops);
}
static struct file_system_type fuseblk_fs_type = {
    .name = "fuseblk", .fs_flags = FS_HAS_SUBTYPE | FS_REQUIRES_DEV | FS_ALLOW_IDMAP,
    .init_fs_context = fuseblk_init_fs_context,
};
#endif

static int __init register_builtin_filesystems(void)
{
    struct file_system_type *types[] = {
        &tmpfs_fs_type, &proc_fs_type, &sysfs_fs_type,
        &cgroup2_fs_type, &devpts_fs_type, &devtmpfs_fs_type,
#ifdef CONFIG_PSTORE
        &pstore_fs_type,
#endif
#ifdef CONFIG_FUSE_FS
        &fuse_fs_type, &fuseblk_fs_type,
#endif
    };
    for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); ++i) {
        int err = register_filesystem(types[i]);
        if (err) {
            while (i) unregister_filesystem(types[--i]);
            return err;
        }
    }
    return 0;
}
fs_initcall(register_builtin_filesystems);

/* Legacy mount(2) and fsopen(2) share the same constructor. */
int fs_context_mount(const char *name, const char *source, const char *options,
                     unsigned int flags, struct mount **out)
{
    *out = NULL;
    struct file_system_type *type = get_fs_type(name);
    if (!type) return -ENODEV;
    struct fs_context *fc = fs_context_for_mount(type, flags);
    put_filesystem(type);
    if (IS_ERR(fc)) return PTR_ERR(fc);
    int err = task_ns_capable(sched_current_task(), fc->user_ns, CAP_SYS_ADMIN) ? 0 : -EPERM;
    const char *dot = strchr(name, '.');
    if (!err && dot) err = vfs_parse_fs_string(fc, "subtype", dot + 1, strlen(dot + 1));
    if (!err && source && *source) err = vfs_parse_fs_string(fc, "source", source, strlen(source));
    if (!err) err = vfs_parse_monolithic(fc, (void *)options);
    if (!err) err = vfs_get_tree(fc);
    if (!err) {
        struct mount *mount = real_mount(mntget(fs_context_root(fc).mnt));
        mount->exposed_detached = false;
        *out = mount;
    }
    put_fs_context(fc);
    return err;
}

int vfs_get_tree(struct fs_context *fc)
{
    if (fc->root) return -EBUSY;
    if (!fc->ops || !fc->ops->get_tree) return -EOPNOTSUPP;
    int rc = fc->ops->get_tree(fc);
    return !rc && !fc->root ? -EIO : rc;
}
EXPORT_SYMBOL(vfs_get_tree);

int reconfigure_super(struct fs_context *fc)
{
    if (!fc->root) return -EINVAL;
    return fc->ops->reconfigure ? fc->ops->reconfigure(fc) : -EOPNOTSUPP;
}
EXPORT_SYMBOL(reconfigure_super);
