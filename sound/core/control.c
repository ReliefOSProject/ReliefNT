/* SPDX-License-Identifier: Apache-2.0 */
#include <limits.h>
#include <linux/export.h>
#include <linux/compiler.h>
#include "audio.h"
#include <linux/fs.h>
#include <linux/pid.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <sound/control.h>
#include <sound/pcm.h>
#include "card.h"
#include "sound.h"

#define MAX_CONTROL_COUNT 1028u

/** Keep one pending event per element per open file, merging change masks. */
void snd_ctl_notify(struct snd_card *card, unsigned int mask, struct snd_ctl_elem_id *id)
{
    unsigned long flags;
    struct snd_ctl_file *ctl;
    if (!card || !id) return;
    spin_lock_irqsave(&card->ctl_files_rwlock, flags);
    list_for_each_entry(ctl, &card->ctl_files, list) {
        struct snd_kctl_event *event;
        spin_lock(&ctl->read_lock);
        if (!ctl->subscribed || card->shutdown) {
            spin_unlock(&ctl->read_lock);
            continue;
        }
        list_for_each_entry(event, &ctl->events, list) {
            if (event->id.numid == id->numid) {
                event->mask |= mask;
                goto wake;
            }
        }
        event = kzalloc(sizeof(*event), GFP_ATOMIC);
        if (event) {
            event->id = *id;
            event->mask = mask;
            list_add_tail(&event->list, &ctl->events);
        }
wake:
        spin_unlock(&ctl->read_lock);
        wake_up_interruptible_poll(&ctl->change_sleep, POLLIN | POLLRDNORM);
    }
    spin_unlock_irqrestore(&card->ctl_files_rwlock, flags);
}
EXPORT_SYMBOL(snd_ctl_notify);

void snd_ctl_notify_one(struct snd_card *card, unsigned int mask, struct snd_kcontrol *kctl,
                        unsigned int ioff)
{
    struct snd_ctl_elem_id id;
    if (kctl && ioff < kctl->count)
        snd_ctl_notify(card, mask, snd_ctl_build_ioff(&id, kctl, ioff));
}
EXPORT_SYMBOL(snd_ctl_notify_one);

struct snd_kcontrol *snd_ctl_new1(const struct snd_kcontrol_new *desc, void *private_data)
{
    if (!desc || !desc->info || desc->count > MAX_CONTROL_COUNT) return NULL;
    unsigned int count = desc->count ? desc->count : 1;
    struct snd_kcontrol *ctl = kzalloc(sizeof(*ctl) + count * sizeof(ctl->vd[0]), GFP_KERNEL);
    if (!ctl) return NULL;
    INIT_LIST_HEAD(&ctl->list);
    ctl->id.iface = desc->iface;
    ctl->id.device = desc->device;
    ctl->id.subdevice = desc->subdevice;
    ctl->id.index = desc->index;
    if (desc->name) strscpy((char *)ctl->id.name, desc->name, sizeof(ctl->id.name));
    ctl->count = count;
    ctl->info = desc->info;
    ctl->get = desc->get;
    ctl->put = desc->put;
    ctl->tlv.p = desc->tlv.p;
    ctl->private_value = desc->private_value;
    ctl->private_data = private_data;
    unsigned int access = desc->access ? desc->access : SNDRV_CTL_ELEM_ACCESS_READWRITE;
    access &= SNDRV_CTL_ELEM_ACCESS_READWRITE | SNDRV_CTL_ELEM_ACCESS_VOLATILE |
              SNDRV_CTL_ELEM_ACCESS_TLV_READWRITE | SNDRV_CTL_ELEM_ACCESS_TLV_COMMAND |
              SNDRV_CTL_ELEM_ACCESS_TLV_CALLBACK | SNDRV_CTL_ELEM_ACCESS_INACTIVE;
    for (unsigned int i = 0; i < count; ++i) ctl->vd[i].access = access;
    return ctl;
}
EXPORT_SYMBOL(snd_ctl_new1);

void snd_ctl_free_one(struct snd_kcontrol *ctl)
{
    if (!ctl) return;
    if (ctl->private_free) ctl->private_free(ctl);
    kfree(ctl);
}
EXPORT_SYMBOL(snd_ctl_free_one);

