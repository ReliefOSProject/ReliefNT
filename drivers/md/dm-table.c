/* SPDX-License-Identifier: Apache-2.0 */
#include "dm.h"
#include <linux/export.h>
#include <reliefnt/devfs.h>

/** @brief Consume an unsigned decimal parameter, rejecting overflow before multiplication. */
int dm_parse_number(const char **text, u64 max, u64 *value)
{
    const char *p = *text;
    u64 n = 0;
    if (*p < '0' || *p > '9')
        return -EINVAL;
    do {
        unsigned int digit = *p++ - '0';
        if (n > max / 10 || (n == max / 10 && digit > max % 10))
            return -EINVAL;
        n = n * 10 + digit;
    } while (*p >= '0' && *p <= '9');
    *text = p;
    *value = n;
    return 0;
}

static bool separator(char ch)
{
    return ch == ' ' || (ch >= '\t' && ch <= '\r');
}

/* Split in place. Backslash quotes the next character, including whitespace. */
int dm_split_args(int *argc, char ***argv, char *str)
{
    unsigned int capacity = 0;
    int count = 0;
    char **args = NULL;
    while (*str) {
        while (separator(*str))
            ++str;
        if (!*str)
            break;
        if ((unsigned int)count == capacity) {
            capacity = capacity ? capacity * 2 : 4;
            char **new_args = kmalloc_array(capacity, sizeof(*args), GFP_KERNEL);
            if (!new_args) {
                kfree(args);
                return -ENOMEM;
            }
            if (count)
                memcpy(new_args, args, count * sizeof(*args));
            kfree(args);
            args = new_args;
        }
        char *part = str;
        args[count++] = part;
        while (*str && !separator(*str)) {
            if (*str == '\\' && str[1])
                ++str;
            *part++ = *str++;
        }
        if (*str)
            ++str;
        *part = 0;
    }
    *argc = count;
    *argv = args;
    return 0;
}

static dev_t dm_get_dev_t(const char *path)
{
    if (!strncmp(path, "/dev/", 5)) {
        struct storage_node node;
        if (devtmpfs_lookup_node(path + 5, &node) || !(node.flags & STORAGE_NODE_FLAG_DEV_BLOCK))
            return 0;
        return new_decode_dev(storage_block_rdev(node.volume_id));
    }
    u64 major, minor;
    if (dm_parse_number(&path, 4095, &major) || *path++ != ':' ||
        dm_parse_number(&path, MINORMASK, &minor) || *path)
        return 0;
    return MKDEV(major, minor);
}

/** @brief Hold one underlying block file per table and dev_t, shared across targets. */
int dm_get_device(struct dm_target *ti, const char *path, blk_mode_t mode, struct dm_dev **result)
{
    struct dm_table *table = ti->table;
    struct dm_dev_internal *entry;
    dev_t dev = dm_get_dev_t(path);
    if (!dev || dev == disk_devt(table->md->disk))
        return -EINVAL;
    list_for_each_entry(entry, &table->devices, list) {
        if (entry->dm_dev.bdev->bd_dev != dev)
            continue;
        if (mode & ~entry->dm_dev.mode)
            return -EACCES;
        ++entry->count;
        *result = &entry->dm_dev;
        return 0;
    }

    entry = kzalloc(sizeof(*entry), GFP_KERNEL);
    if (!entry)
        return -ENOMEM;
    blk_mode_t open_mode = mode;
    if (!(mode & BLK_OPEN_WRITE))
        open_mode |= BLK_OPEN_RESTRICT_WRITES;
    struct file *file = bdev_file_open_by_dev(dev, open_mode, table->md, NULL);
    if (IS_ERR(file)) {
        kfree(entry);
        return PTR_ERR(file);
    }
    struct dm_dev *d = &entry->dm_dev;
    d->bdev_file = file;
    d->bdev = file_bdev(file);
    if (d->bdev->bd_disk == table->md->disk) {
        fput(file);
        kfree(entry);
        return -EINVAL;
    }
    d->mode = mode;
    snprintf(d->name, sizeof(d->name), "%u:%u", MAJOR(dev), MINOR(dev));
    entry->count = 1;
    list_add_tail(&entry->list, &table->devices);
    *result = d;
    return 0;
}
EXPORT_SYMBOL(dm_get_device);

