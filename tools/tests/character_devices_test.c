/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/cdev.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/poll.h>
#include <linux/rcupdate.h>
#include <linux/uio.h>
#include <reliefnt/chrdev.h>
#include <reliefnt/kthread.h>
#include <reliefnt/sched.h>
#include <reliefnt/task/types.h>
#include <reliefnt/usercopy.h>
#include "../../kernel/module/internal.h"
#include "../../kernel/workqueue/internal.h"

#define TEST_MAJOR 116u
#define TEST_MINORS 256u

extern initcall_t test_chrdev_init[];
static struct module owner;
static unsigned int opens, releases, unload_stage;
static bool reject_open;
static size_t allocated;
static int fail_after = -1;

void *kernel_malloc(size_t bytes)
{
    if (fail_after == 0) return NULL;
    if (fail_after > 0) --fail_after;
    void *memory = calloc(1, bytes);
    if (memory) ++allocated;
    return memory;
}

void kernel_free(void *memory)
{
    if (!memory) return;
    assert(allocated);
    --allocated;
    free(memory);
}

void module_memory_free(struct module_memory *memory)
{
    assert(!memory);
}

/* This provider submits no work or RCU callbacks. Check the teardown order. */
void workqueue_cancel_module(struct module *module)
{
    assert(module == &owner && !owner.runtime->users && unload_stage == 0);
    unload_stage = 1;
}

void rcu_barrier(void)
{
    assert(unload_stage == 1);
    unload_stage = 2;
}

void mutex_lock(struct mutex *lock)
{
    assert(!atomic_long_read(&lock->owner));
    atomic_long_set(&lock->owner, 1);
}

void mutex_unlock(struct mutex *lock)
{
    assert(atomic_long_read(&lock->owner) == 1);
    atomic_long_set(&lock->owner, 0);
}

struct task_struct *sched_current_task(void)
{
    return NULL;
}

struct kthread *kthread_current(void)
{
    return NULL;
}

int user_copy_to_task(struct task_struct *task, uint64_t destination, const void *source,
                      uint64_t size)
{
    assert(!task);
    memcpy((void *)(uintptr_t)destination, source, size);
    return 0;
}

int user_copy_from_task(struct task_struct *task, void *destination, uint64_t source,
                        uint64_t size)
{
    assert(!task);
    memcpy(destination, (const void *)(uintptr_t)source, size);
    return 0;
}

/* Device-number registration does not create kobjects in sysfs or wait for I/O. */
void sysfs_remove_dir(struct kobject *obj)
{
    (void)obj;
    abort();
}

int kobject_uevent(struct kobject *obj, enum kobject_action action)
{
    (void)obj;
    (void)action;
    abort();
}

void kernel_poll_readiness_notify(void)
{
    abort();
}

static int device_open(struct inode *inode, struct file *file)
{
    assert(inode == file->f_inode && MAJOR(inode->i_rdev) == TEST_MAJOR);
    assert(file->f_flags & LINUX_O_NOCTTY);
    /* The character-map locks must be dropped before invoking the driver. */
    assert(register_chrdev_region(inode->i_rdev, 1, "overlap") == -EBUSY);
    ++opens;
    if (reject_open) return -EIO;
    file->private_data = inode;
    return 0;
}

static int device_release(struct inode *inode, struct file *file)
{
    assert(file->private_data == inode);
    assert(owner.runtime->users == 2);
    ++releases;
    return 0;
}

static long device_ioctl(struct file *file, unsigned int request, unsigned long argument)
{
    assert(file->private_data == file->f_inode);
    return request + argument;
}

static ssize_t device_read_iter(struct kiocb *iocb, struct iov_iter *iter)
{
    static const char payload[] = "abcd";
    assert(iocb->ki_filp->private_data == iocb->ki_filp->f_inode);
    size_t copied = copy_to_iter(payload, sizeof(payload) - 1, iter);
    iocb->ki_pos += copied;
    return copied;
}

static const struct file_operations operations = {
    .owner = &owner, .open = device_open, .release = device_release,
    .unlocked_ioctl = device_ioctl, .read_iter = device_read_iter,
};

static int open_device(dev_t dev, struct task_file *file, struct character_file **handle)
{
    memset(file, 0, sizeof(*file));
    file->flags = LINUX_O_RDWR | LINUX_O_NOCTTY;
    atomic_long_set(&file->filp.f_count, 1);
    return character_file_open(new_encode_dev(dev), NULL, file, handle);
}

