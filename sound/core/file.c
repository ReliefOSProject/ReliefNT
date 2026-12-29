/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/audio.h>
#include <reliefnt/chrdev.h>
#include <reliefnt/sched.h>
#include <linux/errno.h>
#include <linux/mm.h>
#include "mapping.h"
#include "services.h"
#include "usercopy.h"

/** @brief Release the selected sound backend while the provider is pinned.
 * Existing PCM mappings retain independent backing references. Also used to
 * unwind a partial open, for which VFS does not issue a release callback.
 */
static int audio_release(struct inode *inode, struct file *filp)
{
    (void)inode;
    struct task_file *file = task_file_from_filp(filp);
    if (file->audio_file) (void)audio_device_close(file);
    if (file->audio_control_file) (void)audio_control_close(file);
    if (file->audio_mixer_file) (void)audio_mixer_close(file);
    if (file->audio_timer_file) (void)audio_timer_close(file);
    if (file->audio_oss_file) (void)audio_oss_close(file);
    filp->private_data = NULL;
    return 0;
}

/** @brief Select the actual ALSA/OSS inode and retain its one per-open state. */
static int audio_open(struct inode *inode, struct file *filp)
{
    struct task *task = sched_current_task();
    struct task_file *file = task_file_from_filp(filp);
    int ret;
    if (file->node.flags & STORAGE_NODE_FLAG_AUDIO_PCM) {
        ret = audio_device_open(task, file);
        filp->private_data = file->audio_file;
    } else if (file->node.flags & STORAGE_NODE_FLAG_AUDIO_CONTROL) {
        ret = audio_control_open(task, file);
        filp->private_data = file->audio_control_file;
    } else if (file->node.flags & STORAGE_NODE_FLAG_AUDIO_MIXER) {
        ret = audio_mixer_open(task, file);
        filp->private_data = file->audio_mixer_file;
    } else if (file->node.flags & STORAGE_NODE_FLAG_AUDIO_TIMER) {
        ret = audio_timer_open(task, file);
        filp->private_data = file->audio_timer_file;
    } else if (file->node.first_cluster == STORAGE_DEV_KIND_AUDIO) {
        ret = audio_oss_open(task, file);
        filp->private_data = file->audio_oss_file;
    } else {
        return -ENODEV;
    }
    if (ret) {
        audio_release(inode, filp);
        return ret;
    }
    filp->f_mode &= ~(FMODE_PREAD | FMODE_PWRITE);
    return 0;
}

static ssize_t audio_read(struct file *filp, char __user *buffer, size_t length, loff_t *pos)
{
    (void)pos;
    struct task *task = sched_current_task();
    struct task_file *file = task_file_from_filp(filp);
    uint32_t count = length > UINT32_MAX ? UINT32_MAX : (uint32_t)length;
    if (file->audio_file) return audio_device_read(task, file, buffer, count);
    if (file->audio_control_file) return audio_control_read_user(task, filp->private_data, buffer, count);
    if (file->audio_timer_file) return audio_timer_read(task, file, buffer, count);
    if (file->audio_oss_file) return audio_oss_read(task, file, buffer, count);
    return -EBADF;
}

static ssize_t audio_write(struct file *filp, const char __user *buffer, size_t length, loff_t *pos)
{
    (void)pos;
    struct task *task = sched_current_task();
    struct task_file *file = task_file_from_filp(filp);
    uint32_t count = length > UINT32_MAX ? UINT32_MAX : (uint32_t)length;
    if (file->audio_file) return audio_device_write(task, file, buffer, count);
    if (file->audio_oss_file) return audio_oss_write(task, file, buffer, count);
    return -EBADF;
}

static long audio_ioctl(struct file *filp, unsigned int request, unsigned long argument)
{
    struct task *task = sched_current_task();
    struct task_file *file = task_file_from_filp(filp);
    if (file->audio_file) return audio_device_ioctl(task, file, request, argument);
    if (file->audio_control_file) return audio_control_ioctl(task, file, request, argument);
    if (file->audio_mixer_file) return audio_mixer_ioctl(task, file, request, argument);
    if (file->audio_timer_file) return audio_timer_ioctl(task, file, request, argument);
    if (file->audio_oss_file) return audio_oss_ioctl(task, file, request, argument);
    return -ENOTTY;
}

