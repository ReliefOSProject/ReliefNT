/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __SOUND_CONTROL_H
#define __SOUND_CONTROL_H

#include <linux/string.h>
#include <sound/asound.h>
#include <sound/core.h>

struct snd_kcontrol;
struct snd_ctl_file;
struct snd_fasync;

typedef int snd_kcontrol_info_t(struct snd_kcontrol *, struct snd_ctl_elem_info *);
typedef int snd_kcontrol_get_t(struct snd_kcontrol *, struct snd_ctl_elem_value *);
typedef int snd_kcontrol_put_t(struct snd_kcontrol *, struct snd_ctl_elem_value *);
typedef int snd_kcontrol_tlv_rw_t(struct snd_kcontrol *, int, unsigned int, unsigned int __user *);

enum {
    SNDRV_CTL_TLV_OP_READ = 0,
    SNDRV_CTL_TLV_OP_WRITE = 1,
    SNDRV_CTL_TLV_OP_CMD = -1,
};

struct snd_kcontrol_new {
    snd_ctl_elem_iface_t iface;
    unsigned int device, subdevice;
    const char *name;
    unsigned int index, access, count;
    snd_kcontrol_info_t *info;
    snd_kcontrol_get_t *get;
    snd_kcontrol_put_t *put;
    union { snd_kcontrol_tlv_rw_t *c; const unsigned int *p; } tlv;
    unsigned long private_value;
};

struct snd_kcontrol_volatile {
    struct snd_ctl_file *owner;
    unsigned int access;
};

struct snd_kcontrol {
    struct list_head list;
    struct snd_ctl_elem_id id;
    unsigned int count;
    snd_kcontrol_info_t *info;
    snd_kcontrol_get_t *get;
    snd_kcontrol_put_t *put;
    union { snd_kcontrol_tlv_rw_t *c; const unsigned int *p; } tlv;
    unsigned long private_value;
    void *private_data;
    void (*private_free)(struct snd_kcontrol *);
    struct snd_kcontrol_volatile vd[];
};

#define snd_kcontrol(n) list_entry(n, struct snd_kcontrol, list)
#define snd_kcontrol_chip(kctl) ((kctl)->private_data)

struct snd_kctl_event {
    struct list_head list;
    struct snd_ctl_elem_id id;
    unsigned int mask;
};
#define snd_kctl_event(n) list_entry(n, struct snd_kctl_event, list)

enum { SND_CTL_SUBDEV_PCM, SND_CTL_SUBDEV_RAWMIDI, SND_CTL_SUBDEV_ITEMS };

struct snd_ctl_file {
    struct list_head list;
    struct snd_card *card;
    struct pid *pid;
    int preferred_subdevice[SND_CTL_SUBDEV_ITEMS];
    wait_queue_head_t change_sleep;
    spinlock_t read_lock;
    struct snd_fasync *fasync;
    int subscribed;
    struct list_head events;
};

/** Allocate a control and its per-element state. The card takes ownership on add. */
struct snd_kcontrol *snd_ctl_new1(const struct snd_kcontrol_new *desc, void *private_data);
void snd_ctl_free_one(struct snd_kcontrol *kctl);
int snd_ctl_add(struct snd_card *card, struct snd_kcontrol *kctl);
int snd_ctl_replace(struct snd_card *card, struct snd_kcontrol *kctl, bool add_on_replace);
int snd_ctl_remove(struct snd_card *card, struct snd_kcontrol *kctl);
int snd_ctl_remove_id(struct snd_card *card, struct snd_ctl_elem_id *id);
int snd_ctl_rename_id(struct snd_card *card, struct snd_ctl_elem_id *src, struct snd_ctl_elem_id *dst);
void snd_ctl_rename(struct snd_card *card, struct snd_kcontrol *kctl, const char *name);
int snd_ctl_activate_id(struct snd_card *card, struct snd_ctl_elem_id *id, int active);
/** Find an element under controls_rwsem. The caller borrows the returned object. */
struct snd_kcontrol *snd_ctl_find_numid(struct snd_card *card, unsigned int numid);
struct snd_kcontrol *snd_ctl_find_id(struct snd_card *card, const struct snd_ctl_elem_id *id);
void snd_ctl_notify(struct snd_card *card, unsigned int mask, struct snd_ctl_elem_id *id);
void snd_ctl_notify_one(struct snd_card *card, unsigned int mask, struct snd_kcontrol *kctl,
                        unsigned int ioff);
int snd_ctl_boolean_mono_info(struct snd_kcontrol *kctl, struct snd_ctl_elem_info *info);
int snd_ctl_boolean_stereo_info(struct snd_kcontrol *kctl, struct snd_ctl_elem_info *info);
int snd_ctl_enum_info(struct snd_ctl_elem_info *info, unsigned int channels,
                      unsigned int items, const char *const names[]);

static inline struct snd_kcontrol *snd_ctl_find_id_mixer(struct snd_card *card, const char *name)
{
    struct snd_ctl_elem_id id = { .iface = SNDRV_CTL_ELEM_IFACE_MIXER };
    strscpy((char *)id.name, name, sizeof(id.name));
    return snd_ctl_find_id(card, &id);
}

static inline unsigned int snd_ctl_get_ioffnum(struct snd_kcontrol *kctl, struct snd_ctl_elem_id *id)
{
    return id->numid - kctl->id.numid;
}

static inline unsigned int snd_ctl_get_ioffidx(struct snd_kcontrol *kctl, struct snd_ctl_elem_id *id)
{
    return id->index - kctl->id.index;
}

static inline unsigned int snd_ctl_get_ioff(struct snd_kcontrol *kctl, struct snd_ctl_elem_id *id)
{
    return id->numid ? snd_ctl_get_ioffnum(kctl, id) : snd_ctl_get_ioffidx(kctl, id);
}

static inline struct snd_ctl_elem_id *snd_ctl_build_ioff(struct snd_ctl_elem_id *id,
                                                          struct snd_kcontrol *kctl,
                                                          unsigned int ioff)
{
    *id = kctl->id;
    id->numid += ioff;
    id->index += ioff;
    return id;
}
#endif
