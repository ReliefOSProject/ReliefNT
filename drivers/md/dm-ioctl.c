/* SPDX-License-Identifier: Apache-2.0 */
#include "dm.h"
#include <linux/capability.h>
#include <linux/miscdevice.h>
#include <linux/poll.h>
#include <linux/uaccess.h>
#include <reliefnt/devfs.h>

static DECLARE_WAIT_QUEUE_HEAD(dm_global_eventq);
static atomic_t dm_global_event_nr = ATOMIC_INIT(0);

struct dm_ioctl_private {
    unsigned int global_event_nr;
};

static void global_event(void)
{
    atomic_inc(&dm_global_event_nr);
    wake_up_interruptible(&dm_global_eventq);
}

static int dm_open(struct inode *inode, struct file *file)
{
    (void)inode;
    struct dm_ioctl_private *priv = kzalloc(sizeof(*priv), GFP_KERNEL);
    if (!priv)
        return -ENOMEM;
    priv->global_event_nr = atomic_read(&dm_global_event_nr);
    file->private_data = priv;
    return 0;
}

static int dm_release(struct inode *inode, struct file *file)
{
    (void)inode;
    kfree(file->private_data);
    return 0;
}

static __poll_t dm_poll(struct file *file, poll_table *wait)
{
    struct dm_ioctl_private *priv = file->private_data;
    poll_wait(file, &dm_global_eventq, wait);
    return priv->global_event_nr != (unsigned int)atomic_read(&dm_global_event_nr) ?
        POLLIN | POLLRDNORM : 0;
}

static struct mapped_device *find_device(const struct dm_ioctl *io)
{
    struct mapped_device *md;
    list_for_each_entry(md, &dm_devices, list) {
        if (io->uuid[0] ? !strcmp(io->uuid, md->uuid) :
            io->name[0] ? !strcmp(io->name, md->name) : io->dev == new_encode_dev(disk_devt(md->disk)))
            return md;
    }
    return NULL;
}

static bool valid_name(const char *name)
{
    return name[0] && strcmp(name, DM_CONTROL_NODE) && !strchr(name, '/') && strcmp(name, ".") && strcmp(name, "..");
}

static bool duplicate(const char *name, const char *uuid)
{
    struct mapped_device *md;
    list_for_each_entry(md, &dm_devices, list)
        if ((name && !strcmp(name, md->name)) || (uuid && *uuid && !strcmp(uuid, md->uuid)))
            return true;
    return false;
}

static struct dm_table *selected_table(struct mapped_device *md, const struct dm_ioctl *io)
{
    return io->flags & DM_QUERY_INACTIVE_TABLE_FLAG ? md->inactive : md->map;
}

static void dev_status(struct mapped_device *md, struct dm_ioctl *io)
{
    struct dm_table *table = selected_table(md, io);
    io->flags &= ~(DM_ACTIVE_PRESENT_FLAG | DM_INACTIVE_PRESENT_FLAG | DM_SUSPEND_FLAG |
                   DM_READONLY_FLAG | DM_DEFERRED_REMOVE | DM_INTERNAL_SUSPEND_FLAG);
    if (md->suspended) io->flags |= DM_SUSPEND_FLAG;
    if (md->map) io->flags |= DM_ACTIVE_PRESENT_FLAG;
    if (md->inactive) io->flags |= DM_INACTIVE_PRESENT_FLAG;
    if (table && !(table->mode & BLK_OPEN_WRITE)) io->flags |= DM_READONLY_FLAG;
    if (md->deferred_remove) io->flags |= DM_DEFERRED_REMOVE;
    io->open_count = atomic_read(&md->open_count);
    io->event_nr = md->event_nr;
    io->dev = new_encode_dev(disk_devt(md->disk));
    io->target_count = table ? table->num_targets : 0;
    strscpy(io->name, md->name, sizeof(io->name));
    strscpy(io->uuid, md->uuid, sizeof(io->uuid));
}

