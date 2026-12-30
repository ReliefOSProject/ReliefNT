/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/mm_types.h>
#include <linux/sprintf.h>
#include <linux/string.h>

/** @brief Format a sysfs text value without counting truncated bytes. */
int sysfs_emit(char *buf, const char *fmt, ...)
{
    if (!buf) return 0;
    va_list args;
    va_start(args, fmt);
    int written = vscnprintf(buf, PAGE_SIZE, fmt, args);
    va_end(args);
    return written;
}
EXPORT_SYMBOL_GPL(sysfs_emit);

int sysfs_emit_at(char *buf, int at, const char *fmt, ...)
{
    if (!buf || at < 0 || (unsigned int)at >= PAGE_SIZE) return 0;
    va_list args;
    va_start(args, fmt);
    int written = vscnprintf(buf + at, PAGE_SIZE - at, fmt, args);
    va_end(args);
    return written;
}
EXPORT_SYMBOL_GPL(sysfs_emit_at);

#include <linux/err.h>

struct sysfs_buffer {
    size_t used;
    char data[PAGE_SIZE];
};

static ssize_t sysfs_kf_read(struct kernfs_open_file *of, char *buf, size_t bytes, loff_t pos)
{
    struct kobject *obj = of->kn->parent->priv;
    const struct sysfs_ops *ops = obj && obj->ktype ? obj->ktype->sysfs_ops : NULL;
    if (!ops || !ops->show) return -EIO;
    if (pos < 0) return -EINVAL;
    if (!bytes) return 0;
    struct sysfs_buffer *cache = of->priv;
    if (!cache || !pos) {
        if (!cache) {
            cache = kzalloc(sizeof(*cache), GFP_KERNEL);
            if (!cache) return -ENOMEM;
            of->priv = cache;
        }
        cache->used = 0;
        of->event = atomic_read(&of->kn->attr.event);
        ssize_t len = ops->show(obj, of->kn->priv, cache->data);
        if (len < 0) return len;
        cache->used = (size_t)len >= PAGE_SIZE ? PAGE_SIZE - 1 : (size_t)len;
    }
    if ((size_t)pos >= cache->used) return 0;
    if (bytes > cache->used - pos) bytes = cache->used - pos;
    memcpy(buf, cache->data + pos, bytes);
    return bytes;
}

static void sysfs_kf_release(struct kernfs_open_file *of)
{
    kfree(of->priv);
    of->priv = NULL;
}

static ssize_t sysfs_kf_write(struct kernfs_open_file *of, char *buf, size_t bytes, loff_t pos)
{
    (void)pos;
    struct kobject *obj = of->kn->parent->priv;
    const struct sysfs_ops *ops = obj && obj->ktype ? obj->ktype->sysfs_ops : NULL;
    if (!ops || !ops->store) return -EIO;
    return ops->store(obj, of->kn->priv, buf, bytes);
}

static ssize_t sysfs_kf_bin_read(struct kernfs_open_file *of, char *buf, size_t bytes, loff_t pos)
{
    struct bin_attribute *bin = of->kn->priv;
    if (!bin->read) return -EIO;
    if (pos < 0) return -EINVAL;
    if (bin->size) {
        if ((size_t)pos >= bin->size) return 0;
        if (bytes > bin->size - pos) bytes = bin->size - pos;
    }
    of->event = atomic_read(&of->kn->attr.event);
    return bin->read(of->file, of->kn->parent->priv, bin, buf, pos, bytes);
}

static ssize_t sysfs_kf_bin_write(struct kernfs_open_file *of, char *buf, size_t bytes, loff_t pos)
{
    struct bin_attribute *bin = of->kn->priv;
    if (!bin->write) return -EIO;
    if (pos < 0) return -EINVAL;
    if (bin->size) {
        if ((size_t)pos >= bin->size) return -EFBIG;
        if (bytes > bin->size - pos) bytes = bin->size - pos;
    }
    return bin->write(of->file, of->kn->parent->priv, bin, buf, pos, bytes);
}

static const struct kernfs_ops sysfs_file_kfops = {
    .read = sysfs_kf_read, .write = sysfs_kf_write, .release = sysfs_kf_release,
};
static const struct kernfs_ops sysfs_bin_kfops = {
    .read = sysfs_kf_bin_read, .write = sysfs_kf_bin_write,
};

int sysfs_add_file_mode_ns(struct kernfs_node *dir, const struct attribute *attr, bool binary,
                           umode_t mode, const void *ns)
{
    if (!dir || !attr) return -EINVAL;
    size_t size = binary ? container_of(attr, struct bin_attribute, attr)->size : PAGE_SIZE;
    struct kernfs_node *kn = __kernfs_create_file(dir, attr->name, mode & 0664,
        dir->uid, dir->gid, size, binary ? &sysfs_bin_kfops : &sysfs_file_kfops,
        (void *)attr, ns, NULL);
    return IS_ERR(kn) ? PTR_ERR(kn) : 0;
}

