/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_SYSFS_H
#define _LINUX_SYSFS_H
#include <linux/types.h>

struct file;
struct kobject;
struct kernfs_node;
struct vm_area_struct;

struct attribute {
    const char *name;
    umode_t mode;
};

struct sysfs_ops {
    ssize_t (*show)(struct kobject *, struct attribute *, char *);
    ssize_t (*store)(struct kobject *, struct attribute *, const char *, size_t);
};

struct bin_attribute {
    struct attribute attr;
    size_t size;
    void *private;
    ssize_t (*read)(struct file *, struct kobject *, struct bin_attribute *,
                    char *, loff_t, size_t);
    ssize_t (*write)(struct file *, struct kobject *, struct bin_attribute *,
                     char *, loff_t, size_t);
    loff_t (*llseek)(struct file *, struct kobject *, struct bin_attribute *, loff_t, int);
    int (*mmap)(struct file *, struct kobject *, struct bin_attribute *, struct vm_area_struct *);
};

struct attribute_group {
    const char *name;
    umode_t (*is_visible)(struct kobject *, struct attribute *, int);
    umode_t (*is_bin_visible)(struct kobject *, struct bin_attribute *, int);
    struct attribute **attrs;
    struct bin_attribute **bin_attrs;
};

#define __ATTR(_name, _mode, _show, _store) \
    { .attr = { .name = #_name, .mode = _mode }, .show = _show, .store = _store }
#define __ATTR_RO(_name) __ATTR(_name, 0444, _name##_show, NULL)
#define __ATTR_WO(_name) __ATTR(_name, 0200, NULL, _name##_store)
#define __ATTR_RW(_name) __ATTR(_name, 0644, _name##_show, _name##_store)
#define __ATTR_NULL { .attr = { .name = NULL } }
#define __BIN_ATTR(_name, _mode, _read, _write, _size) \
    { .attr = { .name = #_name, .mode = _mode }, .size = _size, .read = _read, .write = _write }
#define BIN_ATTR(_name, _mode, _read, _write, _size) \
    struct bin_attribute bin_attr_##_name = __BIN_ATTR(_name, _mode, _read, _write, _size)
#define BIN_ATTR_RO(_name, _size) BIN_ATTR(_name, 0444, _name##_read, NULL, _size)
#define __ATTRIBUTE_GROUPS(_name) \
    static const struct attribute_group *_name##_groups[] = { &_name##_group, NULL }
#define ATTRIBUTE_GROUPS(_name) \
    static const struct attribute_group _name##_group = { .attrs = _name##_attrs }; \
    __ATTRIBUTE_GROUPS(_name)

#define SYSFS_PREALLOC 010000
#define SYSFS_GROUP_INVISIBLE 020000
#define __ATTR_RO_MODE(_name, _mode) __ATTR(_name, _mode, _name##_show, NULL)
#define __ATTR_RW_MODE(_name, _mode) __ATTR(_name, _mode, _name##_show, _name##_store)
#define __ATTR_PREALLOC(_name, _mode, _show, _store) \
    __ATTR(_name, SYSFS_PREALLOC | (_mode), _show, _store)

int sysfs_create_dir_ns(struct kobject *kobj, const void *ns);
int sysfs_rename_dir_ns(struct kobject *kobj, const char *new_name, const void *ns);
int sysfs_move_dir_ns(struct kobject *kobj, struct kobject *parent, const void *ns);
int sysfs_rename_link_ns(struct kobject *kobj, struct kobject *target,
                         const char *old_name, const char *new_name, const void *ns);
static inline int sysfs_rename_link(struct kobject *kobj, struct kobject *target,
                                    const char *old_name, const char *new_name)
{
    return sysfs_rename_link_ns(kobj, target, old_name, new_name, NULL);
}
void sysfs_remove_dir(struct kobject *kobj);
struct kernfs_node *sysfs_break_active_protection(struct kobject *obj, const struct attribute *attr);
void sysfs_unbreak_active_protection(struct kernfs_node *kn);
bool sysfs_remove_file_self(struct kobject *obj, const struct attribute *attr);
int sysfs_create_file_ns(struct kobject *kobj, const struct attribute *attr, const void *ns);
void sysfs_remove_file_ns(struct kobject *kobj, const struct attribute *attr, const void *ns);
static inline int sysfs_create_file(struct kobject *kobj, const struct attribute *attr)
{
    return sysfs_create_file_ns(kobj, attr, NULL);
}
static inline void sysfs_remove_file(struct kobject *kobj, const struct attribute *attr)
{
    sysfs_remove_file_ns(kobj, attr, NULL);
}
int sysfs_create_files(struct kobject *kobj, const struct attribute * const *attrs);
void sysfs_remove_files(struct kobject *kobj, const struct attribute * const *attrs);
int sysfs_create_bin_file(struct kobject *kobj, const struct bin_attribute *attr);
void sysfs_remove_bin_file(struct kobject *kobj, const struct bin_attribute *attr);
int sysfs_create_group(struct kobject *kobj, const struct attribute_group *group);
int sysfs_create_groups(struct kobject *kobj, const struct attribute_group * const *groups);
int sysfs_update_group(struct kobject *kobj, const struct attribute_group *group);
int sysfs_update_groups(struct kobject *kobj, const struct attribute_group * const *groups);
void sysfs_remove_group(struct kobject *kobj, const struct attribute_group *group);
void sysfs_remove_groups(struct kobject *kobj, const struct attribute_group * const *groups);
int sysfs_add_file_to_group(struct kobject *kobj, const struct attribute *attr, const char *group);
void sysfs_remove_file_from_group(struct kobject *kobj, const struct attribute *attr, const char *group);
int sysfs_create_link(struct kobject *kobj, struct kobject *target, const char *name);
int sysfs_create_link_nowarn(struct kobject *kobj, struct kobject *target, const char *name);
void sysfs_delete_link(struct kobject *obj, struct kobject *target, const char *name);
void sysfs_remove_link(struct kobject *kobj, const char *name);
void sysfs_notify(struct kobject *kobj, const char *dir, const char *attr);

int sysfs_emit(char *buf, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
int sysfs_emit_at(char *buf, int at, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
#endif