struct snd_kcontrol *snd_ctl_find_numid(struct snd_card *card, unsigned int numid)
{
    struct snd_kcontrol *ctl;
    if (!numid) return NULL;
    list_for_each_entry(ctl, &card->controls, list)
        if (numid >= ctl->id.numid && numid - ctl->id.numid < ctl->count) return ctl;
    return NULL;
}
EXPORT_SYMBOL(snd_ctl_find_numid);

static bool same_control(const struct snd_ctl_elem_id *a, const struct snd_ctl_elem_id *b)
{
    return a->iface == b->iface && a->device == b->device &&
           a->subdevice == b->subdevice &&
           !strncmp((const char *)a->name, (const char *)b->name, sizeof(a->name));
}

struct snd_kcontrol *snd_ctl_find_id(struct snd_card *card, const struct snd_ctl_elem_id *id)
{
    struct snd_kcontrol *ctl;
    if (id->numid) return snd_ctl_find_numid(card, id->numid);
    list_for_each_entry(ctl, &card->controls, list)
        if (id->index >= ctl->id.index && id->index - ctl->id.index < ctl->count &&
            same_control(&ctl->id, id)) return ctl;
    return NULL;
}
EXPORT_SYMBOL(snd_ctl_find_id);

static void ctl_remove_locked(struct snd_card *card, struct snd_kcontrol *ctl)
{
    list_del_init(&ctl->list);
    card->controls_count -= ctl->count;
    for (unsigned int i = 0; i < ctl->count; ++i)
        snd_ctl_notify_one(card, SNDRV_CTL_EVENT_MASK_REMOVE, ctl, i);
    snd_ctl_free_one(ctl);
}

static int ctl_add(struct snd_card *card, struct snd_kcontrol *ctl, bool replace, bool add)
{
    if (!ctl) return -ENOMEM;
    if (!card || ctl->id.index > UINT_MAX - ctl->count) {
        snd_ctl_free_one(ctl);
        return -EINVAL;
    }
    down_write(&card->controls_rwsem);
    int ret = 0;
    struct snd_kcontrol *old = snd_ctl_find_id(card, &ctl->id);
    if (card->shutdown) ret = -ENODEV;
    else if (old && !replace) ret = -EBUSY;
    else if (!old && !add) ret = -EINVAL;
    else if (card->last_numid > UINT_MAX - ctl->count) ret = -ENOMEM;
    if (ret) {
        up_write(&card->controls_rwsem);
        snd_ctl_free_one(ctl);
        return ret;
    }
    if (old) ctl_remove_locked(card, old);
    ctl->id.numid = card->last_numid + 1;
    card->last_numid += ctl->count;
    card->controls_count += ctl->count;
    list_add_tail(&ctl->list, &card->controls);
    for (unsigned int i = 0; i < ctl->count; ++i)
        snd_ctl_notify_one(card, SNDRV_CTL_EVENT_MASK_ADD, ctl, i);
    up_write(&card->controls_rwsem);
    return 0;
}

int snd_ctl_add(struct snd_card *card, struct snd_kcontrol *ctl)
{
    return ctl_add(card, ctl, false, true);
}
EXPORT_SYMBOL(snd_ctl_add);

int snd_ctl_replace(struct snd_card *card, struct snd_kcontrol *ctl, bool add_on_replace)
{
    return ctl_add(card, ctl, true, add_on_replace);
}
EXPORT_SYMBOL(snd_ctl_replace);

int snd_ctl_remove(struct snd_card *card, struct snd_kcontrol *ctl)
{
    if (!ctl) return 0;
    down_write(&card->controls_rwsem);
    ctl_remove_locked(card, ctl);
    up_write(&card->controls_rwsem);
    return 0;
}
EXPORT_SYMBOL(snd_ctl_remove);

int snd_ctl_remove_id(struct snd_card *card, struct snd_ctl_elem_id *id)
{
    down_write(&card->controls_rwsem);
    struct snd_kcontrol *ctl = snd_ctl_find_id(card, id);
    if (ctl) ctl_remove_locked(card, ctl);
    up_write(&card->controls_rwsem);
    return ctl ? 0 : -ENOENT;
}
EXPORT_SYMBOL(snd_ctl_remove_id);