int sysfs_create_file_ns(struct kobject *obj, const struct attribute *attr, const void *ns)
{
    if (!obj || !attr) return -EINVAL;
    return sysfs_add_file_mode_ns(obj->sd, attr, false, attr->mode, ns);
}
EXPORT_SYMBOL_GPL(sysfs_create_file_ns);

void sysfs_remove_file_ns(struct kobject *obj, const struct attribute *attr, const void *ns)
{
    if (obj && attr) kernfs_remove_by_name_ns(obj->sd, attr->name, ns);
}
EXPORT_SYMBOL_GPL(sysfs_remove_file_ns);

int sysfs_create_bin_file(struct kobject *obj, const struct bin_attribute *bin)
{
    if (!obj || !bin) return -EINVAL;
    return sysfs_add_file_mode_ns(obj->sd, &bin->attr, true, bin->attr.mode, NULL);
}
EXPORT_SYMBOL_GPL(sysfs_create_bin_file);

void sysfs_remove_bin_file(struct kobject *obj, const struct bin_attribute *bin)
{
    if (bin) sysfs_remove_file(obj, &bin->attr);
}
EXPORT_SYMBOL_GPL(sysfs_remove_bin_file);

int sysfs_create_files(struct kobject *obj, const struct attribute * const *attrs)
{
    for (int i = 0; attrs && attrs[i]; ++i) {
        int rc = sysfs_create_file(obj, attrs[i]);
        if (rc) {
            while (i) sysfs_remove_file(obj, attrs[--i]);
            return rc;
        }
    }
    return 0;
}
EXPORT_SYMBOL_GPL(sysfs_create_files);

void sysfs_remove_files(struct kobject *obj, const struct attribute * const *attrs)
{
    for (int i = 0; attrs && attrs[i]; ++i) sysfs_remove_file(obj, attrs[i]);
}
EXPORT_SYMBOL_GPL(sysfs_remove_files);

static struct kernfs_node *find_dir(struct kobject *obj, const char *group)
{
    if (!obj) return NULL;
    if (group) return kernfs_find_and_get(obj->sd, group);
    kernfs_get(obj->sd);
    return obj->sd;
}

int sysfs_add_file_to_group(struct kobject *obj, const struct attribute *attr, const char *group)
{
    struct kernfs_node *dir = find_dir(obj, group);
    if (!dir) return -ENOENT;
    int rc = sysfs_add_file_mode_ns(dir, attr, false, attr->mode, NULL);
    kernfs_put(dir);
    return rc;
}
EXPORT_SYMBOL_GPL(sysfs_add_file_to_group);

void sysfs_remove_file_from_group(struct kobject *obj, const struct attribute *attr, const char *group)
{
    struct kernfs_node *dir = find_dir(obj, group);
    if (dir) kernfs_remove_by_name(dir, attr->name);
    kernfs_put(dir);
}
EXPORT_SYMBOL_GPL(sysfs_remove_file_from_group);

void sysfs_notify(struct kobject *obj, const char *group, const char *attr)
{
    struct kernfs_node *dir = find_dir(obj, group);
    struct kernfs_node *kn = kernfs_find_and_get(dir, attr);
    if (kn) kernfs_notify(kn);
    kernfs_put(kn);
    kernfs_put(dir);
}
EXPORT_SYMBOL_GPL(sysfs_notify);

struct kernfs_node *sysfs_break_active_protection(struct kobject *obj, const struct attribute *attr)
{
    kobject_get(obj);
    struct kernfs_node *kn = kernfs_find_and_get(obj->sd, attr->name);
    if (kn) kernfs_break_active_protection(kn);
    else kobject_put(obj);
    return kn;
}
EXPORT_SYMBOL_GPL(sysfs_break_active_protection);

void sysfs_unbreak_active_protection(struct kernfs_node *kn)
{
    struct kobject *obj = kn->parent->priv;
    kernfs_unbreak_active_protection(kn);
    kernfs_put(kn);
    kobject_put(obj);
}
EXPORT_SYMBOL_GPL(sysfs_unbreak_active_protection);

bool sysfs_remove_file_self(struct kobject *obj, const struct attribute *attr)
{
    struct kernfs_node *kn = kernfs_find_and_get(obj->sd, attr->name);
    if (!kn) return false;
    bool removed = kernfs_remove_self(kn);
    kernfs_put(kn);
    return removed;
}
EXPORT_SYMBOL_GPL(sysfs_remove_file_self);