static int dev_create(struct dm_ioctl *io)
{
    if (!valid_name(io->name))
        return -EINVAL;
    if (duplicate(io->name, io->uuid))
        return -EBUSY;
    struct mapped_device *md;
    int minor = DM_ANY_MINOR;
    if (io->flags & DM_PERSISTENT_DEV_FLAG)
        minor = MINOR(new_decode_dev(io->dev));
    int rc = dm_create(minor, &md);
    if (rc)
        return rc;
    strscpy(md->name, io->name, sizeof(md->name));
    strscpy(md->uuid, io->uuid, sizeof(md->uuid));
    rc = device_add_disk(NULL, md->disk, dm_groups);
    if (rc) {
        put_disk(md->disk);
        return rc;
    }
    list_add_tail(&md->list, &dm_devices);
    dev_status(md, io);
    global_event();
    return 0;
}

/* Input target offsets are relative to each record. Keep the active and
 * inactive tables intact until every new target has accepted its parameters. */
static int table_load(struct mapped_device *md, struct dm_ioctl *io, char *data, size_t len)
{
    if (!data || ((uintptr_t)data & 7) || !io->target_count ||
        io->target_count > len / (sizeof(struct dm_target_spec) + 1))
        return -EINVAL;
    blk_mode_t mode = BLK_OPEN_READ;
    if (!(io->flags & DM_READONLY_FLAG))
        mode |= BLK_OPEN_WRITE;
    struct dm_table *table;
    int rc = dm_table_create(&table, mode, io->target_count, md);
    if (rc)
        return rc;
    for (unsigned int i = 0; i < io->target_count; ++i) {
        rc = -EINVAL;
        if (len <= sizeof(struct dm_target_spec))
            goto fail;
        struct dm_target_spec *spec = (void *)data;
        size_t bytes = i + 1 == io->target_count ? len : spec->next;
        if (bytes <= sizeof(*spec) || bytes > len || (i + 1 != io->target_count && (bytes & 7)) ||
            !memchr(spec->target_type, 0, sizeof(spec->target_type)) ||
            !memchr(spec + 1, 0, bytes - sizeof(*spec)))
            goto fail;
        rc = dm_table_add_target(table, spec->target_type, spec->sector_start, spec->length,
                                 (char *)(spec + 1));
        if (rc)
            goto fail;
        data += bytes;
        len -= bytes;
    }
    if (dm_table_depends_on(table, md)) {
        rc = -EINVAL;
        goto fail;
    }
    dm_table_destroy(md->inactive);
    md->inactive = table;
    return 0;
fail:
    dm_table_destroy(table);
    return rc;
}

static unsigned int align8(unsigned int n)
{
    return (n + 7U) & ~7U;
}

struct output {
    struct dm_ioctl *io;
    unsigned int size;
    unsigned int used;
    u32 *previous;
};

/* Zero padding belongs to the ABI. Never return input payload as output. */
static void *reserve(struct output *out, unsigned int bytes)
{
    unsigned int aligned = align8(bytes);
    if ((out->io->flags & DM_BUFFER_FULL_FLAG) || aligned < bytes || aligned > out->size - out->used) {
        out->io->flags |= DM_BUFFER_FULL_FLAG;
        return NULL;
    }
    char *p = (char *)out->io + out->used;
    memset(p, 0, aligned);
    out->io->data_start = sizeof(*out->io);
    out->used += aligned;
    out->io->data_size = out->used;
    return p;
}

static void list_version(struct target_type *type, void *arg)
{
    struct output *out = arg;
    struct dm_target_versions *v = reserve(out, sizeof(*v) + strlen(type->name) + 1);
    if (!v)
        return;
    if (out->previous)
        *out->previous = (char *)v - (char *)out->previous;
    out->previous = &v->next;
    memcpy(v->version, type->version, sizeof(v->version));
    memcpy(v->name, type->name, strlen(type->name) + 1);
}

