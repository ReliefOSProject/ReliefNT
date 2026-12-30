/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/sound.h>
#include <linux/sprintf.h>
#include <sound/core.h>

static char *sound_devnode(const struct device *dev, umode_t *mode)
{
    (void)mode;
    return MAJOR(dev->devt) == SOUND_MAJOR ? NULL :
           kasprintf(GFP_KERNEL, "snd/%s", dev_name(dev));
}

const struct class sound_class = {
    .name = "sound",
    .devnode = sound_devnode,
};
EXPORT_SYMBOL(sound_class);

static const struct file_operations *sound_units[SNDRV_OS_MINORS];
static DEFINE_MUTEX(sound_mutex);

static int soundcore_open(struct inode *inode, struct file *file)
{
    unsigned int unit = iminor(inode);
    if (unit >= SNDRV_OS_MINORS) return -ENODEV;
    mutex_lock(&sound_mutex);
    const struct file_operations *ops = fops_get(sound_units[unit]);
    mutex_unlock(&sound_mutex);
    if (!ops) return -ENODEV;
    replace_fops(file, ops);
    return ops->open ? ops->open(inode, file) : 0;
}

static const struct file_operations soundcore_fops = {
    .owner = THIS_MODULE, .open = soundcore_open,
};

static int sound_insert_unit(const struct file_operations *ops, int unit, int stride,
                              struct device *parent)
{
    static const char *const names[16] = {
        "mixer", "sequencer", "midi", "dsp", "audio", "dsp16", "sndstat", "unknown",
        "music", "dmmidi", "dmfm", "unknown", "adsp", "amidi", "admmidi", "unknown",
    };
    if (!ops || unit < 0 || unit >= SNDRV_OS_MINORS) return -EINVAL;
    mutex_lock(&sound_mutex);
    while (unit < SNDRV_OS_MINORS && sound_units[unit]) unit += stride;
    if (unit >= SNDRV_OS_MINORS) {
        mutex_unlock(&sound_mutex);
        return -EBUSY;
    }
    const char *name = names[SNDRV_MINOR_OSS_DEVICE(unit)];
    int card = SNDRV_MINOR_OSS_CARD(unit);
    struct device *dev = device_create(&sound_class, parent, MKDEV(SOUND_MAJOR, unit),
                                       NULL, card ? "%s%d" : "%s", name, card);
    if (IS_ERR(dev)) unit = PTR_ERR(dev);
    else sound_units[unit] = ops;
    mutex_unlock(&sound_mutex);
    return unit;
}

/** @brief Publish a fixed OSS minor and optionally associate its physical parent. */
int register_sound_special_device(const struct file_operations *ops, int unit, struct device *dev)
{
    return sound_insert_unit(ops, unit, SNDRV_OS_MINORS, dev);
}
EXPORT_SYMBOL(register_sound_special_device);

int register_sound_special(const struct file_operations *ops, int unit)
{
    return register_sound_special_device(ops, unit, NULL);
}
EXPORT_SYMBOL(register_sound_special);

static int register_sound_unit(const struct file_operations *ops, int card, int type)
{
    if (card >= SNDRV_OS_MINORS / SNDRV_MINOR_OSS_DEVICES) return -EINVAL;
    if (card < 0) return sound_insert_unit(ops, type, SNDRV_MINOR_OSS_DEVICES, NULL);
    return register_sound_special(ops, SNDRV_MINOR_OSS(card, type));
}

int register_sound_mixer(const struct file_operations *ops, int dev)
{
    return register_sound_unit(ops, dev, SNDRV_MINOR_OSS_MIXER);
}
EXPORT_SYMBOL(register_sound_mixer);

int register_sound_dsp(const struct file_operations *ops, int dev)
{
    return register_sound_unit(ops, dev, SNDRV_MINOR_OSS_PCM);
}
EXPORT_SYMBOL(register_sound_dsp);

void unregister_sound_special(int unit)
{
    if (unit < 0 || unit >= SNDRV_OS_MINORS) return;
    mutex_lock(&sound_mutex);
    if (sound_units[unit]) {
        sound_units[unit] = NULL;
        device_destroy(&sound_class, MKDEV(SOUND_MAJOR, unit));
    }
    mutex_unlock(&sound_mutex);
}
EXPORT_SYMBOL(unregister_sound_special);

void unregister_sound_mixer(int unit) { unregister_sound_special(unit); }
EXPORT_SYMBOL(unregister_sound_mixer);
void unregister_sound_dsp(int unit) { unregister_sound_special(unit); }
EXPORT_SYMBOL(unregister_sound_dsp);

static int __init init_soundcore(void)
{
    int err = class_register(&sound_class);
    if (err) return err;
    err = register_chrdev(SOUND_MAJOR, "sound", &soundcore_fops);
    if (err) class_unregister(&sound_class);
    return err;
}
subsys_initcall(init_soundcore);