int snd_ctl_rename_id(struct snd_card *card, struct snd_ctl_elem_id *src, struct snd_ctl_elem_id *dst)
{
    down_write(&card->controls_rwsem);
    struct snd_kcontrol *ctl = snd_ctl_find_id(card, src);
    if (ctl) {
        unsigned int numid = ctl->id.numid;
        ctl->id = *dst;
        ctl->id.numid = numid;
    }
    up_write(&card->controls_rwsem);
    return ctl ? 0 : -ENOENT;
}
EXPORT_SYMBOL(snd_ctl_rename_id);

void snd_ctl_rename(struct snd_card *card, struct snd_kcontrol *ctl, const char *name)
{
    down_write(&card->controls_rwsem);
    strscpy((char *)ctl->id.name, name, sizeof(ctl->id.name));
    up_write(&card->controls_rwsem);
}
EXPORT_SYMBOL(snd_ctl_rename);

int snd_ctl_activate_id(struct snd_card *card, struct snd_ctl_elem_id *id, int active)
{
    down_write(&card->controls_rwsem);
    struct snd_kcontrol *ctl = snd_ctl_find_id(card, id);
    int result = -ENOENT;
    if (ctl) {
        unsigned int off = snd_ctl_get_ioff(ctl, id);
        unsigned int *access = &ctl->vd[off].access;
        result = 0;
        if (!!(*access & SNDRV_CTL_ELEM_ACCESS_INACTIVE) == !!active) {
            *access ^= SNDRV_CTL_ELEM_ACCESS_INACTIVE;
            snd_ctl_notify_one(card, SNDRV_CTL_EVENT_MASK_INFO, ctl, off);
            result = 1;
        }
    }
    up_write(&card->controls_rwsem);
    return result;
}
EXPORT_SYMBOL_GPL(snd_ctl_activate_id);

int snd_ctl_boolean_mono_info(struct snd_kcontrol *kctl, struct snd_ctl_elem_info *info)
{
    (void)kctl;
    info->type = SNDRV_CTL_ELEM_TYPE_BOOLEAN;
    info->count = 1;
    info->value.integer.min = 0;
    info->value.integer.max = 1;
    return 0;
}
EXPORT_SYMBOL(snd_ctl_boolean_mono_info);

int snd_ctl_boolean_stereo_info(struct snd_kcontrol *kctl, struct snd_ctl_elem_info *info)
{
    snd_ctl_boolean_mono_info(kctl, info);
    info->count = 2;
    return 0;
}
EXPORT_SYMBOL(snd_ctl_boolean_stereo_info);

int snd_ctl_enum_info(struct snd_ctl_elem_info *info, unsigned int channels,
                      unsigned int items, const char *const names[])
{
    info->type = SNDRV_CTL_ELEM_TYPE_ENUMERATED;
    info->count = channels;
    info->value.enumerated.items = items;
    if (items) {
        if (info->value.enumerated.item >= items) info->value.enumerated.item = items - 1;
        strscpy(info->value.enumerated.name, names[info->value.enumerated.item]);
    }
    return 0;
}
EXPORT_SYMBOL(snd_ctl_enum_info);

static void ctl_clear_events(struct snd_ctl_file *ctl)
{
    struct snd_kctl_event *event, *next;
    list_for_each_entry_safe(event, next, &ctl->events, list) {
        list_del(&event->list);
        kfree(event);
    }
}

void snd_ctl_disconnect(struct snd_card *card)
{
    struct snd_ctl_file *ctl;
    unsigned long flags;
    down_write(&card->controls_rwsem);
    spin_lock_irqsave(&card->ctl_files_rwlock, flags);
    WRITE_ONCE(card->shutdown, 1);
    list_for_each_entry(ctl, &card->ctl_files, list)
        wake_up_interruptible_poll(&ctl->change_sleep, POLLERR | POLLHUP);
    spin_unlock_irqrestore(&card->ctl_files_rwlock, flags);
    up_write(&card->controls_rwsem);
}

void snd_ctl_destroy(struct snd_card *card)
{
    struct snd_kcontrol *ctl, *next;
    list_for_each_entry_safe(ctl, next, &card->controls, list)
        ctl_remove_locked(card, ctl);
}

