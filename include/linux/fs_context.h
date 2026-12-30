/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_FS_CONTEXT_H
#define _LINUX_FS_CONTEXT_H
#include <linux/fs.h>
#include <linux/mutex.h>
#include <linux/refcount.h>

enum fs_context_purpose {
    FS_CONTEXT_FOR_MOUNT, FS_CONTEXT_FOR_SUBMOUNT, FS_CONTEXT_FOR_RECONFIGURE,
};
enum fs_context_phase {
    FS_CONTEXT_CREATE_PARAMS, FS_CONTEXT_CREATING, FS_CONTEXT_AWAITING_MOUNT,
    FS_CONTEXT_AWAITING_RECONF, FS_CONTEXT_RECONF_PARAMS,
    FS_CONTEXT_RECONFIGURING, FS_CONTEXT_FAILED,
};
enum fs_value_type {
    fs_value_is_undefined, fs_value_is_flag, fs_value_is_string, fs_value_is_blob,
    fs_value_is_filename, fs_value_is_file,
};

struct fs_parameter {
    const char *key;
    enum fs_value_type type:8;
    union {
        char *string;
        void *blob;
        struct filename *name;
        struct file *file;
    };
    size_t size;
    int dirfd;
};

struct fc_log {
    refcount_t usage;
    u8 head, tail, need_free;
    struct module *owner;
    char *buffer[8];
};
void logfc(struct fc_log *log, const char *prefix, char level, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));
#define infof(fc, fmt, ...) logfc((fc)->log.log, NULL, 'i', fmt, ##__VA_ARGS__)
#define warnf(fc, fmt, ...) logfc((fc)->log.log, NULL, 'w', fmt, ##__VA_ARGS__)
#define errorf(fc, fmt, ...) logfc((fc)->log.log, NULL, 'e', fmt, ##__VA_ARGS__)
#define invalf(fc, fmt, ...) (errorf(fc, fmt, ##__VA_ARGS__), -EINVAL)
#define infofc(fc, fmt, ...) logfc((fc)->log.log, (fc)->log.prefix, 'i', fmt, ##__VA_ARGS__)
#define warnfc(fc, fmt, ...) logfc((fc)->log.log, (fc)->log.prefix, 'w', fmt, ##__VA_ARGS__)
#define errorfc(fc, fmt, ...) logfc((fc)->log.log, (fc)->log.prefix, 'e', fmt, ##__VA_ARGS__)
#define invalfc(fc, fmt, ...) (errorfc(fc, fmt, ##__VA_ARGS__), -EINVAL)

struct p_log {
    const char *prefix;
    struct fc_log *log;
};

struct fs_context {
    const struct fs_context_operations *ops;
    struct mutex uapi_mutex;
    struct file_system_type *fs_type;
    void *fs_private, *sget_key;
    struct dentry *root;
    struct user_namespace *user_ns;
    struct net *net_ns;
    const struct cred *cred;
    struct p_log log;
    const char *source;
    void *security, *s_fs_info;
    unsigned int sb_flags, sb_flags_mask, s_iflags;
    enum fs_context_purpose purpose:8;
    enum fs_context_phase phase:8;
    bool need_free:1, global:1, oldapi:1, exclusive:1;
};

struct fs_context_operations {
    void (*free)(struct fs_context *);
    int (*dup)(struct fs_context *, struct fs_context *);
    int (*parse_param)(struct fs_context *, struct fs_parameter *);
    int (*parse_monolithic)(struct fs_context *, void *);
    int (*get_tree)(struct fs_context *);
    int (*reconfigure)(struct fs_context *);
};

/** @brief Allocate a context pinning the filesystem, credentials and namespaces. */
struct fs_context *fs_context_for_mount(struct file_system_type *type, unsigned int sb_flags);
struct fs_context *fs_context_for_reconfigure(struct dentry *root, unsigned int flags,
                                               unsigned int mask);
void put_fs_context(struct fs_context *fc);
int vfs_get_tree(struct fs_context *fc);
int vfs_parse_fs_param(struct fs_context *fc, struct fs_parameter *param);
int vfs_parse_fs_string(struct fs_context *fc, const char *key, const char *value, size_t len);
int vfs_parse_monolithic(struct fs_context *fc, void *data);
int reconfigure_super(struct fs_context *fc);
#endif
