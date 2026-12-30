/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/cred.h>
#include <linux/dcache.h>
#include <linux/err.h>
#include <linux/export.h>
#include <linux/fs_context.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sprintf.h>
#include <linux/printk.h>
#include <linux/user_namespace.h>
#include <net/net_namespace.h>
#include "internal.h"
#include "mount.h"

/* The first instance owns the superblock. Bind and namespace copies pin it
 * and append to s_mounts, so the context can retain the root independently
 * of the lifetime of a particular attachment used by fspick(). */
struct path fs_context_root(struct fs_context *fc)
{
    struct super_block *sb = fc->root->d_sb;
    struct mount *owner = list_first_entry(&sb->s_mounts, struct mount, mnt_instance);
    return (struct path){ .mnt = &owner->mnt, .dentry = fc->root };
}

void put_fs_context(struct fs_context *fc)
{
    if (!fc) return;
    if (fc->root) {
        struct path root = fs_context_root(fc);
        fc->root = NULL;
        path_put(&root);
    }
    if (fc->need_free && fc->ops && fc->ops->free) fc->ops->free(fc);
    struct fc_log *log = fc->log.log;
    if (log && refcount_dec_and_test(&log->usage)) {
        for (unsigned int i = 0; i < 8; ++i)
            if (log->need_free & (1U << i)) kfree(log->buffer[i]);
        kfree(log);
    }
    put_net(fc->net_ns);
    put_user_ns(fc->user_ns);
    put_cred(fc->cred);
    put_filesystem(fc->fs_type);
    kfree(fc->source);
    kfree(fc);
}
EXPORT_SYMBOL(put_fs_context);

static struct fs_context *alloc_fs_context(struct file_system_type *type,
                                           struct dentry *root, unsigned int flags,
                                           unsigned int mask)
{
    if (!type || !type->init_fs_context) return ERR_PTR(-EOPNOTSUPP);
    struct fs_context *fc = kzalloc(sizeof(*fc), GFP_KERNEL_ACCOUNT);
    if (!fc) return ERR_PTR(-ENOMEM);
    fc->fs_type = get_filesystem(type);
    if (!fc->fs_type) {
        kfree(fc);
        return ERR_PTR(-ENODEV);
    }
    mutex_init(&fc->uapi_mutex);
    fc->purpose = root ? FS_CONTEXT_FOR_RECONFIGURE : FS_CONTEXT_FOR_MOUNT;
    fc->phase = root ? FS_CONTEXT_RECONF_PARAMS : FS_CONTEXT_CREATE_PARAMS;
    fc->sb_flags = flags;
    fc->sb_flags_mask = mask;
    fc->root = root;
    if (root) {
        struct path path = fs_context_root(fc);
        path_get(&path);
    }
    fc->log.prefix = type->name;
    fc->cred = get_current_cred();
    struct task_struct *task = sched_current_task();
    fc->net_ns = get_net(task->nsproxy->net_ns);
    struct user_namespace *owner = root ? root->d_sb->s_user_ns : fc->cred->user_ns;
    fc->user_ns = get_user_ns(owner == &init_user_ns ? NULL : owner);
    int rc = type->init_fs_context(fc);
    if (rc) {
        put_fs_context(fc);
        return ERR_PTR(rc);
    }
    fc->need_free = true;
    return fc;
}

struct fs_context *fs_context_for_mount(struct file_system_type *type, unsigned int flags)
{
    return alloc_fs_context(type, NULL, flags, 0);
}
EXPORT_SYMBOL(fs_context_for_mount);

struct fs_context *fs_context_for_reconfigure(struct dentry *root, unsigned int flags,
                                               unsigned int mask)
{
    if (!root || !root->d_sb) return ERR_PTR(-EINVAL);
    return alloc_fs_context(root->d_sb->s_type, root, flags, mask);
}
EXPORT_SYMBOL(fs_context_for_reconfigure);

