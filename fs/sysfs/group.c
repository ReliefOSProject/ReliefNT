/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <linux/err.h>
#include <linux/export.h>

static umode_t attr_mode(struct kobject *kobj, const struct attribute_group *group, int i, bool bin)
{
    if (bin) {
        struct bin_attribute *attr = group->bin_attrs[i];
        return group->is_bin_visible ? group->is_bin_visible(kobj, attr, i) : attr->attr.mode;
    }
    struct attribute *attr = group->attrs[i];
    return group->is_visible ? group->is_visible(kobj, attr, i) : attr->mode;
}

static struct attribute *group_attr(const struct attribute_group *group, int i, bool bin)
{
    if (!bin) return group->attrs ? group->attrs[i] : NULL;
    return group->bin_attrs && group->bin_attrs[i] ? &group->bin_attrs[i]->attr : NULL;
}

static int create_group(struct kobject *obj, const struct attribute_group *group, bool update)
{
    if (!obj || !obj->sd || !group) return -EINVAL;
    struct kernfs_node *dir = obj->sd;
    bool created = false;
    if (group->name) {
        bool bin = !group_attr(group, 0, false);
        if (group_attr(group, 0, bin) && (attr_mode(obj, group, 0, bin) & SYSFS_GROUP_INVISIBLE)) {
            if (update) kernfs_remove_by_name(dir, group->name);
            return 0;
        }
        dir = update ? kernfs_find_and_get(obj->sd, group->name) : NULL;
        if (!dir) {
            dir = kernfs_create_dir_ns(obj->sd, group->name, 0755, obj->sd->uid,
                                       obj->sd->gid, obj, NULL);
            if (IS_ERR(dir)) return PTR_ERR(dir);
            kernfs_get(dir);
            created = true;
        } else if (kernfs_type(dir) != KERNFS_DIR) {
            kernfs_put(dir);
            return -ENOTDIR;
        }
    } else kernfs_get(dir);

    int added[2] = {0}, rc = 0;
    for (unsigned int bin = 0; bin < 2; bin++) {
        for (int i = 0; ; ++i) {
            struct attribute *attr = group_attr(group, i, bin);
            if (!attr) break;
            umode_t mode = attr_mode(obj, group, i, bin);
            if (update) kernfs_remove_by_name(dir, attr->name);
            if (!mode || (mode & SYSFS_GROUP_INVISIBLE)) continue;
            rc = sysfs_add_file_mode_ns(dir, attr, bin, mode, NULL);
            if (rc) goto rollback;
            added[bin] = i + 1;
        }
    }
    kernfs_put(dir);
    return 0;

rollback:
    if (created) kernfs_remove(dir);
    else for (unsigned int bin = 0; bin < 2; ++bin) {
        for (int i = 0; i < added[bin]; ++i) {
            struct attribute *attr = group_attr(group, i, bin);
            struct kernfs_node *kn = kernfs_find_and_get(dir, attr->name);
            if (kn && kn->priv == attr) kernfs_remove(kn);
            kernfs_put(kn);
        }
    }
    kernfs_put(dir);
    return rc;
}

int sysfs_create_group(struct kobject *kobj, const struct attribute_group *group)
{
    return create_group(kobj, group, false);
}
EXPORT_SYMBOL_GPL(sysfs_create_group);

int sysfs_update_group(struct kobject *kobj, const struct attribute_group *group)
{
    return create_group(kobj, group, true);
}
EXPORT_SYMBOL_GPL(sysfs_update_group);

void sysfs_remove_group(struct kobject *obj, const struct attribute_group *group)
{
    if (!obj || !obj->sd || !group) return;
    if (group->name) {
        kernfs_remove_by_name(obj->sd, group->name);
        return;
    }
    for (unsigned int bin = 0; bin < 2; ++bin) {
        struct attribute *attr;
        for (int i = 0; (attr = group_attr(group, i, bin)); i++)
            kernfs_remove_by_name(obj->sd, attr->name);
    }
}
EXPORT_SYMBOL_GPL(sysfs_remove_group);

static int create_groups(struct kobject *obj, const struct attribute_group * const *groups, bool update)
{
    for (int i = 0; groups && groups[i]; i++) {
        int rc = create_group(obj, groups[i], update);
        if (rc) {
            while (i) sysfs_remove_group(obj, groups[--i]);
            return rc;
        }
    }
    return 0;
}

int sysfs_create_groups(struct kobject *obj, const struct attribute_group * const *groups)
{
    return create_groups(obj, groups, false);
}
EXPORT_SYMBOL_GPL(sysfs_create_groups);

int sysfs_update_groups(struct kobject *obj, const struct attribute_group * const *groups)
{
    return create_groups(obj, groups, true);
}
EXPORT_SYMBOL_GPL(sysfs_update_groups);

void sysfs_remove_groups(struct kobject *obj, const struct attribute_group * const *groups)
{
    for (unsigned int i = 0; groups && groups[i]; i++) sysfs_remove_group(obj, groups[i]);
}
EXPORT_SYMBOL_GPL(sysfs_remove_groups);
