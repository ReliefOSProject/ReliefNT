/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _SOUND_CORE_INTERNAL_H
#define _SOUND_CORE_INTERNAL_H
#include <sound/core.h>

struct snd_ctl_file;
struct snd_ctl_elem_value;
int snd_ctl_elem_value_io(struct snd_card *card, struct snd_ctl_file *file,
                          struct snd_ctl_elem_value *value, bool write);
extern const struct file_operations snd_pcm_f_ops, snd_ctl_f_ops, snd_timer_f_ops;
extern const struct file_operations snd_pcm_oss_f_ops, snd_mixer_oss_f_ops;
int snd_register_card_devices(struct snd_card *card);
void snd_unregister_card_devices(struct snd_card *card);
void snd_ctl_disconnect(struct snd_card *card);
void snd_ctl_destroy(struct snd_card *card);
void snd_pcm_schedule_release(void);
int snd_work_init(void);
void snd_work_exit(void);
#endif
