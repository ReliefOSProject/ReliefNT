/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/array_size.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/export.h>
#include <linux/sound.h>
#include <linux/sprintf.h>
#include <sound/core.h>
#include <sound/pcm.h>
#include "sound.h"

static struct snd_minor *snd_minors[SNDRV_OS_MINORS];
static DEFINE_MUTEX(sound_mutex);
static struct device *timer_dev;

/** @brief Resolve a live ALSA minor. Card-bound objects hold a card reference for the caller. */
void *snd_lookup_minor_data(unsigned int minor, int type)
{
    if (minor >= ARRAY_SIZE(snd_minors)) return NULL;
    mutex_lock(&sound_mutex);
    struct snd_minor *entry = snd_minors[minor];
    void *data = NULL;
    if (entry && entry->type == type &&
        (!entry->card_ptr || get_device(&entry->card_ptr->card_dev)))
        data = entry->private_data;
    mutex_unlock(&sound_mutex);
    return data;
}
EXPORT_SYMBOL(snd_lookup_minor_data);

static int snd_open(struct inode *inode, struct file *file)
{
    unsigned int minor = iminor(inode);
    if (minor >= ARRAY_SIZE(snd_minors)) return -ENODEV;
    mutex_lock(&sound_mutex);
    struct snd_minor *entry = snd_minors[minor];
    const struct file_operations *ops = entry ? fops_get(entry->f_ops) : NULL;
    mutex_unlock(&sound_mutex);
    if (!ops) return -ENODEV;
    replace_fops(file, ops);
    return ops->open ? ops->open(inode, file) : 0;
}

static const struct file_operations snd_fops = {
    .owner = THIS_MODULE, .open = snd_open,
};

static int snd_kernel_minor(int type, const struct snd_card *card, int dev)
{
    if (type == SNDRV_DEVICE_TYPE_TIMER || type == SNDRV_DEVICE_TYPE_SEQUENCER) return type;
    if (!card || (unsigned int)card->number >= SNDRV_CARDS || dev < 0) return -EINVAL;
    switch (type) {
    case SNDRV_DEVICE_TYPE_CONTROL: dev = 0; break;
    case SNDRV_DEVICE_TYPE_COMPRESS: if (dev >= 2) return -EINVAL; break;
    case SNDRV_DEVICE_TYPE_HWDEP: if (dev >= 4) return -EINVAL; break;
    case SNDRV_DEVICE_TYPE_RAWMIDI:
    case SNDRV_DEVICE_TYPE_PCM_PLAYBACK:
    case SNDRV_DEVICE_TYPE_PCM_CAPTURE:
        if (dev >= 8) return -EINVAL;
        break;
    default: return -EINVAL;
    }
    return SNDRV_MINOR(card->number, type + dev);
}

int snd_register_device(int type, struct snd_card *card, int dev,
                        const struct file_operations *ops, void *data, struct device *device)
{
    if (!device || !ops) return -EINVAL;
    int minor = snd_kernel_minor(type, card, dev);
    if (minor < 0) return minor;
    struct snd_minor *entry = kzalloc(sizeof(*entry), GFP_KERNEL);
    if (!entry) return -ENOMEM;
    *entry = (struct snd_minor){
        .type = type, .card = card ? card->number : -1, .device = dev,
        .f_ops = ops, .private_data = data, .dev = device, .card_ptr = card,
    };
    mutex_lock(&sound_mutex);
    int err = -EBUSY;
    if (!snd_minors[minor]) {
        device->devt = MKDEV(SNDRV_MAJOR, minor);
        err = device_add(device);
        if (!err) snd_minors[minor] = entry;
    }
    mutex_unlock(&sound_mutex);
    if (err) kfree(entry);
    return err;
}
EXPORT_SYMBOL(snd_register_device);

int snd_unregister_device(struct device *dev)
{
    if (!dev) return -EINVAL;
    unsigned int minor = MINOR(dev->devt);
    if (minor >= ARRAY_SIZE(snd_minors)) return -EINVAL;
    mutex_lock(&sound_mutex);
    struct snd_minor *entry = snd_minors[minor];
    if (!entry || entry->dev != dev) {
        mutex_unlock(&sound_mutex);
        return -ENOENT;
    }
    snd_minors[minor] = NULL;
    device_del(dev);
    mutex_unlock(&sound_mutex);
    kfree(entry);
    return 0;
}
EXPORT_SYMBOL(snd_unregister_device);

static void snd_device_release(struct device *device)
{
    kfree(device);
}

