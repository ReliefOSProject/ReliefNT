/* SPDX-License-Identifier: Apache-2.0 */
#include <limits.h>
#include <linux/compiler.h>
#include <linux/fs.h>
#include <linux/poll.h>
#include <linux/soundcard.h>
#include <linux/uaccess.h>
#include <sound/control.h>
#include "../sound.h"

struct snd_mixer_oss_slot {
    const char *name;
    unsigned int mask;
    bool inverted;
};

static const struct snd_mixer_oss_slot slots[] = {
    { "Master Playback Volume", SOUND_MASK_VOLUME | SOUND_MASK_SPEAKER, false },
    { "PCM Playback Volume", SOUND_MASK_PCM, false },
    { "Capture Volume", SOUND_MASK_RECLEV, false },
    { "Mic Capture Volume", SOUND_MASK_MIC, false },
    { "Line Capture Volume", SOUND_MASK_LINE, false },
    { "Master Playback Switch", 1U << SOUND_MIXER_MUTE, true },
};

static int snd_mixer_oss_open(struct inode *inode, struct file *file)
{
    struct snd_card *card = snd_card_ref(SNDRV_MINOR_OSS_CARD(iminor(inode)));
    if (!card) return -ENODEV;
    if (!try_module_get(card->module)) {
        snd_card_unref(card);
        return -ENODEV;
    }
    file->private_data = card;
    return nonseekable_open(inode, file);
}

static int snd_mixer_oss_release(struct inode *inode, struct file *file)
{
    (void)inode;
    struct snd_card *card = file->private_data;
    struct module *owner = card->module;
    snd_card_unref(card);
    module_put(owner);
    return 0;
}

/* Resolve by name on every ioctl. A codec may remove or replace its controls
 * while a /dev/mixer descriptor remains open. Only the numeric ID escapes. */
static int mixer_info_for(struct snd_card *card, const char *name, unsigned int item,
                          struct snd_ctl_elem_info *info)
{
    down_read(&card->controls_rwsem);
    struct snd_kcontrol *ctl = snd_ctl_find_id_mixer(card, name);
    if (!ctl && !strcmp(name, "PCM Playback Volume"))
        ctl = snd_ctl_find_id_mixer(card, "Master Playback Volume");
    int ret = -ENOENT;
    if (card->shutdown) ret = -ENODEV;
    else if (ctl) {
        *info = (struct snd_ctl_elem_info){
            .id = ctl->id, .access = ctl->vd[0].access, .value.enumerated.item = item,
        };
        ret = ctl->info(ctl, info);
    }
    up_read(&card->controls_rwsem);
    return ret;
}

static int mixer_source(struct snd_card *card, unsigned int cmd, int *value)
{
    struct snd_ctl_elem_info info;
    int ret = mixer_info_for(card, "Capture Source", 0, &info);
    if (ret == -ENOENT) {
        if (cmd == SOUND_MIXER_WRITE_RECSRC) return -EINVAL;
        *value = 0;
        return 0;
    }
    if (ret) return ret;
    if (info.type != SNDRV_CTL_ELEM_TYPE_ENUMERATED) return -EINVAL;
    struct snd_ctl_elem_value data = { .id = info.id };
    unsigned int items = info.value.enumerated.items;
    if (cmd == SOUND_MIXER_READ_CAPS) {
        *value = items > 1 ? SOUND_CAP_EXCL_INPUT : 0;
        return 0;
    }
    if (cmd == SOUND_MIXER_READ_RECSRC) {
        ret = snd_ctl_elem_value_io(card, NULL, &data, false);
        if (ret) return ret;
    }
    unsigned int mask = 0;
    for (unsigned int i = 0; i < items; ++i) {
        ret = mixer_info_for(card, "Capture Source", i, &info);
        if (ret) return ret;
        unsigned int bit = !strncmp(info.value.enumerated.name, "Mic", 3) ?
                           SOUND_MASK_MIC : SOUND_MASK_LINE;
        mask |= bit;
        if (cmd == SOUND_MIXER_WRITE_RECSRC && (unsigned int)*value == bit) {
            data.value.enumerated.item[0] = i;
            return snd_ctl_elem_value_io(card, NULL, &data, true);
        }
        if (cmd == SOUND_MIXER_READ_RECSRC && data.value.enumerated.item[0] == i) {
            *value = bit;
            return 0;
        }
    }
    if (cmd != SOUND_MIXER_READ_RECMASK) return -EINVAL;
    *value = mask;
    return 0;
}

