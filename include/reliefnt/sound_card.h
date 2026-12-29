/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_SOUND_CARD_H
#define RELIEFNT_SOUND_CARD_H
#include <sound/core.h>
#include <reliefos/driver_audio.h>

struct reliefos_driver_kernel_api;
int audio_card_reserve_number(struct snd_card *card, int index);
void audio_card_release_number(struct snd_card *card);
int audio_card_bind_provider(struct snd_card *card, const struct reliefos_driver_kernel_api *api,
                             const struct audio_card_identity *identity, const struct audio_card_ops *ops);
uint32_t audio_card_token(struct snd_card *card);
int audio_card_stop(struct snd_card *card);
#endif
