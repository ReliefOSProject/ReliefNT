/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/cdev.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/init.h>
#include <linux/kobj_map.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/stat.h>
#include <linux/string.h>
#include <linux/uio.h>
#include <reliefnt/chrdev.h>
#include <reliefnt/task/types.h>
#include <reliefnt/wait.h>

struct char_device_struct {
    struct char_device_struct *next;
    dev_t first;
    unsigned int count;
    struct cdev *cdev;
    char name[64];
};

static DEFINE_MUTEX(chrdevs_lock);
static struct char_device_struct *chrdevs;
static struct kobj_map *cdev_map;

static int __init chrdev_init(void)
{
    cdev_map = kobj_map_init(NULL, &chrdevs_lock);
    return cdev_map ? 0 : -ENOMEM;
}
core_initcall(chrdev_init);

static unsigned int find_dynamic_major(void)
{
    for (int major = 254; major >= CHRDEV_MAJOR_DYN_END; --major) {
        dev_t first = MKDEV(major, 0);
        bool free = true;
        for (struct char_device_struct *p = chrdevs; p; p = p->next) {
            if (MAJOR(p->first) > (unsigned int)major) break;
            if (p->first + p->count > first) { free = false; break; }
        }
        if (free) return major;
        if (major == CHRDEV_MAJOR_DYN_END) major = CHRDEV_MAJOR_DYN_EXT_START + 1;
        else if (major == CHRDEV_MAJOR_DYN_EXT_END) break;
    }
    return 0;
}

static int reserve_chrdev(dev_t *first, unsigned int count, const char *name, bool dynamic,
                          struct cdev *cdev)
{
    if (!name || !count || *first >= MKDEV(CHRDEV_MAJOR_MAX, 0) ||
        count > MKDEV(CHRDEV_MAJOR_MAX, 0) - *first) return -EINVAL;
    struct char_device_struct *cd = kzalloc(sizeof(*cd), GFP_KERNEL);
    if (!cd) return -ENOMEM;
    size_t len = strnlen(name, sizeof(cd->name) - 1);
    memcpy(cd->name, name, len);
    cd->count = count;
    cd->cdev = cdev;
    mutex_lock(&chrdevs_lock);
    if (dynamic) {
        unsigned int major = find_dynamic_major();
        if (!major) goto busy;
        *first = MKDEV(major, MINOR(*first));
    }
    cd->first = *first;
    struct char_device_struct **slot = &chrdevs;
    while (*slot && (*slot)->first + (*slot)->count <= cd->first) slot = &(*slot)->next;
    if (*slot && (*slot)->first < cd->first + count) goto busy;
    cd->next = *slot;
    *slot = cd;
    mutex_unlock(&chrdevs_lock);
    return 0;
busy:
    mutex_unlock(&chrdevs_lock);
    kfree(cd);
    return -EBUSY;
}

static struct cdev *release_chrdev(dev_t first, unsigned int count)
{
    mutex_lock(&chrdevs_lock);
    struct char_device_struct **link = &chrdevs;
    while (*link && ((*link)->first != first || (*link)->count != count)) link = &(*link)->next;
    struct char_device_struct *cd = *link;
    if (cd) *link = cd->next;
    mutex_unlock(&chrdevs_lock);
    if (!cd) return NULL;
    struct cdev *cdev = cd->cdev;
    kfree(cd);
    return cdev;
}

int register_chrdev_region(dev_t first, unsigned int count, const char *name)
{
    return reserve_chrdev(&first, count, name, false, NULL);
}
EXPORT_SYMBOL(register_chrdev_region);

int alloc_chrdev_region(dev_t *dev, unsigned int baseminor, unsigned int count, const char *name)
{
    if (!dev || baseminor > MINORMASK || count > MINORMASK + 1 - baseminor) return -EINVAL;
    dev_t first = MKDEV(0, baseminor);
    int rc = reserve_chrdev(&first, count, name, true, NULL);
    if (!rc) *dev = first;
    return rc;
}
EXPORT_SYMBOL(alloc_chrdev_region);