static int list_devices(struct output *out)
{
    struct mapped_device *md;
    struct dm_name_list *prev = NULL;
    list_for_each_entry(md, &dm_devices, list) {
        unsigned int name_len = strlen(md->name) + 1;
        unsigned int uuid_len = md->uuid[0] ? strlen(md->uuid) + 1 : 0;
        unsigned int offset = align8(offsetof(struct dm_name_list, name) + name_len);
        struct dm_name_list *item = reserve(out, offset + 2 * sizeof(u32) + uuid_len);
        if (!item)
            break;
        item->dev = new_encode_dev(disk_devt(md->disk));
        memcpy(item->name, md->name, name_len);
        u32 *event = (u32 *)((char *)item + offset);
        event[0] = md->event_nr;
        event[1] = uuid_len ? DM_NAME_LIST_FLAG_HAS_UUID : DM_NAME_LIST_FLAG_DOESNT_HAVE_UUID;
        if (uuid_len)
            memcpy(event + 2, md->uuid, uuid_len);
        if (prev)
            prev->next = (char *)item - (char *)prev;
        prev = item;
    }
    if (list_empty(&dm_devices))
        (void)reserve(out, sizeof(struct dm_name_list));
    return 0;
}

static void table_deps(struct dm_table *table, struct output *out)
{
    if (!table)
        return;
    unsigned int count = 0;
    struct dm_dev_internal *dev;
    list_for_each_entry(dev, &table->devices, list)
        ++count;
    struct dm_target_deps *deps = reserve(out, sizeof(*deps) + count * sizeof(u64));
    if (!deps)
        return;
    list_for_each_entry(dev, &table->devices, list)
        deps->dev[deps->count++] = new_encode_dev(dev->dm_dev.bdev->bd_dev);
}

static void table_status(struct dm_table *table, struct output *out)
{
    if (!table)
        return;
    struct dm_ioctl *io = out->io;
    status_type_t type = io->flags & DM_STATUS_TABLE_FLAG ? STATUSTYPE_TABLE :
                         io->flags & DM_IMA_MEASUREMENT_FLAG ? STATUSTYPE_IMA : STATUSTYPE_INFO;
    for (unsigned int i = 0; i < table->num_targets; ++i) {
        struct dm_target *ti = &table->targets[i];
        struct dm_target_spec *spec = reserve(out, sizeof(*spec));
        if (!spec)
            return;
        spec->sector_start = ti->begin;
        spec->length = ti->len;
        strscpy(spec->target_type, ti->type->name, sizeof(spec->target_type));
        char *params = (char *)(spec + 1);
        unsigned int space = out->size - out->used;
        if (!space) {
            io->flags |= DM_BUFFER_FULL_FLAG;
            return;
        }
        params[0] = 0;
        if (ti->type->status)
            ti->type->status(ti, type, !!(io->flags & DM_NOFLUSH_FLAG), params, space);
        size_t len = strnlen(params, space) + 1;
        if (len >= space || align8(len) > space) {
            io->flags |= DM_BUFFER_FULL_FLAG;
            return;
        }
        memset(params + len, 0, align8(len) - len);
        out->used += align8(len);
        io->data_size = out->used;
        /* Unlike TABLE_LOAD the returned offsets are relative to the first target. */
        spec->next = out->used - io->data_start;
    }
}

static int dev_rename(struct mapped_device *md, struct dm_ioctl *io, const char *data, size_t size)
{
    if (!data || !size || !memchr(data, 0, size) || !data[0])
        return -EINVAL;
    if (io->flags & DM_UUID_FLAG) {
        if (md->uuid[0] || strlen(data) >= sizeof(md->uuid))
            return -EINVAL;
        if (duplicate(NULL, data))
            return -EBUSY;
        strscpy(md->uuid, data, sizeof(md->uuid));
    } else {
        if (!valid_name(data) || strlen(data) >= sizeof(md->name))
            return -EINVAL;
        if (duplicate(data, NULL))
            return -EBUSY;
        strscpy(md->name, data, sizeof(md->name));
    }
    dm_event(md);
    kobject_uevent(bdev_kobj(md->disk->part0), KOBJ_CHANGE);
    return 0;
}