static int snd_ctl_open(struct inode *inode, struct file *file)
{
    struct snd_card *card = snd_lookup_minor_data(iminor(inode), SNDRV_DEVICE_TYPE_CONTROL);
    if (!card) return -ENODEV;
    int ret = -ENODEV;
    if (!try_module_get(card->module)) goto put_card;
    struct snd_ctl_file *ctl = kzalloc(sizeof(*ctl), GFP_KERNEL);
    unsigned long flags;
    ret = -ENOMEM;
    if (!ctl) goto put_module;
    ctl->card = card;
    ctl->pid = get_task_pid(sched_current_task(), PIDTYPE_PID);
    for (unsigned int i = 0; i < SND_CTL_SUBDEV_ITEMS; ++i) ctl->preferred_subdevice[i] = -1;
    init_waitqueue_head(&ctl->change_sleep);
    spin_lock_init(&ctl->read_lock);
    INIT_LIST_HEAD(&ctl->events);
    spin_lock_irqsave(&card->ctl_files_rwlock, flags);
    if (card->shutdown) {
        spin_unlock_irqrestore(&card->ctl_files_rwlock, flags);
        put_pid(ctl->pid);
        kfree(ctl);
        ret = -ENODEV;
        goto put_module;
    }
    list_add_tail(&ctl->list, &card->ctl_files);
    spin_unlock_irqrestore(&card->ctl_files_rwlock, flags);
    file->private_data = ctl;
    return nonseekable_open(inode, file);
put_module:
    module_put(card->module);
put_card:
    snd_card_unref(card);
    return ret;
}

static int snd_ctl_release(struct inode *inode, struct file *file)
{
    (void)inode;
    struct snd_ctl_file *ctl = file->private_data;
    struct snd_card *card = ctl->card;
    struct module *owner = card->module;
    unsigned long flags;
    spin_lock_irqsave(&card->ctl_files_rwlock, flags);
    list_del(&ctl->list);
    spin_unlock_irqrestore(&card->ctl_files_rwlock, flags);
    down_write(&card->controls_rwsem);
    struct snd_kcontrol *elem;
    list_for_each_entry(elem, &card->controls, list)
        for (unsigned int i = 0; i < elem->count; ++i)
            if (elem->vd[i].owner == ctl) elem->vd[i].owner = NULL;
    up_write(&card->controls_rwsem);
    ctl_clear_events(ctl);
    put_pid(ctl->pid);
    kfree(ctl);
    snd_card_unref(card);
    module_put(owner);
    return 0;
}

static bool ctl_pending(struct snd_ctl_file *ctl)
{
    unsigned long flags;
    spin_lock_irqsave(&ctl->read_lock, flags);
    bool ready = !list_empty(&ctl->events);
    spin_unlock_irqrestore(&ctl->read_lock, flags);
    return ready;
}

static __poll_t snd_ctl_poll(struct file *file, poll_table *wait)
{
    struct snd_ctl_file *ctl = file->private_data;
    poll_wait(file, &ctl->change_sleep, wait);
    if (READ_ONCE(ctl->card->shutdown)) return POLLERR | POLLHUP;
    return ctl_pending(ctl) ? POLLIN | POLLRDNORM : 0;
}

static ssize_t snd_ctl_read(struct file *file, char __user *buf, size_t size, loff_t *pos)
{
    (void)pos;
    struct snd_ctl_file *ctl = file->private_data;
    struct snd_ctl_event event;
    unsigned long flags;
    size_t n = 0;
    if (!READ_ONCE(ctl->subscribed)) return -EBADFD;
    if (size < sizeof(event)) return -EINVAL;
    while (size - n >= sizeof(event)) {
        if (READ_ONCE(ctl->card->shutdown)) return n ? (ssize_t)n : -ENODEV;
        spin_lock_irqsave(&ctl->read_lock, flags);
        if (list_empty(&ctl->events)) {
            spin_unlock_irqrestore(&ctl->read_lock, flags);
            if (n) break;
            if (file->f_flags & O_NONBLOCK) return -EAGAIN;
            int ret = wait_event_interruptible(ctl->change_sleep, ctl_pending(ctl) ||
                    !READ_ONCE(ctl->subscribed) || READ_ONCE(ctl->card->shutdown));
            if (ret) return ret;
            if (!READ_ONCE(ctl->subscribed)) return -EBADFD;
            continue;
        }
        struct snd_kctl_event *pending = snd_kctl_event(ctl->events.next);
        list_del(&pending->list);
        spin_unlock_irqrestore(&ctl->read_lock, flags);
        event = (struct snd_ctl_event){ .type = SNDRV_CTL_EVENT_ELEM,
                                        .data.elem = { .mask = pending->mask, .id = pending->id } };
        kfree(pending);
        if (copy_to_user(buf + n, &event, sizeof(event))) return n ? (ssize_t)n : -EFAULT;
        n += sizeof(event);
    }
    return n;
}