static int mixer_level(struct snd_card *card, const struct snd_mixer_oss_slot *slot,
                       const struct snd_ctl_elem_info *info, bool write, int *result)
{
    if (!info->count || info->count > 2 ||
        (info->type != SNDRV_CTL_ELEM_TYPE_BOOLEAN && info->type != SNDRV_CTL_ELEM_TYPE_INTEGER))
        return -EINVAL;
    struct snd_ctl_elem_value data = { .id = info->id };
    long lo = info->value.integer.min, hi = info->value.integer.max;
    if (hi < lo || hi > INT_MAX || lo < INT_MIN) return -EINVAL;
    long span = hi - lo;
    if (write) {
        for (unsigned int i = 0; i < info->count; ++i) {
            int pct = ((unsigned int)*result >> (8 * i)) & 255;
            if (pct > 100) pct = 100;
            data.value.integer.value[i] = slot->inverted ? !pct : lo + (pct * span + 50) / 100;
        }
        int ret = snd_ctl_elem_value_io(card, NULL, &data, true);
        if (ret) return ret;
    }
    int ret = snd_ctl_elem_value_io(card, NULL, &data, false);
    if (ret) return ret;
    *result = 0;
    for (unsigned int i = 0; i < 2; ++i) {
        long v = data.value.integer.value[i < info->count ? i : 0];
        if (v < lo || v > hi) return -ERANGE;
        long pct = span ? ((v - lo) * 100 + span / 2) / span : 100;
        *result |= (int)(slot->inverted ? 100 - pct : pct) << (8 * i);
    }
    return 0;
}

static long snd_mixer_oss_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    struct snd_card *card = file->private_data;
    int __user *ip = (int __user *)arg;
    if (READ_ONCE(card->shutdown)) return -ENODEV;
    if (cmd == SOUND_MIXER_INFO) {
        mixer_info info = {};
        strscpy(info.id, card->id);
        strscpy(info.name, card->mixername[0] ? card->mixername : card->shortname);
        return copy_to_user(ip, &info, sizeof(info)) ? -EFAULT : 0;
    }
    if (_IOC_TYPE(cmd) != 'M' || _IOC_SIZE(cmd) != sizeof(int)) return -ENOTTY;
    int value = 0;
    bool write = (_IOC_DIR(cmd) & _IOC_WRITE) != 0;
    if (write && get_user(value, ip)) return -EFAULT;
    if (cmd == SOUND_MIXER_READ_RECSRC || cmd == SOUND_MIXER_WRITE_RECSRC ||
        cmd == SOUND_MIXER_READ_RECMASK || cmd == SOUND_MIXER_READ_CAPS) {
        int ret = mixer_source(card, cmd, &value);
        return ret ? ret : put_user(value, ip);
    }
    bool mask = cmd == SOUND_MIXER_READ_DEVMASK || cmd == SOUND_MIXER_READ_STEREODEVS;
    if (!mask && _IOC_NR(cmd) >= 32) return -EINVAL;
    for (unsigned int i = 0; i < sizeof(slots) / sizeof(*slots); ++i) {
        const struct snd_mixer_oss_slot *slot = &slots[i];
        if (!mask && !(slot->mask & (1U << _IOC_NR(cmd)))) continue;
        struct snd_ctl_elem_info info;
        int ret = mixer_info_for(card, slot->name, 0, &info);
        if (ret == -ENOENT) continue;
        if (ret) return ret;
        if (!mask) {
            ret = mixer_level(card, slot, &info, write, &value);
            return ret ? ret : put_user(value, ip);
        }
        if (cmd == SOUND_MIXER_READ_DEVMASK || info.count > 1) value |= slot->mask;
    }
    return mask ? put_user(value, ip) : -EINVAL;
}

static __poll_t snd_mixer_oss_poll(struct file *file, poll_table *wait)
{
    (void)wait;
    struct snd_card *card = file->private_data;
    return READ_ONCE(card->shutdown) ? POLLERR | POLLHUP : POLLOUT | POLLWRNORM;
}

const struct file_operations snd_mixer_oss_f_ops = {
    .owner = THIS_MODULE, .open = snd_mixer_oss_open, .release = snd_mixer_oss_release,
    .unlocked_ioctl = snd_mixer_oss_ioctl, .poll = snd_mixer_oss_poll,
};