void unregister_chrdev_region(dev_t first, unsigned int count)
{
    release_chrdev(first, count);
}
EXPORT_SYMBOL(unregister_chrdev_region);

static void cdev_default_release(struct kobject *obj)
{
    kobject_put(obj->parent);
}

static void cdev_dynamic_release(struct kobject *obj)
{
    struct kobject *parent = obj->parent;
    kfree(container_of(obj, struct cdev, kobj));
    kobject_put(parent);
}
static const struct kobj_type ktype_cdev_default = {.release = cdev_default_release};
static const struct kobj_type ktype_cdev_dynamic = {.release = cdev_dynamic_release};

void cdev_init(struct cdev *cdev, const struct file_operations *ops)
{
    *cdev = (struct cdev){.ops = ops};
    INIT_LIST_HEAD(&cdev->list);
    kobject_init(&cdev->kobj, &ktype_cdev_default);
}
EXPORT_SYMBOL(cdev_init);

struct cdev *cdev_alloc(void)
{
    struct cdev *cdev = kzalloc(sizeof(*cdev), GFP_KERNEL);
    if (cdev) {
        INIT_LIST_HEAD(&cdev->list);
        kobject_init(&cdev->kobj, &ktype_cdev_dynamic);
    }
    return cdev;
}
EXPORT_SYMBOL(cdev_alloc);

static struct kobject *exact_match(dev_t dev, int *index, void *data)
{
    (void)dev;
    (void)index;
    return &((struct cdev *)data)->kobj;
}

static int exact_lock(dev_t dev, void *data)
{
    (void)dev;
    struct cdev *cdev = data;
    if (!try_module_get(cdev->owner)) return -ENODEV;
    if (kobject_get_unless_zero(&cdev->kobj)) return 0;
    module_put(cdev->owner);
    return -ENODEV;
}

void cdev_put(struct cdev *cdev)
{
    if (!cdev) return;
    struct module *owner = cdev->owner;
    kobject_put(&cdev->kobj);
    module_put(owner);
}

void cdev_set_parent(struct cdev *cdev, struct kobject *parent)
{
    cdev->kobj.parent = parent;
}
EXPORT_SYMBOL(cdev_set_parent);

int cdev_add(struct cdev *cdev, dev_t dev, unsigned int count)
{
    if (!cdev || !cdev->ops || !dev || !count) return -EINVAL;
    cdev->dev = dev;
    cdev->count = count;
    kobject_get(cdev->kobj.parent);
    int rc = kobj_map(cdev_map, dev, count, NULL, exact_match, exact_lock, cdev);
    if (rc) {
        kobject_put(cdev->kobj.parent);
        cdev->kobj.parent = NULL;
    }
    return rc;
}
EXPORT_SYMBOL(cdev_add);

void cdev_del(struct cdev *cdev)
{
    kobj_unmap(cdev_map, cdev->dev, cdev->count);
    kobject_put(&cdev->kobj);
}
EXPORT_SYMBOL(cdev_del);

int cdev_device_add(struct cdev *cdev, struct device *dev)
{
    if (dev->devt) {
        cdev_set_parent(cdev, &dev->kobj);
        int rc = cdev_add(cdev, dev->devt, 1);
        if (rc) return rc;
    }
    int rc = device_add(dev);
    if (rc && dev->devt) cdev_del(cdev);
    return rc;
}
EXPORT_SYMBOL(cdev_device_add);

void cdev_device_del(struct cdev *cdev, struct device *dev)
{
    device_del(dev);
    if (dev->devt) cdev_del(cdev);
}
EXPORT_SYMBOL(cdev_device_del);

void cd_forget(struct inode *inode)
{
    inode->i_cdev = NULL;
}

