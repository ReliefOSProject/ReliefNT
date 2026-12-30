/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_KOBJECT_H
#define _LINUX_KOBJECT_H
#include <linux/atomic.h>
#include <linux/kref.h>
#include <linux/list.h>
#include <linux/spinlock.h>
#include <linux/stdarg.h>
#include <linux/uidgid.h>
#include <linux/sysfs.h>

#define UEVENT_NUM_ENVP 64
#define UEVENT_BUFFER_SIZE 2048

extern atomic64_t uevent_seqnum;

enum kobject_action {
    KOBJ_ADD, KOBJ_REMOVE, KOBJ_CHANGE, KOBJ_MOVE, KOBJ_ONLINE, KOBJ_OFFLINE,
    KOBJ_BIND, KOBJ_UNBIND, KOBJ_MAX,
};

struct kobject {
    const char *name;
    struct list_head entry;
    struct kobject *parent;
    struct kset *kset;
    const struct kobj_type *ktype;
    struct kernfs_node *sd;
    struct kref kref;
    unsigned int state_initialized : 1;
    unsigned int state_in_sysfs : 1;
    unsigned int state_add_uevent_sent : 1;
    unsigned int state_remove_uevent_sent : 1;
    unsigned int uevent_suppress : 1;
};

struct kobj_type {
    void (*release)(struct kobject *kobj);
    const struct sysfs_ops *sysfs_ops;
    const struct attribute_group **default_groups;
    const struct kobj_ns_type_operations *(*child_ns_type)(const struct kobject *);
    const void *(*namespace)(const struct kobject *);
    void (*get_ownership)(const struct kobject *, kuid_t *, kgid_t *);
};

struct kobj_attribute {
    struct attribute attr;
    ssize_t (*show)(struct kobject *, struct kobj_attribute *, char *);
    ssize_t (*store)(struct kobject *, struct kobj_attribute *, const char *, size_t);
};
extern const struct sysfs_ops kobj_sysfs_ops;

struct kobj_uevent_env {
    char *argv[3], *envp[UEVENT_NUM_ENVP];
    int envp_idx;
    char buf[UEVENT_BUFFER_SIZE];
    int buflen;
};
struct kset_uevent_ops {
    int (*filter)(const struct kobject *);
    const char *(*name)(const struct kobject *);
    int (*uevent)(const struct kobject *, struct kobj_uevent_env *);
};

struct kset {
    struct list_head list;
    spinlock_t list_lock;
    struct kobject kobj;
    const struct kset_uevent_ops *uevent_ops;
};

static inline const char *kobject_name(const struct kobject *kobj) { return kobj->name; }
static inline const struct kobj_type *get_ktype(const struct kobject *kobj) { return kobj->ktype; }
void kobject_init(struct kobject *kobj, const struct kobj_type *type);
int kobject_set_name_vargs(struct kobject *kobj, const char *fmt, va_list args);
int kobject_set_name(struct kobject *kobj, const char *fmt, ...) __attribute__((format(printf,2,3)));
/** @brief Attach an initialized object to its parent and optional set.
 * The caller keeps its initial reference, including when registration fails. */
int kobject_add(struct kobject *kobj, struct kobject *parent, const char *fmt, ...)
    __attribute__((format(printf,3,4)));
int kobject_init_and_add(struct kobject *kobj, const struct kobj_type *type,
                         struct kobject *parent, const char *fmt, ...) __attribute__((format(printf,4,5)));
void kobject_del(struct kobject *kobj);
struct kobject *kobject_get(struct kobject *kobj);
struct kobject *kobject_get_unless_zero(struct kobject *kobj);
void kobject_put(struct kobject *kobj);
extern struct kobject *kernel_kobj;
extern struct kobject *firmware_kobj;
struct kobject *kobject_create_and_add(const char *name, struct kobject *parent);
int kobject_rename(struct kobject *kobj, const char *new_name);
int kobject_move(struct kobject *kobj, struct kobject *new_parent);
char *kobject_get_path(const struct kobject *kobj, gfp_t flags);
/** @brief Emit an event from the nearest ancestor kset with extra KEY=value entries. */
int kobject_synth_uevent(struct kobject *kobj, const char *buf, size_t count);
int kobject_uevent_env(struct kobject *kobj, enum kobject_action action, char *envp[]);
int kobject_uevent(struct kobject *kobj, enum kobject_action action);
int add_uevent_var(struct kobj_uevent_env *env, const char *fmt, ...) __attribute__((format(printf,2,3)));

static inline struct kset *to_kset(struct kobject *obj) { return container_of(obj, struct kset, kobj); }
static inline struct kset *kset_get(struct kset *set)
{
    return set ? to_kset(kobject_get(&set->kobj)) : NULL;
}
static inline void kset_put(struct kset *set)
{
    if (set)
        kobject_put(&set->kobj);
}
void kset_init(struct kset *set);
int kset_register(struct kset *set);
void kset_unregister(struct kset *set);
struct kset *kset_create_and_add(const char *name, const struct kset_uevent_ops *ops,
                                  struct kobject *parent);
/** @brief Find and pin a live member. Balance success with kobject_put(). */
struct kobject *kset_find_obj(struct kset *set, const char *name);
#endif
