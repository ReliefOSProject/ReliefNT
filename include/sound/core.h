/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_SOUND_CORE_H
#define RELIEFNT_SOUND_CORE_H
#include <linux/device.h>
#include <linux/module.h>
#include <linux/rwsem.h>
#include <linux/spinlock.h>

#include <sound/minors.h>

#define SNDRV_CARDS 8
#define SNDRV_MAJOR 116
extern const struct class sound_class;
struct file_operations;
struct snd_pcm;
struct snd_minor {
    int type, card, device;
    const struct file_operations *f_ops;
    void *private_data;
    struct device *dev;
    struct snd_card *card_ptr;
};

int snd_register_device(int type, struct snd_card *card, int dev,
                        const struct file_operations *f_ops, void *private_data,
                        struct device *device);
int snd_unregister_device(struct device *dev);
void *snd_lookup_minor_data(unsigned int minor, int type);

struct snd_card {
    int number;
    char id[16], driver[16], shortname[32], longname[80], irq_descr[32];
    char mixername[80], components[128];
    struct module *module;
    void *private_data;
    void (*private_free)(struct snd_card *);
    struct device *dev;
    struct device card_dev;
    struct device *ctl_dev;
    unsigned int last_numid, controls_count;
    struct rw_semaphore controls_rwsem;
    struct list_head controls, ctl_files;
    spinlock_t ctl_files_rwlock;
    bool registered;
    int shutdown;
    struct snd_pcm *pcms[8];
};

struct snd_card *snd_card_ref(int card);
static inline void snd_card_unref(struct snd_card *card)
{
    if (card) put_device(&card->card_dev);
}
int snd_card_new(struct device *parent, int idx, const char *xid, struct module *module,
                 int extra_size, struct snd_card **card_ret);
void snd_card_set_id(struct snd_card *card, const char *id);
int snd_card_register(struct snd_card *card);
void snd_card_disconnect(struct snd_card *card);
void snd_card_disconnect_sync(struct snd_card *card);
void snd_card_free(struct snd_card *card);
#endif