static int ctl_list(struct snd_card *card, struct snd_ctl_elem_list __user *user)
{
    struct snd_ctl_elem_list list;
    if (copy_from_user(&list, user, sizeof(list))) return -EFAULT;
    unsigned int skip = list.offset;
    list.used = 0;
    down_read(&card->controls_rwsem);
    list.count = card->controls_count;
    struct snd_kcontrol *ctl;
    int err = 0;
    list_for_each_entry(ctl, &card->controls, list) {
        if (list.used == list.space) break;
        if (skip >= ctl->count) {
            skip -= ctl->count;
            continue;
        }
        for (unsigned int i = skip; i < ctl->count && list.used < list.space; ++i) {
            struct snd_ctl_elem_id id;
            snd_ctl_build_ioff(&id, ctl, i);
            if (copy_to_user(&list.pids[list.used], &id, sizeof(id))) {
                err = -EFAULT;
                goto out;
            }
            ++list.used;
        }
        skip = 0;
    }
out:
    up_read(&card->controls_rwsem);
    if (!err && copy_to_user(user, &list, sizeof(list))) err = -EFAULT;
    return err;
}

static int ctl_info(struct snd_ctl_file *file, struct snd_ctl_elem_info __user *user)
{
    struct snd_ctl_elem_info info;
    if (copy_from_user(&info, user, sizeof(info))) return -EFAULT;
    down_read(&file->card->controls_rwsem);
    struct snd_kcontrol *ctl = snd_ctl_find_id(file->card, &info.id);
    int ret = -ENOENT;
    if (file->card->shutdown) ret = -ENODEV;
    else if (ctl) {
        unsigned int off = snd_ctl_get_ioff(ctl, &info.id);
        struct snd_kcontrol_volatile *vd = &ctl->vd[off];
        snd_ctl_build_ioff(&info.id, ctl, off);
        ret = ctl->info(ctl, &info);
        info.access = vd->access & ~SNDRV_CTL_ELEM_ACCESS_TLV_CALLBACK;
        info.owner = -1;
        if (vd->owner) {
            info.access |= SNDRV_CTL_ELEM_ACCESS_LOCK;
            if (vd->owner == file) info.access |= SNDRV_CTL_ELEM_ACCESS_OWNER;
            info.owner = pid_vnr(vd->owner->pid);
        }
    }
    up_read(&file->card->controls_rwsem);
    if (ret < 0) return ret;
    return copy_to_user(user, &info, sizeof(info)) ? -EFAULT : 0;
}

/* The write callback returns positive for a changed value. Serialize the
 * hardware transaction, then publish one change to every subscribed file. */
int snd_ctl_elem_value_io(struct snd_card *card, struct snd_ctl_file *file,
                     struct snd_ctl_elem_value *value, bool write)
{
    if (write) down_write(&card->controls_rwsem);
    else down_read(&card->controls_rwsem);
    int ret = -ENOENT;
    struct snd_kcontrol *ctl = snd_ctl_find_id(card, &value->id);
    if (card->shutdown) ret = -ENODEV;
    else if (ctl) {
        unsigned int off = snd_ctl_get_ioff(ctl, &value->id);
        struct snd_kcontrol_volatile *vd = &ctl->vd[off];
        snd_ctl_build_ioff(&value->id, ctl, off);
        ret = -EPERM;
        if (write) {
            if ((vd->access & SNDRV_CTL_ELEM_ACCESS_WRITE) && ctl->put &&
                (!file || !vd->owner || vd->owner == file)) {
                ret = ctl->put(ctl, value);
                if (ret > 0) snd_ctl_notify_one(card, SNDRV_CTL_EVENT_MASK_VALUE, ctl, off);
            }
        } else if ((vd->access & SNDRV_CTL_ELEM_ACCESS_READ) && ctl->get) {
            ret = ctl->get(ctl, value);
        }
    }
    if (write) up_write(&card->controls_rwsem);
    else up_read(&card->controls_rwsem);
    return ret < 0 ? ret : 0;
}