int main(void)
{
    assert(!test_chrdev_init[0]());
    const size_t core_allocations = allocated;
    const dev_t dev = MKDEV(TEST_MAJOR, 127);
    struct task_file file, second_file;
    struct character_file *handle = NULL, *second_handle = NULL;

    struct module_runtime *runtime = kernel_malloc(sizeof(*runtime));
    assert(runtime);
    strcpy(owner.name, "chr_provider");
    strcpy(runtime->name, owner.name);
    owner.runtime = runtime;
    runtime->owner = &owner;
    runtime->state = MODULE_COMING;
    runtime->init_succeeded = true;
    module_list = runtime;

    for (int fail = 0; fail < 3; ++fail) {
        fail_after = fail;
        assert(__register_chrdev(TEST_MAJOR, 0, TEST_MINORS, owner.name, &operations) == -ENOMEM);
        fail_after = -1;
        assert(open_device(dev, &file, &handle) == -ENXIO && !handle);
        assert(allocated == core_allocations + 1);
    }
    assert(!__register_chrdev(TEST_MAJOR, 0, TEST_MINORS, owner.name, &operations));
    assert(__register_chrdev(TEST_MAJOR, 1, 1, owner.name, &operations) == -EBUSY);
    assert(open_device(dev, &file, &handle) == -ENXIO && !handle && !runtime->users);
    runtime->state = MODULE_LIVE;

    reject_open = true;
    assert(open_device(dev, &file, &handle) == -EIO && !handle);
    assert(!file.filp.f_op && !file.filp.private_data && !runtime->users && releases == 0);
    reject_open = false;
    fail_after = 0;
    assert(open_device(dev, &file, &handle) == -ENOMEM && !handle && !runtime->users);
    fail_after = -1;
    assert(open_device(MKDEV(TEST_MAJOR, TEST_MINORS), &file, &handle) == -ENXIO && !handle);

    assert(!open_device(dev, &file, &handle) && handle && runtime->users == 2);
    assert(!(file.filp.f_flags & LINUX_O_NOCTTY));
    assert(module_unload(owner.name, 0) == -EWOULDBLOCK);
    __unregister_chrdev(TEST_MAJOR, 0, TEST_MINORS, owner.name);
    assert(open_device(dev, &second_file, &second_handle) == -ENXIO && !second_handle);
    assert(module_unload(owner.name, 0) == -EWOULDBLOCK);
    assert(character_file_ioctl(handle, NULL, &file, 7, 9) == 16);
    assert(character_file_poll(handle, &file, POLLIN | POLLOUT) == (POLLIN | POLLOUT));
    assert(character_file_seek(handle, &file, 0, 0) == -ESPIPE);
    assert(character_file_has_readv(handle) && !character_file_has_writev(handle));
    assert(character_file_write(handle, NULL, &file, "a", 1) == -EINVAL);
    char first[2], second[2];
    const struct iovec vectors[] = {{first, sizeof(first)}, {second, sizeof(second)}};
    assert(character_file_readv(handle, NULL, &file, vectors, 2, true, 31, 0) == 4);
    assert(file.filp.f_pos == 0);
    assert(!memcmp(first, "ab", 2) && !memcmp(second, "cd", 2));
    assert(character_file_read(handle, NULL, &file, first, 2) == 2);
    assert(file.filp.f_pos == 2 && !memcmp(first, "ab", 2));
    character_file_close(handle, &file);
    assert(!runtime->users && opens == 2 && releases == 1);
    assert(!module_unload(owner.name, 0) && !module_list && !owner.runtime && unload_stage == 2);

    assert(register_chrdev_region(dev, 0, "bad") == -EINVAL);
    assert(register_chrdev_region(MKDEV(CHRDEV_MAJOR_MAX, 0), 1, "bad") == -EINVAL);
    dev_t invalid;
    assert(alloc_chrdev_region(&invalid, MINORMASK, 2, "bad") == -EINVAL);
    static const struct file_operations scalar_operations = {0};
    int major = __register_chrdev(0, 0, 1, "built-in", &scalar_operations);
    assert(major > 0);
    assert(!open_device(MKDEV(major, 0), &file, &handle));
    assert(!character_file_has_readv(handle));
    assert(character_file_readv(handle, NULL, &file, vectors, 2, false, 0, 0) == -EOPNOTSUPP);
    character_file_close(handle, &file);
    __unregister_chrdev(major, 0, 1, "built-in");
    assert(allocated == core_allocations);
    puts("PASS cdev registration, module pins, per-open dispatch and allocation rollback");
}