static int snd_add_minor(struct snd_card *card, int type, int number,
                         const struct file_operations *ops, void *data, const char *name,
                         struct device **out)
{
    struct device *dev = kzalloc(sizeof(*dev), GFP_KERNEL);
    if (!dev) return -ENOMEM;
    device_initialize(dev);
    dev->release = snd_device_release;
    dev->class = &sound_class;
    dev->parent = card ? &card->card_dev : NULL;
    dev->init_name = name;
    int err = snd_register_device(type, card, number, ops, data, dev);
    if (err) put_device(dev);
    else *out = dev;
    return err;
}

static void snd_delete_minor(struct device **device)
{
    if (*device) {
        snd_unregister_device(*device);
        put_device(*device);
        *device = NULL;
    }
}

static struct snd_card *snd_oss_minors[SNDRV_OS_MINORS];
static const unsigned char oss_types[] = {
    SNDRV_MINOR_OSS_MIXER, SNDRV_MINOR_OSS_PCM, SNDRV_MINOR_OSS_AUDIO,
};

void snd_unregister_card_devices(struct snd_card *card)
{
    for (unsigned int i = 0; i < ARRAY_SIZE(oss_types); ++i) {
        int minor = SNDRV_MINOR_OSS(card->number, oss_types[i]);
        if (snd_oss_minors[minor] != card) continue;
        snd_oss_minors[minor] = NULL;
        unregister_sound_special(minor);
    }
    for (int i = ARRAY_SIZE(card->pcms) - 1; i >= 0; --i) {
        struct snd_pcm *pcm = card->pcms[i];
        if (!pcm) continue;
        snd_delete_minor(&pcm->streams[SNDRV_PCM_STREAM_CAPTURE].dev);
        snd_delete_minor(&pcm->streams[SNDRV_PCM_STREAM_PLAYBACK].dev);
    }
    snd_delete_minor(&card->ctl_dev);
    if (device_is_registered(&card->card_dev)) device_del(&card->card_dev);
}

/** @brief Publish the card, its control node and one minor for each PCM direction. */
int snd_register_card_devices(struct snd_card *card)
{
    char name[48];
    snprintf(name, sizeof(name), "card%d", card->number);
    card->card_dev.init_name = name;
    int err = device_add(&card->card_dev);
    if (err) {
        card->card_dev.init_name = NULL;
        return err;
    }
    snprintf(name, sizeof(name), "controlC%d", card->number);
    err = snd_add_minor(card, SNDRV_DEVICE_TYPE_CONTROL, 0, &snd_ctl_f_ops, card, name,
                        &card->ctl_dev);
    if (err) goto fail;
    bool has_pcm = false;
    for (unsigned int i = 0; i < ARRAY_SIZE(card->pcms); ++i) {
        struct snd_pcm *pcm = card->pcms[i];
        if (!pcm) continue;
        for (unsigned int stream = 0; stream < ARRAY_SIZE(pcm->streams); ++stream) {
            if (!pcm->streams[stream].substream_count) continue;
            int type = stream ? SNDRV_DEVICE_TYPE_PCM_CAPTURE : SNDRV_DEVICE_TYPE_PCM_PLAYBACK;
            snprintf(name, sizeof(name), "pcmC%dD%u%c", card->number, i, stream ? 'c' : 'p');
            err = snd_add_minor(card, type, i, &snd_pcm_f_ops, pcm, name, &pcm->streams[stream].dev);
            if (err) goto fail;
            has_pcm = true;
        }
    }
    for (unsigned int i = 0; i < ARRAY_SIZE(oss_types); ++i) {
        if (i && !has_pcm) continue;
        const struct file_operations *ops = i ? &snd_pcm_oss_f_ops : &snd_mixer_oss_f_ops;
        int minor = SNDRV_MINOR_OSS(card->number, oss_types[i]);
        if (register_sound_special_device(ops, minor, &card->card_dev) >= 0)
            snd_oss_minors[minor] = card;
    }
    return 0;
fail:
    snd_unregister_card_devices(card);
    return err;
}

static int __init alsa_sound_init(void)
{
    int err = register_chrdev(SNDRV_MAJOR, "alsa", &snd_fops);
    if (err) return err;
    err = snd_add_minor(NULL, SNDRV_DEVICE_TYPE_TIMER, 0, &snd_timer_f_ops, NULL, "timer", &timer_dev);
    if (!err) err = snd_work_init();
    if (err) {
        snd_delete_minor(&timer_dev);
        unregister_chrdev(SNDRV_MAJOR, "alsa");
    }
    return err;
}

static void __exit alsa_sound_exit(void)
{
    snd_work_exit();
    snd_delete_minor(&timer_dev);
    unregister_chrdev(SNDRV_MAJOR, "alsa");
}
subsys_initcall(alsa_sound_init);
module_exit(alsa_sound_exit);
MODULE_LICENSE("Apache-2.0");
MODULE_DESCRIPTION("ALSA sound core");
