/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/anon_inodes.h>
#include <linux/dma-fence-unwrap.h>
#include <linux/err.h>
#include <linux/export.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/sprintf.h>
#include <linux/string.h>
#include <linux/sync_file.h>
#include <linux/uaccess.h>

static const struct file_operations sync_file_fops;

/** @brief Build an unpublished sync_file with its own reference to the complete fence. */
struct sync_file *sync_file_create(struct dma_fence *fence)
{
    if (!fence) return NULL;
    struct sync_file *sync = kzalloc(sizeof(*sync), GFP_KERNEL);
    if (!sync) return NULL;
    sync->file = anon_inode_getfile("sync_file", &sync_file_fops, sync, O_RDONLY);
    if (IS_ERR(sync->file)) {
        kfree(sync);
        return NULL;
    }
    init_waitqueue_head(&sync->wq);
    INIT_LIST_HEAD(&sync->cb.node);
    INIT_LIST_HEAD(&sync->sync_file_list);
    sync->fence = dma_fence_get(fence);
    return sync;
}
EXPORT_SYMBOL(sync_file_create);

struct dma_fence *sync_file_get_fence(int fd)
{
    struct file *file = fget(fd);
    if (!file) return NULL;
    struct dma_fence *fence = NULL;
    if (file->f_op == &sync_file_fops) {
        struct sync_file *sync = file->private_data;
        fence = dma_fence_get(sync->fence);
    }
    fput(file);
    return fence;
}
EXPORT_SYMBOL(sync_file_get_fence);

char *sync_file_get_name(struct sync_file *sync, char *buf, int len)
{
    if (len <= 0) return buf;
    struct dma_fence *f = sync->fence;
    if (sync->user_name[0]) strscpy(buf, sync->user_name, len);
    else snprintf(buf, len, "%s-%s%llu-%lld", f->ops->get_driver_name(f),
                  f->ops->get_timeline_name(f), (unsigned long long)f->context, (long long)f->seqno);
    return buf;
}

static void wake_sync_file(struct dma_fence *fence, struct dma_fence_cb *cb)
{
    (void)fence;
    struct sync_file *sync = container_of(cb, struct sync_file, cb);
    wake_up_all(&sync->wq);
}

static __poll_t sync_file_poll(struct file *file, poll_table *wait)
{
    struct sync_file *sync = file->private_data;
    poll_wait(file, &sync->wq, wait);
    if (!poll_does_not_wait(wait) &&
        !(__atomic_fetch_or(&sync->flags, 1UL << POLL_ENABLED, __ATOMIC_ACQ_REL) & (1UL << POLL_ENABLED))) {
        if (dma_fence_add_callback(sync->fence, &sync->cb, wake_sync_file))
            wake_up_all(&sync->wq);
    }
    return dma_fence_is_signaled(sync->fence) ? POLLIN : 0;
}

static int sync_file_release(struct inode *inode, struct file *file)
{
    (void)inode;
    struct sync_file *sync = file->private_data;
    if (sync->flags & (1UL << POLL_ENABLED))
        dma_fence_remove_callback(sync->fence, &sync->cb);
    dma_fence_put(sync->fence);
    kfree(sync);
    return 0;
}

static long merge_files(struct sync_file *sync, void __user *arg)
{
    int fd = get_unused_fd_flags(O_CLOEXEC);
    if (fd < 0) return fd;
    struct sync_merge_data data;
    int ret = -EFAULT;
    if (copy_from_user(&data, arg, sizeof(data))) goto fail;
    ret = -EINVAL;
    if (data.flags || data.pad) goto fail;
    struct dma_fence *other = sync_file_get_fence(data.fd2);
    ret = -ENOENT;
    if (!other) goto fail;
    struct dma_fence *merged = dma_fence_unwrap_merge(sync->fence, other);
    dma_fence_put(other);
    ret = -ENOMEM;
    if (!merged) goto fail;
    struct sync_file *out = sync_file_create(merged);
    dma_fence_put(merged);
    if (!out) goto fail;
    data.name[sizeof(data.name) - 1] = 0;
    strscpy(out->user_name, data.name, sizeof(out->user_name));
    data.fence = fd;
    if (copy_to_user(arg, &data, sizeof(data))) {
        fput(out->file);
        ret = -EFAULT;
        goto fail;
    }
    fd_install(fd, out->file);
    return 0;
fail:
    put_unused_fd(fd);
    return ret;
}

static long file_info(struct sync_file *sync, void __user *arg)
{
    struct sync_file_info info;
    if (copy_from_user(&info, arg, sizeof(info))) return -EFAULT;
    if (info.flags || info.pad) return -EINVAL;
    struct dma_fence_unwrap iter;
    struct dma_fence *f;
    unsigned int count = 0;
    dma_fence_unwrap_for_each(f, &iter, sync->fence) ++count;
    if (!info.num_fences) {
        info.status = dma_fence_get_status(sync->fence);
    } else {
        if (info.num_fences < count) return -EINVAL;
        info.status = 1;
        struct sync_fence_info *items = kcalloc(count, sizeof(*items), GFP_KERNEL);
        if (!items) return -ENOMEM;
        count = 0;
        dma_fence_unwrap_for_each(f, &iter, sync->fence) {
            struct sync_fence_info *item = &items[count++];
            strscpy(item->obj_name, f->ops->get_timeline_name(f), sizeof(item->obj_name));
            strscpy(item->driver_name, f->ops->get_driver_name(f), sizeof(item->driver_name));
            item->status = dma_fence_get_status(f);
            if (item->status) item->timestamp_ns = dma_fence_timestamp(f);
            if (info.status > 0) info.status = item->status;
        }
        bool failed = copy_to_user((void __user *)(uintptr_t)info.sync_fence_info, items,
                                   count * sizeof(*items));
        kfree(items);
        if (failed) return -EFAULT;
    }
    info.num_fences = count;
    __builtin_memset(info.name, 0, sizeof(info.name));
    sync_file_get_name(sync, info.name, sizeof(info.name));
    return copy_to_user(arg, &info, sizeof(info)) ? -EFAULT : 0;
}

static long sync_file_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    struct sync_file *sync = file->private_data;
    void __user *user = (void __user *)arg;
    switch (cmd) {
    case SYNC_IOC_MERGE:
        return merge_files(sync, user);
    case SYNC_IOC_FILE_INFO:
        return file_info(sync, user);
    case SYNC_IOC_SET_DEADLINE: {
        struct sync_set_deadline hint;
        if (copy_from_user(&hint, user, sizeof(hint))) return -EFAULT;
        if (hint.pad) return -EINVAL;
        dma_fence_set_deadline(sync->fence, ns_to_ktime(hint.deadline_ns));
        return 0;
    }
    default:
        return -ENOTTY;
    }
}

static const struct file_operations sync_file_fops = {
    .release = sync_file_release, .poll = sync_file_poll, .unlocked_ioctl = sync_file_ioctl,
};