static int target_message(struct mapped_device *md, char *data, size_t size)
{
    struct dm_target_msg *msg = (void *)data;
    if (!msg || size <= sizeof(*msg) || ((uintptr_t)msg & 7) ||
        !memchr(msg->message, 0, size - sizeof(*msg)))
        return -EINVAL;
    if (!strcmp(msg->message, "@cancel_deferred_remove")) {
        md->deferred_remove = false;
        return 0;
    }
    struct dm_target *ti = md->map ? dm_table_find_target(md->map, msg->sector) : NULL;
    if (!ti || !ti->type->message)
        return -EINVAL;
    int argc;
    char **argv;
    int rc = dm_split_args(&argc, &argv, msg->message);
    if (rc)
        return rc;
    rc = ti->type->message(ti, argc, argv, NULL, 0);
    kfree(argv);
    return rc;
}

static int dev_remove(struct mapped_device *md, struct dm_ioctl *io)
{
    if (atomic_read(&md->open_count)) {
        if (!(io->flags & DM_DEFERRED_REMOVE))
            return -EBUSY;
        md->deferred_remove = true;
        return 0;
    }
    dm_destroy(md);
    io->flags &= ~DM_DEFERRED_REMOVE;
    global_event();
    return 0;
}

static int dispatch_ioctl(struct file *file, unsigned int cmd, struct dm_ioctl *io, unsigned int size)
{
    struct output out = { .io = io, .size = size, .used = sizeof(*io) };
    char *data = NULL;
    size_t len = 0;
    if (io->data_start >= sizeof(*io) && io->data_start < size) {
        data = (char *)io + io->data_start;
        len = size - io->data_start;
    }
    io->data_size = sizeof(*io);
    io->flags &= ~(DM_BUFFER_FULL_FLAG | DM_UEVENT_GENERATED_FLAG | DM_DATA_OUT_FLAG | DM_SECURE_DATA_FLAG);
    switch (cmd) {
    case DM_DEV_ARM_POLL:
        ((struct dm_ioctl_private *)file->private_data)->global_event_nr = atomic_read(&dm_global_event_nr);
        return 0;
    case DM_LIST_DEVICES:
        return list_devices(&out);
    case DM_LIST_VERSIONS:
        return dm_target_iterate(list_version, &out);
    case DM_GET_TARGET_VERSION: {
        struct target_type *type = dm_get_target_type(io->name);
        if (!type)
            return -EINVAL;
        list_version(type, &out);
        dm_put_target_type(type);
        return 0;
    }
    case DM_DEV_CREATE:
        return dev_create(io);
    case DM_REMOVE_ALL: {
        bool removed;
        do {
            removed = false;
            struct mapped_device *md, *next;
            list_for_each_entry_safe(md, next, &dm_devices, list) {
                if (atomic_read(&md->open_count)) {
                    if (io->flags & DM_DEFERRED_REMOVE)
                        md->deferred_remove = true;
                    continue;
                }
                dm_destroy(md);
                removed = true;
            }
        } while (removed);
        global_event();
        return 0;
    }
    }

    struct mapped_device *md = find_device(io);
    if (!md)
        return -ENXIO;
    int rc = 0;
    switch (cmd) {
    case DM_DEV_REMOVE:
        return dev_remove(md, io);
    case DM_DEV_RENAME:
        rc = dev_rename(md, io, data, len);
        if (!rc)
            global_event();
        break;
    case DM_DEV_SUSPEND:
        rc = io->flags & DM_SUSPEND_FLAG ? dm_suspend(md, io->flags) : dm_resume(md);
        if (!rc)
            global_event();
        break;
    case DM_DEV_STATUS:
        break;
    case DM_TABLE_LOAD:
        rc = table_load(md, io, data, len);
        break;
    case DM_TABLE_CLEAR:
        dm_table_destroy(md->inactive);
        md->inactive = NULL;
        break;
    case DM_TABLE_DEPS:
        table_deps(selected_table(md, io), &out);
        break;
    case DM_DEV_WAIT: {
        struct block_device_ref ref = {0};
        rc = block_device_retain(md->disk->part0, &ref);
        if (rc)
            return rc;
        mutex_unlock(&dm_mutex);
        rc = wait_event_interruptible(md->eventq, md->event_nr != io->event_nr || md->deleting);
        mutex_lock(&dm_mutex);
        if (md->deleting)
            rc = -ENXIO;
        block_device_put(&ref);
        if (rc)
            return rc;
        table_status(selected_table(md, io), &out);
        break;
    }
    case DM_TABLE_STATUS:
        table_status(selected_table(md, io), &out);
        break;
    case DM_TARGET_MSG:
        rc = target_message(md, data, len);
        break;
    default:
        return -ENOTTY;
    }
    if (!rc)
        dev_status(md, io);
    return rc;
}