int __register_chrdev(unsigned int major, unsigned int baseminor, unsigned int count,
                      const char *name, const struct file_operations *fops)
{
    if (!fops || major >= CHRDEV_MAJOR_MAX || baseminor > MINORMASK ||
        count > MINORMASK + 1 - baseminor) return -EINVAL;
    struct cdev *cdev = cdev_alloc();
    if (!cdev) return -ENOMEM;
    cdev->ops = fops;
    cdev->owner = fops->owner;
    dev_t first = MKDEV(major, baseminor);
    int rc = reserve_chrdev(&first, count, name, !major, cdev);
    if (!rc) {
        rc = cdev_add(cdev, first, count);
        if (!rc) return major ? 0 : (int)MAJOR(first);
        release_chrdev(first, count);
    }
    kobject_put(&cdev->kobj);
    return rc;
}
EXPORT_SYMBOL(__register_chrdev);

void __unregister_chrdev(unsigned int major, unsigned int baseminor, unsigned int count,
                         const char *name)
{
    (void)name;
    struct cdev *cdev = release_chrdev(MKDEV(major, baseminor), count);
    if (cdev) cdev_del(cdev);
}
EXPORT_SYMBOL(__unregister_chrdev);

/* The open file description pins its original cdev and effective file
 * operations. A driver can replace the latter during open, e.g. usblp. */
struct character_file {
    struct cdev *cdev;
    const struct file_operations *fops;
    struct list_head waiters;
    u64 generation;
};

struct poll_table_entry {
    struct list_head list;
    struct character_file *handle;
    wait_queue_head_t *head;
    wait_queue_entry_t wait;
};

struct poll_wqueues {
    poll_table pt;
    struct character_file *handle;
};

static int pollwake(wait_queue_entry_t *entry, unsigned int mode, int sync, void *key)
{
    (void)mode;
    (void)sync;
    struct poll_table_entry *watch = container_of(entry, struct poll_table_entry, wait);
    if (!key || ((uintptr_t)key & (POLLIN | POLLRDNORM | POLLPRI | POLLERR | POLLHUP)))
        __atomic_add_fetch(&watch->handle->generation, 1, __ATOMIC_RELEASE);
    kernel_poll_readiness_notify();
    return 1;
}

static void poll_queue(struct file *file, wait_queue_head_t *head, poll_table *pt)
{
    (void)file;
    struct character_file *handle = container_of(pt, struct poll_wqueues, pt)->handle;
    struct poll_table_entry *watch;
    list_for_each_entry(watch, &handle->waiters, list)
        if (watch->head == head) return;
    watch = kzalloc(sizeof(*watch), GFP_ATOMIC);
    if (!watch) return;
    watch->head = head;
    watch->handle = handle;
    init_waitqueue_func_entry(&watch->wait, pollwake);
    list_add_tail(&watch->list, &handle->waiters);
    add_wait_queue(head, &watch->wait);
}

uint64_t character_file_poll_generation(const struct character_file *handle)
{
    return __atomic_load_n(&handle->generation, __ATOMIC_ACQUIRE);
}

static int chrdev_open(struct inode *inode, struct file *filp)
{
    int index;
    struct kobject *obj = kobj_lookup(cdev_map, inode->i_rdev, &index);
    if (!obj) return -ENXIO;
    struct cdev *cdev = container_of(obj, struct cdev, kobj);
    inode->i_cdev = cdev;
    filp->f_op = fops_get(cdev->ops);
    int rc = filp->f_op ? 0 : -ENXIO;
    if (!rc && filp->f_op->open) rc = filp->f_op->open(inode, filp);
    if (rc) {
        fops_put(filp->f_op);
        filp->f_op = NULL;
        filp->private_data = NULL;
        cd_forget(inode);
        cdev_put(cdev);
    }
    return rc;
}

