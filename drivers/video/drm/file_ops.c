/* SPDX-License-Identifier: Apache-2.0 */
#include "file_ops.h"
#include "services.h"
#include "drm_internal.h"
#include <reliefnt/file.h>
#include <reliefnt/drm.h>
#include <reliefnt/sched.h>
#include <reliefnt/syscall.h>
#include <reliefnt/syscall_internal.h>
#include <linux/errno.h>
#include <linux/uio.h>
#include "sync.h"

/* The native VFS pins the stable OFD and module before calling open.
 * Anonymous DMA-BUF and sync files have already acquired their own state. */
int drm_open(struct inode *inode, struct file *filp)
{
    struct task_file *file = task_file_from_filp(filp);
    if (file->drm_prime_file) {
        drm_prime_file_open(file, filp);
        return 0;
    }
    if (file->kind == TASK_FILE_KIND_DRM_SYNC) {
        filp->private_data = (void *)(uintptr_t)file->aux;
        return nonseekable_open(inode, filp);
    }
    int rc = drm_file_open_minor(sched_current_task(), file, iminor(inode));
    if (!rc)
        filp->private_data = file->drm_file;
    return rc;
}

int drm_release(struct inode *inode, struct file *filp)
{
    (void)inode;
    struct task_file *file = task_file_from_filp(filp);
    drm_sync_close(file);
    drm_prime_file_close(file);
    drm_file_close(file);
    filp->private_data = NULL;
    return 0;
}

ssize_t drm_read(struct file *filp, char __user *buffer, size_t length, loff_t *position)
{
    (void)position;
    struct task_file *file = task_file_from_filp(filp);
    if (file->kind == TASK_FILE_KIND_DRM_SYNC)
        return -EINVAL;
    if (file->drm_prime_file)
        return drm_prime_file_rw(file, false);
    return drm_event_read(sched_current_task(), file, (uintptr_t)buffer, length);
}

static ssize_t drm_write(struct file *filp, const char __user *buffer, size_t length, loff_t *position)
{
    (void)buffer;
    (void)length;
    (void)position;
    struct task_file *file = task_file_from_filp(filp);
    return file->drm_prime_file ? drm_prime_file_rw(file, true) : -EINVAL;
}

long drm_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
    struct task_file *file = task_file_from_filp(filp);
    if (file->kind == TASK_FILE_KIND_DRM_SYNC)
        return drm_sync_ioctl(sched_current_task(), file, cmd, arg);
    return drm_fd_ioctl(sched_current_task(), file, cmd, arg);
}

__poll_t drm_poll(struct file *filp, struct poll_table_struct *wait)
{
    struct task_file *file = task_file_from_filp(filp);
    uint16_t events = poll_requested_events(wait);
    if (file->kind == TASK_FILE_KIND_DRM_SYNC)
        return drm_sync_poll(file, events);
    return file->drm_prime_file ? drm_prime_file_poll(file, events) : drm_file_poll(file, events);
}

static loff_t drm_llseek(struct file *filp, loff_t offset, int whence)
{
    struct task_file *file = task_file_from_filp(filp);
    if (file->drm_prime_file)
        return drm_prime_file_llseek(file, offset, whence);
    return noop_llseek(filp, offset, whence);
}

/** @brief Delegate card vectors while retaining opaque PRIME's byte-I/O policy.
 * @param task Caller. @param file Original OFD. @param vectors Imported array.
 * @param count Vector count. @param positional Select explicit offset semantics.
 * @param position Explicit offset. @param flags Linux RWF flags.
 * @return Bytes/backend errno. Execution-owned, borrowed vectors and pinned code;
 * no registry lock spans event waits or user copying.
 */
static int64_t drm_character_readv(struct task *task,struct task_file *file,const struct iovec *vectors,
                                  uint64_t count,bool positional,uint64_t position,uint64_t flags)
{
    if(file->kind==TASK_FILE_KIND_DRM_SYNC)return positional ? -ESPIPE : -EINVAL;
    if(!file->drm_prime_file)return drm_event_readv(task,file,vectors,count,positional,position,flags);
    if(flags)return -EOPNOTSUPP;
    for(uint64_t i=0;i<count;++i)if(vectors[i].iov_len)return drm_prime_file_rw(file,false);
    return 0;
}
static const struct file_operations drm_fops = {
    .owner = THIS_MODULE,
    .open = drm_open,
    .release = drm_release,
    .read = drm_read,
    .write = drm_write,
    .unlocked_ioctl = drm_ioctl,
    .poll = drm_poll,
    .llseek = drm_llseek,
    .mmap = drm_gem_mmap,
};
static const struct character_file_operations drm_character_operations = {
    .readv = drm_character_readv,
};
static const struct character_device_registration drm_character_registration = {
    .major = 226, .count = 256, .owner = THIS_MODULE,
    .operations = &drm_character_operations, .fops = &drm_fops,
};
/** @brief Acquire the exact DRM provider for a constructed anonymous OFD.
 * @param task Execution-owned caller. @param file Unpublished PRIME or sync_file OFD.
 * @return Zero or errno, new handle owned by file on success; on failure the
 * generic callback may have already closed PRIME state. No registry lock spans
 * allocation/callbacks; provider reference precedes fd publication/promotion.
 */
int drm_character_attach_anonymous(struct task *task,struct task_file *file)
{return character_file_open_fd(226u<<8,task,file);}
/** @brief Publish DRM's standard major after the heap and core registries exist.
 * @return Zero or registration errno. Init task context, no self module pin;
 * framebuffer discovery is copied here; no early optional DRM call is needed.
 */
static int drm_character_init(void)
{
    int rc=character_device_register(&drm_character_registration);if(rc)return rc;
    rc=drm_core_services_start();
    if(rc)(void)character_device_unregister(&drm_character_registration);
    return rc;
}
/** @brief Close admission after the last OFD has released its provider pin.
 * Task context; the module ledger may already have unlinked the exact range.
 * No hardware operation, allocation or graph/module lock occurs here.
 */
static void drm_character_exit(void)
{drm_core_services_stop();(void)character_device_unregister(&drm_character_registration);}
module_init(drm_character_init);
module_exit(drm_character_exit);
MODULE_LICENSE("Apache-2.0");
MODULE_DESCRIPTION("ReliefNT DRM/KMS provider");
#ifndef MODULE
/* Built-ins do not pass their device tables through module file2alias. */
#ifdef CONFIG_DRM_VIRTIO_GPU
MODULE_ALIAS("pci:v00001AF4d00001050sv*sd*bc*sc*i*");
#endif
#ifdef CONFIG_DRM_INTEL_HD520
MODULE_ALIAS("pci:v00008086d00001916sv*sd*bc03sc*i*");
#endif
#ifdef CONFIG_DRM_VMWARE_SVGA
MODULE_ALIAS("pci:v000015ADd00000405sv*sd*bc*sc*i*");
#endif
#endif
