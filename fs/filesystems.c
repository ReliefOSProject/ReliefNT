/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/fs.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/rwlock.h>
#include <linux/seq_file.h>
#include <linux/string.h>
#include <reliefnt/module.h>
#include "internal.h"

static struct file_system_type *file_systems;
static DEFINE_RWLOCK(file_systems_lock);
static DEFINE_MUTEX(register_mutex);

/* Find the name or the link at the tail. The caller holds file_systems_lock. */
static struct file_system_type **find_filesystem(const char *name, size_t len)
{
    struct file_system_type **link = &file_systems;
    while (*link) {
        const char *registered = (*link)->name;
        if (!strncmp(registered, name, len) && !registered[len]) break;
        link = &(*link)->next;
    }
    return link;
}

/* Roll back any name left by a failed module init. An explicit module_exit
 * may already have removed it, so never dereference an unlinked descriptor. */
static void release_filesystem(void *data)
{
    unregister_filesystem(data);
}

/** @brief Publish a persistent filesystem descriptor in registration order. */
int register_filesystem(struct file_system_type *type)
{
    if (!type || !type->name || !*type->name || strchr(type->name, '.') || strchr(type->name, '/') ||
        (!type->init_fs_context && !type->mount)) return -EINVAL;
    size_t len = strlen(type->name);
    mutex_lock(&register_mutex);
    read_lock(&file_systems_lock);
    bool exists = type->next || *find_filesystem(type->name, len);
    read_unlock(&file_systems_lock);
    int err = exists ? -EBUSY : 0;
    if (!err && type->owner)
        err = module_add_resource(type->owner, NULL, release_filesystem, type);
    if (!err) {
        write_lock(&file_systems_lock);
        *find_filesystem(type->name, len) = type;
        write_unlock(&file_systems_lock);
    }
    mutex_unlock(&register_mutex);
    return err;
}
EXPORT_SYMBOL(register_filesystem);

/** @brief Remove a filesystem without invalidating users holding its module. */
int unregister_filesystem(struct file_system_type *type)
{
    int err = -EINVAL;
    write_lock(&file_systems_lock);
    for (struct file_system_type **link = &file_systems; *link; link = &(*link)->next) {
        if (*link != type) continue;
        *link = type->next;
        type->next = NULL;
        err = 0;
        break;
    }
    write_unlock(&file_systems_lock);
    return err;
}
EXPORT_SYMBOL(unregister_filesystem);

/** @brief Acquire a provider reference for the lifetime of a filesystem user. */
struct file_system_type *get_filesystem(struct file_system_type *type)
{
    return type && try_module_get(type->owner) ? type : NULL;
}
EXPORT_SYMBOL(get_filesystem);

void put_filesystem(struct file_system_type *type)
{
    if (type) module_put(type->owner);
}
EXPORT_SYMBOL(put_filesystem);

/** @brief Resolve the registered name and permit subtypes only when advertised. */
struct file_system_type *get_fs_type(const char *name)
{
    if (!name || !*name) return NULL;
    const char *dot = strchr(name, '.');
    size_t len = dot ? (size_t)(dot - name) : strlen(name);
    read_lock(&file_systems_lock);
    struct file_system_type *type = *find_filesystem(name, len);
    if (type && dot && !(type->fs_flags & FS_HAS_SUBTYPE)) type = NULL;
    type = get_filesystem(type);
    read_unlock(&file_systems_lock);
    return type;
}
EXPORT_SYMBOL(get_fs_type);

/** @brief Format the live registry for /proc/filesystems. */
int filesystems_proc_show(struct seq_file *m, void *v)
{
    (void)v;
    read_lock(&file_systems_lock);
    for (struct file_system_type *type = file_systems; type; type = type->next) {
        if (!(type->fs_flags & FS_REQUIRES_DEV)) seq_puts(m, "nodev");
        seq_putc(m, '\t');
        seq_puts(m, type->name);
        seq_putc(m, '\n');
    }
    read_unlock(&file_systems_lock);
    return 0;
}
