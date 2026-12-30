/* SPDX-License-Identifier: Apache-2.0 */
#include "dm.h"
#include <linux/export.h>

static LIST_HEAD(targets);
static DEFINE_MUTEX(targets_lock);

static struct target_type *find_type(const char *name)
{
    struct target_type *type;
    list_for_each_entry(type, &targets, list)
        if (!strcmp(name, type->name))
            return type;
    return NULL;
}

int dm_register_target(struct target_type *type)
{
    if (!type || !type->name || !*type->name || !type->map)
        return -EINVAL;
    mutex_lock(&targets_lock);
    int rc = find_type(type->name) ? -EEXIST : 0;
    if (!rc)
        list_add(&type->list, &targets);
    mutex_unlock(&targets_lock);
    return rc;
}
EXPORT_SYMBOL(dm_register_target);

void dm_unregister_target(struct target_type *type)
{
    mutex_lock(&targets_lock);
    if (find_type(type->name) == type)
        list_del_init(&type->list);
    mutex_unlock(&targets_lock);
}
EXPORT_SYMBOL(dm_unregister_target);

struct target_type *dm_get_target_type(const char *name)
{
    mutex_lock(&targets_lock);
    struct target_type *type = find_type(name);
    if (type && !try_module_get(type->module))
        type = NULL;
    mutex_unlock(&targets_lock);
    return type;
}

void dm_put_target_type(struct target_type *type)
{
    module_put(type->module);
}

int dm_target_iterate(void (*fn)(struct target_type *, void *), void *data)
{
    struct target_type *type;
    mutex_lock(&targets_lock);
    list_for_each_entry(type, &targets, list)
        fn(type, data);
    mutex_unlock(&targets_lock);
    return 0;
}

static int error_map(struct dm_target *ti, struct bio *bio)
{
    (void)ti;
    (void)bio;
    return DM_MAPIO_KILL;
}

static struct target_type error_target = {
    .name = "error",
    .version = {1, 7, 0},
    .features = DM_TARGET_WILDCARD,
    .map = error_map,
};

int dm_target_init(void)
{
    int ret = dm_register_target(&error_target);
    if (!ret)
        ret = dm_register_target(&linear_target);
    if (!ret)
        ret = dm_register_target(&zero_target);
    return ret;
}