static int ctl_lock(struct snd_ctl_file *file, struct snd_ctl_elem_id __user *user, bool lock)
{
    struct snd_ctl_elem_id id;
    if (copy_from_user(&id, user, sizeof(id))) return -EFAULT;
    down_write(&file->card->controls_rwsem);
    struct snd_kcontrol *ctl = snd_ctl_find_id(file->card, &id);
    int ret = -ENOENT;
    if (ctl) {
        struct snd_kcontrol_volatile *vd = &ctl->vd[snd_ctl_get_ioff(ctl, &id)];
        ret = 0;
        if (lock && vd->owner) ret = -EBUSY;
        else if (!lock && !vd->owner) ret = -EINVAL;
        else if (!lock && vd->owner != file) ret = -EPERM;
        else vd->owner = lock ? file : NULL;
    }
    up_write(&file->card->controls_rwsem);
    return ret;
}

static int ctl_tlv(struct snd_ctl_file *file, struct snd_ctl_tlv __user *user, int op)
{
    struct snd_ctl_tlv hdr;
    if (copy_from_user(&hdr, user, sizeof(hdr))) return -EFAULT;
    if (!hdr.numid || hdr.length < 2 * sizeof(unsigned int)) return -EINVAL;
    struct snd_card *card = file->card;
    if (op) down_write(&card->controls_rwsem);
    else down_read(&card->controls_rwsem);
    struct snd_kcontrol *ctl = snd_ctl_find_numid(card, hdr.numid);
    int ret = -ENOENT;
    if (card->shutdown) ret = -ENODEV;
    else if (ctl) {
        unsigned int off = hdr.numid - ctl->id.numid;
        struct snd_kcontrol_volatile *vd = &ctl->vd[off];
        unsigned int required = op == SNDRV_CTL_TLV_OP_READ ? SNDRV_CTL_ELEM_ACCESS_TLV_READ :
                                op == SNDRV_CTL_TLV_OP_WRITE ? SNDRV_CTL_ELEM_ACCESS_TLV_WRITE :
                                                               SNDRV_CTL_ELEM_ACCESS_TLV_COMMAND;
        ret = -ENXIO;
        if (vd->access & SNDRV_CTL_ELEM_ACCESS_TLV_CALLBACK) {
            if (!(vd->access & required) || (op && vd->owner && vd->owner != file))
                ret = -EPERM;
            else if (ctl->tlv.c) {
                ret = ctl->tlv.c(ctl, op, hdr.length, user->tlv);
                if (ret > 0) snd_ctl_notify_one(card, SNDRV_CTL_EVENT_MASK_TLV, ctl, off);
            }
        } else if (!op && (vd->access & required) && ctl->tlv.p) {
            size_t size = 2 * sizeof(unsigned int) + (size_t)ctl->tlv.p[1];
            ret = size > hdr.length ? -ENOMEM :
                  copy_to_user(user->tlv, ctl->tlv.p, size) ? -EFAULT : 0;
        }
    }
    if (op) up_write(&card->controls_rwsem);
    else up_read(&card->controls_rwsem);
    return ret;
}

static int ctl_card_info(struct snd_card *card, struct snd_ctl_card_info __user *user)
{
    struct snd_ctl_card_info info = { .card = card->number };
    strscpy((char *)info.id, card->id, sizeof(info.id));
    strscpy((char *)info.driver, card->driver, sizeof(info.driver));
    strscpy((char *)info.name, card->shortname, sizeof(info.name));
    strscpy((char *)info.longname, card->longname, sizeof(info.longname));
    strscpy((char *)info.mixername, card->mixername, sizeof(info.mixername));
    strscpy((char *)info.components, card->components, sizeof(info.components));
    return copy_to_user(user, &info, sizeof(info)) ? -EFAULT : 0;
}

