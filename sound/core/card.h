/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_SOUND_CARD_H
#define RELIEFNT_SOUND_CARD_H
#include <sound/core.h>
#include "audio.h"

int audio_card_reserve_number(struct snd_card *card, int index);
void audio_card_release_number(struct snd_card *card);
int snd_pcm_stream_caps(struct snd_card *card, uint32_t device, enum audio_direction dir,
                        struct audio_caps *caps);
uint32_t audio_card_token(struct snd_card *card);
#endif