void dm_put_device(struct dm_target *ti, struct dm_dev *dev)
{
    (void)ti;
    struct dm_dev_internal *entry = container_of(dev, struct dm_dev_internal, dm_dev);
    if (--entry->count)
        return;
    list_del(&entry->list);
    fput(dev->bdev_file);
    kfree(entry);
}
EXPORT_SYMBOL(dm_put_device);

int dm_table_create(struct dm_table **out, blk_mode_t mode, unsigned int nr, struct mapped_device *md)
{
    if (!nr)
        return -EINVAL;
    struct dm_table *table = kzalloc(sizeof(*table) + (size_t)nr * sizeof(struct dm_target), GFP_KERNEL);
    if (!table)
        return -ENOMEM;
    INIT_LIST_HEAD(&table->devices);
    table->num_allocated = nr;
    table->md = md;
    table->mode = mode;
    *out = table;
    return 0;
}

void dm_table_destroy(struct dm_table *table)
{
    if (!table)
        return;
    while (table->num_targets) {
        struct dm_target *ti = &table->targets[--table->num_targets];
        if (ti->type->dtr)
            ti->type->dtr(ti);
        dm_put_target_type(ti->type);
    }
    struct dm_dev_internal *entry, *next;
    list_for_each_entry_safe(entry, next, &table->devices, list) {
        list_del(&entry->list);
        fput(entry->dm_dev.bdev_file);
        kfree(entry);
    }
    kfree(table);
}

blk_mode_t dm_table_get_mode(struct dm_table *table)
{
    return table->mode;
}
EXPORT_SYMBOL(dm_table_get_mode);

struct mapped_device *dm_table_get_md(struct dm_table *table)
{
    return table->md;
}
EXPORT_SYMBOL(dm_table_get_md);

sector_t dm_table_get_size(struct dm_table *table)
{
    if (!table || !table->num_targets)
        return 0;
    struct dm_target *last = &table->targets[table->num_targets - 1];
    return last->begin + last->len;
}
EXPORT_SYMBOL(dm_table_get_size);

int dm_table_add_target(struct dm_table *table, const char *name, sector_t start,
                        sector_t len, char *params)
{
    if (!len || table->num_targets >= table->num_allocated || start != dm_table_get_size(table) ||
        len > (INT64_MAX >> SECTOR_SHIFT) - start)
        return -EINVAL;
    struct target_type *type = dm_get_target_type(name);
    if (!type)
        return -EINVAL;
    int rc = -EINVAL;
    if ((type->features & DM_TARGET_SINGLETON) && table->num_allocated != 1)
        goto fail;
    if ((type->features & DM_TARGET_ALWAYS_WRITEABLE) && !(table->mode & BLK_OPEN_WRITE))
        goto fail;
    struct dm_target *ti = &table->targets[table->num_targets];
    *ti = (struct dm_target){ .type = type, .table = table, .begin = start, .len = len };
    if (type->ctr) {
        int argc;
        char **argv;
        rc = dm_split_args(&argc, &argv, params);
        if (rc)
            goto fail;
        rc = type->ctr(ti, argc, argv);
        kfree(argv);
        if (rc)
            goto fail;
    }
    ++table->num_targets;
    return 0;
fail:
    dm_put_target_type(type);
    return rc;
}

struct dm_target *dm_table_find_target(struct dm_table *table, sector_t sector)
{
    unsigned int first = 0, last = table->num_targets;
    while (first < last) {
        unsigned int mid = first + (last - first) / 2;
        struct dm_target *ti = &table->targets[mid];
        if (sector < ti->begin)
            last = mid;
        else if (sector - ti->begin >= ti->len)
            first = mid + 1;
        else
            return ti;
    }
    return NULL;
}