static long snd_ctl_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    struct snd_ctl_file *ctl = file->private_data;
    struct snd_card *card = ctl->card;
    void __user *user = (void __user *)arg;
    int __user *ip = user;
    int n, ret;
    if (READ_ONCE(card->shutdown)) return -ENODEV;
    switch (cmd) {
    case SNDRV_CTL_IOCTL_PVERSION:
        return put_user(SNDRV_CTL_VERSION, ip);
    case SNDRV_CTL_IOCTL_CARD_INFO:
        return ctl_card_info(card, user);
    case SNDRV_CTL_IOCTL_POWER:
        return -ENOPROTOOPT;
    case SNDRV_CTL_IOCTL_POWER_STATE:
        return put_user(SNDRV_CTL_POWER_D0, ip);
    case SNDRV_CTL_IOCTL_ELEM_LIST:
        return ctl_list(card, user);
    case SNDRV_CTL_IOCTL_ELEM_INFO:
        return ctl_info(ctl, user);
    case SNDRV_CTL_IOCTL_ELEM_READ:
    case SNDRV_CTL_IOCTL_ELEM_WRITE: {
        struct snd_ctl_elem_value value;
        if (copy_from_user(&value, user, sizeof(value))) return -EFAULT;
        ret = snd_ctl_elem_value_io(card, ctl, &value, cmd == SNDRV_CTL_IOCTL_ELEM_WRITE);
        if (ret) return ret;
        return copy_to_user(user, &value, sizeof(value)) ? -EFAULT : 0;
    }
    case SNDRV_CTL_IOCTL_ELEM_LOCK:
    case SNDRV_CTL_IOCTL_ELEM_UNLOCK:
        return ctl_lock(ctl, user, cmd == SNDRV_CTL_IOCTL_ELEM_LOCK);
    case SNDRV_CTL_IOCTL_TLV_READ:
        return ctl_tlv(ctl, user, SNDRV_CTL_TLV_OP_READ);
    case SNDRV_CTL_IOCTL_TLV_WRITE:
        return ctl_tlv(ctl, user, SNDRV_CTL_TLV_OP_WRITE);
    case SNDRV_CTL_IOCTL_TLV_COMMAND:
        return ctl_tlv(ctl, user, SNDRV_CTL_TLV_OP_CMD);
    case SNDRV_CTL_IOCTL_SUBSCRIBE_EVENTS: {
        unsigned long flags;
        if (get_user(n, ip)) return -EFAULT;
        if (n < 0) return put_user(READ_ONCE(ctl->subscribed), ip);
        spin_lock_irqsave(&ctl->read_lock, flags);
        WRITE_ONCE(ctl->subscribed, !!n);
        if (!n) ctl_clear_events(ctl);
        spin_unlock_irqrestore(&ctl->read_lock, flags);
        if (!n) wake_up_interruptible(&ctl->change_sleep);
        return 0;
    }
    case SNDRV_CTL_IOCTL_PCM_NEXT_DEVICE:
        if (get_user(n, ip)) return -EFAULT;
        n = n < 0 ? 0 : n >= 7 ? 8 : n + 1;
        while (n < 8 && !card->pcms[n]) ++n;
        return put_user(n < 8 ? n : -1, ip);
    case SNDRV_CTL_IOCTL_PCM_INFO: {
        struct snd_pcm_info info;
        if (copy_from_user(&info, user, sizeof(info))) return -EFAULT;
        ret = audio_card_pcm_info(audio_card_token(card), &info);
        if (ret) return ret;
        return copy_to_user(user, &info, sizeof(info)) ? -EFAULT : 0;
    }
    case SNDRV_CTL_IOCTL_PCM_PREFER_SUBDEVICE:
        return get_user(ctl->preferred_subdevice[SND_CTL_SUBDEV_PCM], ip);
    default:
        return -ENOTTY;
    }
}

const struct file_operations snd_ctl_f_ops = {
    .owner = THIS_MODULE, .open = snd_ctl_open, .release = snd_ctl_release,
    .read = snd_ctl_read, .poll = snd_ctl_poll, .unlocked_ioctl = snd_ctl_ioctl,
};
