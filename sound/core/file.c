/* SPDX-License-Identifier: Apache-2.0 */
#include "audio.h"
#include <linux/fs.h>
#include <reliefnt/sched.h>
#include <linux/errno.h>
#include <linux/mm.h>
#include "mapping.h"
#include <linux/poll.h>
#include <sound/pcm.h>
#include "card.h"
#include "sound.h"
#include "usercopy.h"

static int snd_pcm_open(struct inode *inode, struct file *file)
{
    unsigned int minor = iminor(inode);
    bool capture = SNDRV_MINOR_DEVICE(minor) >= SNDRV_MINOR_PCM_CAPTURE;
    int type = capture ? SNDRV_DEVICE_TYPE_PCM_CAPTURE : SNDRV_DEVICE_TYPE_PCM_PLAYBACK;
    struct snd_pcm *pcm = snd_lookup_minor_data(minor, type);
    if (!pcm) return -ENODEV;
    struct snd_card *card = pcm->card;
    int err = audio_device_open(sched_current_task(), file, audio_card_token(card), pcm->device,
                                capture ? AUDIO_CAPTURE : AUDIO_PLAYBACK);
    snd_card_unref(card);
    if (!err) file->f_mode &= ~(FMODE_PREAD | FMODE_PWRITE);
    return err;
}

static int snd_timer_open(struct inode *inode, struct file *file)
{
    int err = audio_timer_open(sched_current_task(), file);
    return err ? err : nonseekable_open(inode, file);
}

static int snd_oss_open(struct inode *inode, struct file *file)
{
    unsigned int minor = iminor(inode);
    struct snd_card *card = snd_card_ref(SNDRV_MINOR_OSS_CARD(minor));
    if (!card) return -ENODEV;
    uint32_t token = audio_card_token(card);
    int err = audio_oss_open(sched_current_task(), file, token);
    snd_card_unref(card);
    return err ? err : nonseekable_open(inode, file);
}

static unsigned int snd_io_count(size_t count)
{
    return count > UINT32_MAX ? UINT32_MAX : (unsigned int)count;
}

/** @brief Transfer the PCM generation lease to the VM only after adoption. */
static int audio_mmap(struct file *filp, struct vm_area_struct *vma)
{
    if (!filp->private_data || vma->vm_pgoff > (UINT64_MAX >> PAGE_SHIFT))
        return -EINVAL;
    struct audio_pcm_mmap backing = {0};
    int ret = audio_device_mmap(sched_current_task(), filp, vma->vm_pgoff << PAGE_SHIFT,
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

static int snd_pcm_release(struct inode *inode, struct file *file)
{
    (void)inode;
    return audio_device_close(file);
}

static long snd_pcm_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    return audio_device_ioctl(sched_current_task(), file, cmd, arg);
}

static __poll_t snd_pcm_poll(struct file *file, poll_table *wait)
{
    return audio_device_poll(file, poll_requested_events(wait));
}

static ssize_t snd_pcm_read(struct file *file, char __user *buf, size_t count, loff_t *pos)
{
    (void)pos;
    return audio_device_read(sched_current_task(), file, buf, snd_io_count(count));
}

static ssize_t snd_pcm_write(struct file *file, const char __user *buf, size_t count, loff_t *pos)
{
    (void)pos;
    return audio_device_write(sched_current_task(), file, buf, snd_io_count(count));
}

const struct file_operations snd_pcm_f_ops = {
    .owner = THIS_MODULE,
    .open = snd_pcm_open,
    .release = snd_pcm_release,
    .unlocked_ioctl = snd_pcm_ioctl,
    .poll = snd_pcm_poll,
    .read = snd_pcm_read,
    .write = snd_pcm_write,
    .mmap = audio_mmap,
};

static int snd_timer_release(struct inode *inode, struct file *file)
{
    (void)inode;
    return audio_timer_close(file);
}

static long snd_timer_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    return audio_timer_ioctl(sched_current_task(), file, cmd, arg);
}

static __poll_t snd_timer_poll(struct file *file, poll_table *wait)
{
    return audio_timer_poll(file, poll_requested_events(wait));
}

static ssize_t snd_timer_read(struct file *file, char __user *buf, size_t count, loff_t *pos)
{
    (void)pos;
    return audio_timer_read(sched_current_task(), file, buf, snd_io_count(count));
}

const struct file_operations snd_timer_f_ops = {
    .owner = THIS_MODULE,
    .open = snd_timer_open,
    .release = snd_timer_release,
    .unlocked_ioctl = snd_timer_ioctl,
    .poll = snd_timer_poll,
    .read = snd_timer_read,
};

static int snd_pcm_oss_release(struct inode *inode, struct file *file)
{
    (void)inode;
    return audio_oss_close(file);
}

static long snd_pcm_oss_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    return audio_oss_ioctl(sched_current_task(), file, cmd, arg);
}

static __poll_t snd_pcm_oss_poll(struct file *file, poll_table *wait)
{
    return audio_oss_poll(file, poll_requested_events(wait));
}

static ssize_t snd_pcm_oss_read(struct file *file, char __user *buf, size_t count, loff_t *pos)
{
    (void)pos;
    return audio_oss_read(sched_current_task(), file, buf, snd_io_count(count));
}

static ssize_t snd_pcm_oss_write(struct file *file, const char __user *buf, size_t count, loff_t *pos)
{
    (void)pos;
    return audio_oss_write(sched_current_task(), file, buf, snd_io_count(count));
}

const struct file_operations snd_pcm_oss_f_ops = {
    .owner = THIS_MODULE,
    .open = snd_oss_open,
    .release = snd_pcm_oss_release,
    .unlocked_ioctl = snd_pcm_oss_ioctl,
    .poll = snd_pcm_oss_poll,
    .read = snd_pcm_oss_read,
    .write = snd_pcm_oss_write,
};