int character_file_open(uint64_t device, struct task_struct *task, struct task_file *file,
                        struct character_file **out)
{
    (void)task;
    if (!out || !file || file_count(&file->filp) < 1) return -EINVAL;
    *out = NULL;
    if (device > UINT32_MAX) return -ENXIO;
    struct character_file *handle = kzalloc(sizeof(*handle), GFP_KERNEL);
    if (!handle) return -ENOMEM;
    INIT_LIST_HEAD(&handle->waiters);
    task_file_init_filp(file);
    struct file *filp = &file->filp;
    filp->f_inode->i_rdev = new_decode_dev(device);
    filp->f_inode->i_mode = S_IFCHR;
    /* open sees creation flags before they are stripped from the OFD. */
    filp->f_flags |= file->flags & (LINUX_O_EXCL | LINUX_O_CREAT | LINUX_O_TRUNC | LINUX_O_NOCTTY);
    int rc = chrdev_open(filp->f_inode, filp);
    filp->f_flags &= ~(LINUX_O_EXCL | LINUX_O_CREAT | LINUX_O_TRUNC | LINUX_O_NOCTTY);
    if (rc) {
        kfree(handle);
        return rc;
    }
    handle->cdev = filp->f_inode->i_cdev;
    handle->fops = filp->f_op;
    filp->f_mode |= FMODE_OPENED;
    if ((filp->f_op->read || filp->f_op->read_iter) && (filp->f_mode & FMODE_READ))
        filp->f_mode |= FMODE_CAN_READ;
    if ((filp->f_op->write || filp->f_op->write_iter) && (filp->f_mode & FMODE_WRITE))
        filp->f_mode |= FMODE_CAN_WRITE;
    if (!filp->f_op->llseek) filp->f_mode &= ~FMODE_LSEEK;
    *out = handle;
    return 0;
}
EXPORT_SYMBOL(character_file_open);

void character_file_close(struct character_file *handle, struct task_file *file)
{
    if (!handle) return;
    struct poll_table_entry *watch, *next;
    list_for_each_entry_safe(watch, next, &handle->waiters, list) {
        remove_wait_queue(watch->head, &watch->wait);
        list_del(&watch->list);
        kfree(watch);
    }
    struct file *filp = &file->filp;
    if (filp->f_op->release) filp->f_op->release(filp->f_inode, filp);
    fops_put(filp->f_op);
    filp->private_data = NULL;
    filp->f_op = NULL;
    filp->f_mode &= ~FMODE_OPENED;
    cd_forget(filp->f_inode);
    cdev_put(handle->cdev);
    kfree(handle);
}

short character_file_poll(struct character_file *handle, struct task_file *file, short events)
{
    struct poll_wqueues wait = {
        .pt = {._qproc = poll_queue, ._key = (u16)events | POLLERR | POLLHUP},
        .handle = handle,
    };
    return vfs_poll(&file->filp, &wait.pt) & wait.pt._key;
}

int64_t character_file_ioctl(struct character_file *handle, struct task_struct *task, struct task_file *file,
                             uint64_t request, uint64_t argument)
{
    (void)task;
    if (!handle->fops->unlocked_ioctl) return -ENOTTY;
    return handle->fops->unlocked_ioctl(&file->filp, request, argument);
}

int64_t character_file_seek(struct character_file *handle, struct task_file *file,
                            int64_t offset, unsigned int whence)
{
    struct file *filp = &file->filp;
    if (!(filp->f_mode & FMODE_LSEEK) || !handle->fops->llseek) return -ESPIPE;
    if (whence > 4) return -EINVAL;
    return handle->fops->llseek(filp, offset, whence);
}