static long dm_ctl_ioctl(struct file *file, unsigned int cmd, unsigned long address)
{
    if (!capable(CAP_SYS_ADMIN))
        return -EACCES;
    if (_IOC_TYPE(cmd) != DM_IOCTL)
        return -ENOTTY;
    struct dm_ioctl __user *arg = (void __user *)address;
    struct dm_ioctl header;
    if (copy_from_user(&header, arg, sizeof(header)))
        return -EFAULT;
    const u32 version[] = { DM_VERSION_MAJOR, DM_VERSION_MINOR, DM_VERSION_PATCHLEVEL };
    if (copy_to_user(arg->version, version, sizeof(version)))
        return -EFAULT;
    if (header.version[0] != DM_VERSION_MAJOR || header.version[1] > DM_VERSION_MINOR)
        return -EINVAL;
    if (cmd == DM_VERSION)
        return 0;
    unsigned int size = header.data_size;
    if (size < sizeof(header))
        return -EINVAL;
    switch (cmd) {
    case DM_DEV_CREATE:
    case DM_DEV_REMOVE:
    case DM_DEV_SUSPEND:
    case DM_TABLE_CLEAR:
    case DM_DEV_ARM_POLL:
    case DM_DEV_STATUS:
    case DM_REMOVE_ALL:
        size = sizeof(header);
        break;
    }
    struct dm_ioctl *io = kvzalloc(size, GFP_KERNEL);
    if (!io)
        return -ENOMEM;
    int rc = -EFAULT;
    bool secure = header.flags & DM_SECURE_DATA_FLAG;
    *io = header;
    memcpy(io->version, version, sizeof(version));
    io->name[DM_NAME_LEN - 1] = 0;
    io->uuid[DM_UUID_LEN - 1] = 0;
    if ((cmd == DM_TABLE_LOAD || cmd == DM_DEV_RENAME || cmd == DM_TARGET_MSG) &&
        copy_from_user(io + 1, arg + 1, size - sizeof(header)))
        goto out;
    if (secure && clear_user(arg, size))
        goto out;
    mutex_lock(&dm_mutex);
    rc = dispatch_ioctl(file, cmd, io, size);
    mutex_unlock(&dm_mutex);
    if (!rc && devtmpfs_refresh && (cmd == DM_DEV_CREATE || cmd == DM_DEV_REMOVE || cmd == DM_REMOVE_ALL))
        (void)devtmpfs_refresh();
    if (!rc && copy_to_user(arg, io, io->data_size))
        rc = -EFAULT;
out:
    if (secure)
        memzero_explicit(io, size);
    kvfree(io);
    return rc;
}

static const struct file_operations ctl_fops = {
    .open = dm_open,
    .release = dm_release,
    .poll = dm_poll,
    .llseek = noop_llseek,
    .unlocked_ioctl = dm_ctl_ioctl,
};
static struct miscdevice dm_misc = {
    .minor = MAPPER_CTRL_MINOR,
    .name = DM_NAME,
    .nodename = DM_DIR "/" DM_CONTROL_NODE,
    .fops = &ctl_fops,
};

int dm_ioctl_init(void)
{
    return misc_register(&dm_misc);
}