int vfs_parse_fs_param(struct fs_context *fc, struct fs_parameter *param)
{
    if (!param || !param->key || !param->key[0]) return -EINVAL;
    if (!strcmp(param->key, "source")) {
        if (fc->source || param->type != fs_value_is_string) return -EINVAL;
        fc->source = param->string;
        param->string = NULL;
        return 0;
    }
    if (!strcmp(param->key, "ro") || !strcmp(param->key, "rw")) {
        if (param->type != fs_value_is_flag) return -EINVAL;
        fc->sb_flags_mask |= SB_RDONLY;
        if (param->key[1] == 'o') fc->sb_flags |= SB_RDONLY;
        else fc->sb_flags &= ~SB_RDONLY;
        return 0;
    }
    if (!fc->ops->parse_param) return -EINVAL;
    return fc->ops->parse_param(fc, param);
}
EXPORT_SYMBOL(vfs_parse_fs_param);

int vfs_parse_fs_string(struct fs_context *fc, const char *key, const char *value, size_t len)
{
    struct fs_parameter param = { .key = key, .type = fs_value_is_flag };
    if (value) {
        param.string = kmemdup_nul(value, len, GFP_KERNEL);
        if (!param.string) return -ENOMEM;
        param.type = fs_value_is_string;
        param.size = len;
    }
    int rc = vfs_parse_fs_param(fc, &param);
    kfree(param.string);
    return rc;
}
EXPORT_SYMBOL(vfs_parse_fs_string);

int vfs_parse_monolithic(struct fs_context *fc, void *data)
{
    if (fc->ops->parse_monolithic) return fc->ops->parse_monolithic(fc, data);
    char *options = data;
    while (options && *options) {
        char *key = options, *value = NULL;
        options = strchr(key, ',');
        if (options) *options++ = 0;
        if (!*key) continue;
        value = strchr(key, '=');
        if (value) *value++ = 0;
        int rc = vfs_parse_fs_string(fc, key, value, value ? strlen(value) : 0);
        if (rc) return rc;
    }
    return 0;
}
EXPORT_SYMBOL(vfs_parse_monolithic);



void logfc(struct fc_log *log, const char *prefix, char level, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    char *body = kvasprintf(GFP_KERNEL, fmt, args);
    va_end(args);
    if (!body) return;
    if (!log) {
        printk("%s%s%s\n", prefix ? prefix : "", prefix ? ": " : "", body);
        kfree(body);
        return;
    }
    char *line = kasprintf(GFP_KERNEL, "%c %s%s%s\n", level, prefix ? prefix : "",
                           prefix ? ": " : "", body);
    kfree(body);
    if (!line) return;
    unsigned int index = log->head & 7;
    if ((u8)(log->head - log->tail) == 8) ++log->tail;
    if (log->need_free & (1U << index)) kfree(log->buffer[index]);
    log->buffer[index] = line;
    log->need_free |= 1U << index;
    ++log->head;
}
EXPORT_SYMBOL(logfc);

/** @brief Retain the mounted root while retiring a completed request's options. */
void vfs_clean_context(struct fs_context *fc)
{
    if (fc->need_free && fc->ops && fc->ops->free) fc->ops->free(fc);
    fc->need_free = false;
    fc->fs_private = NULL;
    fc->s_fs_info = NULL;
    fc->sb_flags = fc->sb_flags_mask = 0;
    fc->exclusive = false;
    kfree(fc->source);
    fc->source = NULL;
    fc->purpose = FS_CONTEXT_FOR_RECONFIGURE;
    fc->phase = FS_CONTEXT_AWAITING_RECONF;
}

/** @brief Lazily allocate fresh filesystem state on the next fsconfig request. */
int finish_clean_context(struct fs_context *fc)
{
    if (fc->phase != FS_CONTEXT_AWAITING_RECONF) return 0;
    int err = fc->fs_type->init_fs_context(fc);
    fc->need_free = !err;
    fc->phase = err ? FS_CONTEXT_FAILED : FS_CONTEXT_RECONF_PARAMS;
    return err;
}