static __poll_t audio_poll(struct file *filp, poll_table *wait)
{
    struct task_file *file = task_file_from_filp(filp);
    short events = (short)poll_requested_events(wait);
    if (file->audio_file) return audio_device_poll(file, events);
    if (file->audio_control_file) return audio_control_poll_file(filp->private_data, events);
    if (file->audio_mixer_file) return audio_mixer_poll(file, events);
    if (file->audio_timer_file) return audio_timer_poll(file, events);
    return audio_oss_poll(file, events);
}

static loff_t audio_llseek(struct file *filp, loff_t offset, int whence)
{
    struct task_file *file = task_file_from_filp(filp);
    if (file->audio_file) return audio_device_seek(file, offset, whence, NULL);
    if (file->audio_timer_file) return audio_timer_seek(file, offset, whence, NULL);
    return file->audio_oss_file ? -EINVAL : -ESPIPE;
}

/** @brief Transfer the PCM generation lease to the VM only after adoption. */
static int audio_mmap(struct file *filp, struct vm_area_struct *vma)
{
    struct task_file *file = task_file_from_filp(filp);
    if (!file->audio_file || vma->vm_pgoff > (UINT64_MAX >> PAGE_SHIFT))
        return -EINVAL;
    struct audio_pcm_mmap backing = {0};
    int ret = audio_device_mmap(sched_current_task(), file, vma->vm_pgoff << PAGE_SHIFT,
                                vma->vm_end - vma->vm_start,
                                vma->vm_flags & (VM_READ | VM_WRITE | VM_EXEC), &backing);
    if (ret) return ret;
    ret = audio_mapping_adopt(&backing, &vma->native_mapping);
    if (ret) {
        audio_pcm_mmap_release(backing.pcm, backing.region);
        return ret;
    }
    vm_flags_clear(vma, VM_MAYEXEC);
    if (backing.region == AUDIO_PCM_MMAP_STATUS) vm_flags_clear(vma, VM_MAYWRITE);
    vm_flags_set(vma, VM_DONTEXPAND | VM_DONTDUMP);
    return 0;
}

static const struct file_operations audio_fops = {
    .owner = THIS_MODULE, .open = audio_open, .release = audio_release,
    .read = audio_read, .write = audio_write, .unlocked_ioctl = audio_ioctl,
    .poll = audio_poll, .llseek = audio_llseek, .mmap = audio_mmap,
};
static const struct character_device_registration audio_alsa_registration = {
    .major = 116, .count = 1048576, .owner = THIS_MODULE, .fops = &audio_fops,
};
static const struct character_device_registration audio_oss_registration = {
    .major = 14, .count = 1048576, .owner = THIS_MODULE, .fops = &audio_fops,
};
/** @brief Register the real sound core's standard character namespaces.
 * @return Zero or native registration errno with the first range rolled back.
 * Init task context; registrations do not create self module references.
 */
static int audio_character_init(void)
{
    int rc=character_device_register(&audio_alsa_registration);if(rc)return rc;
    rc=character_device_register(&audio_oss_registration);
    if(!rc) {
        rc=audio_core_services_start();
        if(rc)(void)character_device_unregister(&audio_oss_registration);
    }
    if(rc)(void)character_device_unregister(&audio_alsa_registration);
    return rc;
}
/** @brief Remove sound character admission after all OFDs have drained.
 * Task context; ledger STOP may already have removed these exact registrations.
 * No backing/page release or hardware callbacks occur in this adapter.
 */
static void audio_character_exit(void)
{
    audio_core_services_stop();
    (void)character_device_unregister(&audio_oss_registration);
    (void)character_device_unregister(&audio_alsa_registration);
}
subsys_initcall(audio_character_init);
module_exit(audio_character_exit);
MODULE_LICENSE("Apache-2.0");
MODULE_DESCRIPTION("ReliefNT ALSA and OSS sound core");
