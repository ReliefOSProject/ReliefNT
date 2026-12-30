/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <linux/err.h>
#include <linux/export.h>
#include <linux/mutex.h>
#include <linux/string.h>

struct kernfs_node *sysfs_root_kn;
static DEFINE_MUTEX(sysfs_root_mutex);

static int sysfs_init_root(void)
{
    int rc = 0;
    mutex_lock(&sysfs_root_mutex);
    if (!sysfs_root_kn) {
        struct kernfs_root *root = kernfs_create_root(NULL, KERNFS_ROOT_EXTRA_OPEN_PERM_CHECK, NULL);
        if (IS_ERR(root)) rc = PTR_ERR(root);
        else sysfs_root_kn = kernfs_root_to_node(root);
    }
    mutex_unlock(&sysfs_root_mutex);
    return rc;
}

struct kernfs_node *sysfs_find_node(const char *path)
{
    if (!path || strncmp(path, "/sys", 4) || (path[4] && path[4] != '/')) return NULL;
    return kernfs_walk_and_get(sysfs_root_kn, path + 4);
}

int sysfs_create_dir_ns(struct kobject *kobj, const void *ns)
{
    if (!sysfs_root_kn) {
        int rc = sysfs_init_root();
        if (rc) return rc;
    }
    struct kernfs_node *parent = kobj->parent ? kobj->parent->sd : sysfs_root_kn;
    if (!parent) return -ENOENT;
    kuid_t uid = GLOBAL_ROOT_UID;
    kgid_t gid = GLOBAL_ROOT_GID;
    if (kobj->ktype && kobj->ktype->get_ownership) kobj->ktype->get_ownership(kobj, &uid, &gid);
    struct kernfs_node *kn = kernfs_create_dir_ns(parent, kobject_name(kobj), 0755,
                                                 uid, gid, kobj, ns);
    if (IS_ERR(kn)) return PTR_ERR(kn);
    kernfs_get(kn);
    kobj->sd = kn;
    return 0;
}

void sysfs_remove_dir(struct kobject *kobj)
{
    if (!kobj || !kobj->sd) return;
    struct kernfs_node *kn = kobj->sd;
    kobj->sd = NULL;
    kernfs_remove(kn);
    kernfs_put(kn);
}

int sysfs_create_link(struct kobject *kobj, struct kobject *target, const char *name)
{
    if (!target || !target->sd) return -ENOENT;
    struct kernfs_node *kn = kernfs_create_link(kobj ? kobj->sd : sysfs_root_kn, name, target->sd);
    return IS_ERR(kn) ? PTR_ERR(kn) : 0;
}
EXPORT_SYMBOL_GPL(sysfs_create_link);

int sysfs_create_link_nowarn(struct kobject *kobj, struct kobject *target, const char *name)
{
    return sysfs_create_link(kobj, target, name);
}
EXPORT_SYMBOL_GPL(sysfs_create_link_nowarn);

void sysfs_remove_link(struct kobject *kobj, const char *name)
{
    kernfs_remove_by_name(kobj ? kobj->sd : sysfs_root_kn, name);
}
EXPORT_SYMBOL_GPL(sysfs_remove_link);

void sysfs_delete_link(struct kobject *obj, struct kobject *target, const char *name)
{
    if (!obj || !target) return;
    struct kernfs_node *kn = kernfs_find_and_get(obj->sd, name);
    if (kn && kernfs_type(kn) == KERNFS_LINK && kn->symlink.target_kn == target->sd)
        kernfs_remove(kn);
    kernfs_put(kn);
}

int sysfs_rename_dir_ns(struct kobject *kobj, const char *name, const void *ns)
{
    if (!kobj || !kobj->sd) return -ENOENT;
    return kernfs_rename_ns(kobj->sd, kobj->sd->parent, name, ns);
}

int sysfs_move_dir_ns(struct kobject *kobj, struct kobject *parent, const void *ns)
{
    if (!kobj || !kobj->sd) return -ENOENT;
    struct kernfs_node *dir = parent ? parent->sd : sysfs_root_kn;
    if (!dir) return -ENOENT;
    return kernfs_rename_ns(kobj->sd, dir, kobj->sd->name, ns);
}

int sysfs_rename_link_ns(struct kobject *kobj, struct kobject *target,
                         const char *old_name, const char *new_name, const void *ns)
{
    struct kernfs_node *parent = kobj ? kobj->sd : sysfs_root_kn;
    if (!target || !target->sd) return -ENOENT;
    struct kernfs_node *kn = kernfs_find_and_get_ns(parent, old_name, target->sd->ns);
    if (!kn) return -ENOENT;
    int rc = -EINVAL;
    if (kernfs_type(kn) == KERNFS_LINK && kn->symlink.target_kn == target->sd)
        rc = kernfs_rename_ns(kn, parent, new_name, ns);
    kernfs_put(kn);
    return rc;
}
EXPORT_SYMBOL_GPL(sysfs_rename_link_ns);
