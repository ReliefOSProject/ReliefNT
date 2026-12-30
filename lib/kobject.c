/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/kobject.h>
#include <linux/mutex.h>
#include <linux/kernfs.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/slab.h>
#include <linux/sprintf.h>
#include <linux/string.h>

void kobject_init(struct kobject *obj, const struct kobj_type *type)
{
    kref_init(&obj->kref);
    INIT_LIST_HEAD(&obj->entry);
    obj->ktype = type;
    obj->sd = NULL;
    obj->state_initialized = 1;
    obj->state_in_sysfs = 0;
    obj->state_add_uevent_sent = 0;
    obj->state_remove_uevent_sent = 0;
}
EXPORT_SYMBOL(kobject_init);

struct kobject *kobject_get(struct kobject *obj)
{
    if (obj)
        kref_get(&obj->kref);
    return obj;
}
EXPORT_SYMBOL(kobject_get);

struct kobject *kobject_get_unless_zero(struct kobject *obj)
{
    return obj && kref_get_unless_zero(&obj->kref) ? obj : NULL;
}
EXPORT_SYMBOL(kobject_get_unless_zero);

static void kobject_release(struct kref *ref)
{
    struct kobject *obj = container_of(ref, struct kobject, kref);
    const char *name = obj->name;
    if (obj->state_in_sysfs)
        kobject_del(obj);
    if (obj->ktype && obj->ktype->release)
        obj->ktype->release(obj);
    kfree(name);
}

void kobject_put(struct kobject *obj)
{
    if (obj)
        kref_put(&obj->kref, kobject_release);
}
EXPORT_SYMBOL(kobject_put);

int kobject_set_name_vargs(struct kobject *obj, const char *fmt, va_list args)
{
    if (!fmt)
        return obj->name ? 0 : -EINVAL;
    char *name = kvasprintf(GFP_KERNEL, fmt, args);
    if (!name)
        return -ENOMEM;
    for (char *p = name; *p; ++p)
        if (*p == '/')
            *p = '!';
    kfree(obj->name);
    obj->name = name;
    return 0;
}

int kobject_set_name(struct kobject *obj, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    int ret = kobject_set_name_vargs(obj, fmt, args);
    va_end(args);
    return ret;
}
EXPORT_SYMBOL(kobject_set_name);

static bool would_cycle(const struct kobject *obj, const struct kobject *parent)
{
    for (; parent; parent = parent->parent)
        if (obj == parent)
            return true;
    return false;
}

static int kobject_link(struct kobject *obj, struct kobject *parent)
{
    if (!obj->state_initialized || !obj->name || !obj->name[0])
        return -EINVAL;
    if (obj->state_in_sysfs)
        return -EEXIST;
    struct kset *set = obj->kset;
    if (!parent && set)
        parent = &set->kobj;
    if (would_cycle(obj, parent))
        return -EINVAL;
    obj->parent = kobject_get(parent);
    if (set) {
        struct kobject *sibling;
        unsigned long flags;
        spin_lock_irqsave(&set->list_lock, flags);
        list_for_each_entry(sibling, &set->list, entry) {
            if (parent == sibling->parent && !strcmp(sibling->name, obj->name)) {
                spin_unlock_irqrestore(&set->list_lock, flags);
                obj->parent = NULL;
                kobject_put(parent);
                return -EEXIST;
            }
        }
        kset_get(set);
        list_add_tail(&obj->entry, &set->list);
        spin_unlock_irqrestore(&set->list_lock, flags);
    }
    int rc = sysfs_create_dir_ns(obj, NULL);
    if (!rc && obj->ktype)
        rc = sysfs_create_groups(obj, obj->ktype->default_groups);
    if (rc) {
        sysfs_remove_dir(obj);
        if (set) {
            unsigned long flags;
            spin_lock_irqsave(&set->list_lock, flags);
            list_del_init(&obj->entry);
            spin_unlock_irqrestore(&set->list_lock, flags);
            kset_put(set);
        }
        obj->parent = NULL;
        kobject_put(parent);
        return rc;
    }
    obj->state_in_sysfs = 1;
    return 0;
}

