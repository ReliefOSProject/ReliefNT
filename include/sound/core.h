/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_SOUND_CORE_H
#define RELIEFNT_SOUND_CORE_H
#include <linux/device.h>
#include <linux/module.h>

struct snd_pcm;
struct snd_card {
    int number;
    char id[16], driver[16], shortname[32], longname[80], irq_descr[32];
    char mixername[80], components[128];
    struct module *module;
    void *private_data;
    void (*private_free)(struct snd_card *);
    struct device *dev;
    bool registered;
    int shutdown;
    struct snd_pcm *pcms[8];
};

int snd_card_new(struct device *parent, int idx, const char *xid, struct module *module,
                 int extra_size, struct snd_card **card_ret);
void snd_card_set_id(struct snd_card *card, const char *id);
int snd_card_register(struct snd_card *card);
void snd_card_disconnect(struct snd_card *card);
void snd_card_disconnect_sync(struct snd_card *card);
void snd_card_free(struct snd_card *card);
#endif