/** @brief Enter the driver's iterator method once for an imported vector or scalar. */
static ssize_t character_iter(struct task_struct *task, struct file *filp, struct iov_iter *iter,
                              bool positional, loff_t position, rwf_t flags)
{
    bool writing = iov_iter_rw(iter) == ITER_SOURCE;
    if (!(filp->f_mode & (writing ? FMODE_WRITE : FMODE_READ))) return -EBADF;
    if (positional && !(filp->f_mode & (writing ? FMODE_PWRITE : FMODE_PREAD))) return -ESPIPE;
    struct kiocb iocb = {.ki_filp = filp, .ki_pos = positional ? position : filp->f_pos,
        .ki_flags = iocb_flags(filp) | (writing ? IOCB_WRITE : 0), .native_task = task};
    int ret = kiocb_set_rw_flags(&iocb, flags, writing);
    if (ret) return ret;
    ssize_t (*op)(struct kiocb *, struct iov_iter *) =
        writing ? filp->f_op->write_iter : filp->f_op->read_iter;
    if (!op) return -EINVAL;
    ssize_t done = op(&iocb, iter);
    if (done > 0 && !positional && !(filp->f_mode & FMODE_STREAM)) filp->f_pos = iocb.ki_pos;
    return done;
}


int64_t character_file_read(struct character_file *handle, struct task_struct *task,
                            struct task_file *file, void *buffer, uint64_t length)
{
    struct file *filp = &file->filp;
    if (!(filp->f_mode & FMODE_READ)) return -EBADF;
    if (!handle->fops->read) {
        struct iov_iter iter;
        iov_iter_ubuf(&iter, ITER_DEST, (void *)buffer, length);
        return character_iter(task, filp, &iter, false, 0, 0);
    }
    loff_t pos = filp->f_pos;
    loff_t *ppos = (filp->f_mode & FMODE_STREAM) ? NULL : &pos;
    ssize_t result = handle->fops->read(filp, buffer, length, ppos);
    if (result >= 0 && ppos) filp->f_pos = pos;
    return result;
}

bool character_file_has_readv(const struct character_file *handle)
{
    return handle && handle->fops->read_iter;
}

int64_t character_file_readv(struct character_file *handle, struct task_struct *task,
                             struct task_file *file, const struct iovec *vectors, uint64_t count,
                             bool positional, uint64_t position, uint64_t flags)
{
    if (!character_file_has_readv(handle)) return -EOPNOTSUPP;
    size_t bytes = 0;
    for (uint64_t i = 0; i < count; ++i) bytes += vectors[i].iov_len;
    struct iov_iter iter;
    iov_iter_init(&iter, ITER_DEST, vectors, count, bytes);
    return character_iter(task, &file->filp, &iter, positional, position, flags);
}

int64_t character_file_write(struct character_file *handle, struct task_struct *task,
                            struct task_file *file, const void *buffer, uint64_t length)
{
    struct file *filp = &file->filp;
    if (!(filp->f_mode & FMODE_WRITE)) return -EBADF;
    if (!handle->fops->write) {
        struct iov_iter iter;
        iov_iter_ubuf(&iter, ITER_SOURCE, (void *)buffer, length);
        return character_iter(task, filp, &iter, false, 0, 0);
    }
    loff_t pos = filp->f_pos;
    loff_t *ppos = (filp->f_mode & FMODE_STREAM) ? NULL : &pos;
    ssize_t result = handle->fops->write(filp, buffer, length, ppos);
    if (result >= 0 && ppos) filp->f_pos = pos;
    return result;
}

bool character_file_has_writev(const struct character_file *handle)
{
    return handle && handle->fops->write_iter;
}

int64_t character_file_writev(struct character_file *handle, struct task_struct *task,
                             struct task_file *file, const struct iovec *vectors, uint64_t count,
                             bool positional, uint64_t position, uint64_t flags)
{
    if (!character_file_has_writev(handle)) return -EOPNOTSUPP;
    size_t bytes = 0;
    for (uint64_t i = 0; i < count; ++i) bytes += vectors[i].iov_len;
    struct iov_iter iter;
    iov_iter_init(&iter, ITER_SOURCE, vectors, count, bytes);
    return character_iter(task, &file->filp, &iter, positional, position, flags);
}