int kobject_add(struct kobject *obj, struct kobject *parent, const char *fmt, ...)
{
    if (!obj || !obj->state_initialized || obj->state_in_sysfs)
        return -EINVAL;
    va_list args;
    va_start(args, fmt);
    int ret = kobject_set_name_vargs(obj, fmt, args);
    va_end(args);
    return ret ? ret : kobject_link(obj, parent);
}
EXPORT_SYMBOL(kobject_add);

int kobject_init_and_add(struct kobject *obj, const struct kobj_type *type,
                         struct kobject *parent, const char *fmt, ...)
{
    kobject_init(obj, type);
    va_list args;
    va_start(args, fmt);
    int ret = kobject_set_name_vargs(obj, fmt, args);
    va_end(args);
    return ret ? ret : kobject_link(obj, parent);
}
EXPORT_SYMBOL_GPL(kobject_init_and_add);

void kobject_del(struct kobject *obj)
{
    if (!obj || !obj->state_in_sysfs)
        return;
    if (obj->state_add_uevent_sent && !obj->state_remove_uevent_sent)
        kobject_uevent(obj, KOBJ_REMOVE);
    obj->state_in_sysfs = 0;
    sysfs_remove_dir(obj);
    if (obj->kset) {
        unsigned long flags;
        spin_lock_irqsave(&obj->kset->list_lock, flags);
        list_del_init(&obj->entry);
        spin_unlock_irqrestore(&obj->kset->list_lock, flags);
        kset_put(obj->kset);
    }
    struct kobject *parent = obj->parent;
    obj->parent = NULL;
    kobject_put(parent);
}
EXPORT_SYMBOL(kobject_del);

char *kobject_get_path(const struct kobject *obj, gfp_t flags)
{
    size_t bytes = 1;
    for (const struct kobject *p = obj; p; p = p->parent) {
        if (!p->name || __builtin_add_overflow(bytes, strlen(p->name) + 1, &bytes))
            return NULL;
    }
    char *path = kmalloc(bytes, flags);
    if (!path)
        return NULL;
    path[--bytes] = 0;
    for (const struct kobject *p = obj; p; p = p->parent) {
        size_t n = strlen(p->name);
        if (bytes <= n) {
            kfree(path);
            return NULL;
        }
        bytes -= n;
        memcpy(path + bytes, p->name, n);
        path[--bytes] = '/';
    }
    if (!bytes)
        return path;
    kfree(path);
    return NULL;
}
EXPORT_SYMBOL_GPL(kobject_get_path);

static DEFINE_MUTEX(kobject_move_lock);

static int update_path(struct kobject *obj, struct kobject *parent, char *name)
{
    char *env[] = { NULL, NULL };
    int rc = -EINVAL;
    mutex_lock(&kobject_move_lock);
    if (!obj->sd || would_cycle(obj, parent)) goto out;
    char *path = kobject_get_path(obj, GFP_KERNEL);
    rc = -ENOMEM;
    if (!path) goto out;
    env[0] = kasprintf(GFP_KERNEL, "DEVPATH_OLD=%s", path);
    kfree(path);
    if (!env[0]) goto out;

    rc = name ? sysfs_rename_dir_ns(obj, name, obj->sd->ns) :
                sysfs_move_dir_ns(obj, parent, obj->sd->ns);
    if (rc) goto out;
    struct kset *set = obj->kset;
    const char *old_name = obj->name;
    struct kobject *old_parent = obj->parent;
    unsigned long flags = 0;
    if (set) spin_lock_irqsave(&set->list_lock, flags);
    if (name) obj->name = name;
    obj->parent = kobject_get(parent);
    if (set) spin_unlock_irqrestore(&set->list_lock, flags);
    kobject_put(old_parent);
    if (name) kfree(old_name);
out:
    mutex_unlock(&kobject_move_lock);
    if (!rc) kobject_uevent_env(obj, KOBJ_MOVE, env);
    kfree(env[0]);
    return rc;
}

int kobject_rename(struct kobject *obj, const char *new_name)
{
    if (!obj || !obj->parent || !new_name || !*new_name || strchr(new_name, '/'))
        return -EINVAL;
    char *name = kasprintf(GFP_KERNEL, "%s", new_name);
    if (!name)
        return -ENOMEM;
    int ret = update_path(obj, obj->parent, name);
    if (ret)
        kfree(name);
    return ret;
}
EXPORT_SYMBOL_GPL(kobject_rename);

int kobject_move(struct kobject *obj, struct kobject *parent)
{
    if (!obj || !obj->state_in_sysfs)
        return -EINVAL;
    if (!parent && obj->kset)
        parent = &obj->kset->kobj;
    return update_path(obj, parent, NULL);
}
EXPORT_SYMBOL_GPL(kobject_move);

static void dynamic_release(struct kobject *obj)
{
    kfree(obj);
}
static ssize_t kobj_attr_show(struct kobject *obj, struct attribute *attr, char *buf)
{
    struct kobj_attribute *ka = container_of(attr, struct kobj_attribute, attr);
    return ka->show ? ka->show(obj, ka, buf) : -EIO;
}

static ssize_t kobj_attr_store(struct kobject *obj, struct attribute *attr, const char *buf, size_t count)
{
    struct kobj_attribute *ka = container_of(attr, struct kobj_attribute, attr);
    return ka->store ? ka->store(obj, ka, buf, count) : -EIO;
}

const struct sysfs_ops kobj_sysfs_ops = { .show = kobj_attr_show, .store = kobj_attr_store };
EXPORT_SYMBOL_GPL(kobj_sysfs_ops);

static const struct kobj_type dynamic_type = {
    .release = dynamic_release, .sysfs_ops = &kobj_sysfs_ops,
};

struct kobject *kobject_create_and_add(const char *name, struct kobject *parent)
{
    struct kobject *obj = kzalloc(sizeof(*obj), GFP_KERNEL);
    if (obj && kobject_init_and_add(obj, &dynamic_type, parent, "%s", name)) {
        kobject_put(obj);
        return NULL;
    }
    return obj;
}
EXPORT_SYMBOL_GPL(kobject_create_and_add);

void kset_init(struct kset *set)
{
    INIT_LIST_HEAD(&set->list);
    spin_lock_init(&set->list_lock);
    kobject_init(&set->kobj, set->kobj.ktype);
}

int kset_register(struct kset *set)
{
    if (!set)
        return -EINVAL;
    kset_init(set);
    return kobject_link(&set->kobj, set->kobj.parent);
}
EXPORT_SYMBOL(kset_register);

void kset_unregister(struct kset *set)
{
    if (set) {
        kobject_del(&set->kobj);
        kset_put(set);
    }
}
EXPORT_SYMBOL(kset_unregister);

struct kobject *kset_find_obj(struct kset *set, const char *name)
{
    struct kobject *obj, *found = NULL;
    unsigned long flags;
    spin_lock_irqsave(&set->list_lock, flags);
    list_for_each_entry(obj, &set->list, entry) {
        if (!strcmp(obj->name, name)) {
            found = kobject_get_unless_zero(obj);
            break;
        }
    }
    spin_unlock_irqrestore(&set->list_lock, flags);
    return found;
}
EXPORT_SYMBOL_GPL(kset_find_obj);

static void kset_release(struct kobject *obj)
{
    kfree(to_kset(obj));
}
static const struct kobj_type kset_type = { .release = kset_release };

struct kset *kset_create_and_add(const char *name, const struct kset_uevent_ops *ops,
                                  struct kobject *parent)
{
    struct kset *set = kzalloc(sizeof(*set), GFP_KERNEL);
    if (!set)
        return NULL;
    set->uevent_ops = ops;
    set->kobj.parent = parent;
    set->kobj.ktype = &kset_type;
    if (kobject_set_name(&set->kobj, "%s", name)) {
        kfree(set);
        return NULL;
    }
    if (kset_register(set)) {
        kset_put(set);
        return NULL;
    }
    return set;
}
EXPORT_SYMBOL_GPL(kset_create_and_add);
