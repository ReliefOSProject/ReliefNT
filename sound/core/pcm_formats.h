/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_PCM_FORMATS_H
#define RELIEFNT_PCM_FORMATS_H
#include <sound/pcm.h>
#include <reliefnt/audio.h>

struct audio_alsa_format {
    uint64_t capability;
    unsigned int number;
    unsigned int sample_bits;
};

struct audio_alsa_rate {
    uint64_t capability;
    unsigned int rate;
    unsigned int mask;
};

static const struct audio_alsa_format audio_alsa_formats[] = {
    {AUDIO_FORMAT_S8, SNDRV_PCM_FORMAT_S8, 8},
    {AUDIO_FORMAT_S16_LE, SNDRV_PCM_FORMAT_S16_LE, 16},
    {AUDIO_FORMAT_S20_LE, SNDRV_PCM_FORMAT_S20_LE, 32},
    {AUDIO_FORMAT_S24_LE, SNDRV_PCM_FORMAT_S24_LE, 32},
    {AUDIO_FORMAT_S32_LE, SNDRV_PCM_FORMAT_S32_LE, 32},
    {AUDIO_FORMAT_U8, SNDRV_PCM_FORMAT_U8, 8},
};

static const struct audio_alsa_rate audio_alsa_rates[] = {
    {AUDIO_RATE_8000, 8000, SNDRV_PCM_RATE_8000},
    {AUDIO_RATE_11025, 11025, SNDRV_PCM_RATE_11025},
    {AUDIO_RATE_16000, 16000, SNDRV_PCM_RATE_16000},
    {AUDIO_RATE_22050, 22050, SNDRV_PCM_RATE_22050},
    {AUDIO_RATE_32000, 32000, SNDRV_PCM_RATE_32000},
    {AUDIO_RATE_44100, 44100, SNDRV_PCM_RATE_44100},
    {AUDIO_RATE_48000, 48000, SNDRV_PCM_RATE_48000},
    {AUDIO_RATE_88200, 88200, SNDRV_PCM_RATE_88200},
    {AUDIO_RATE_96000, 96000, SNDRV_PCM_RATE_96000},
    {AUDIO_RATE_176400, 176400, SNDRV_PCM_RATE_176400},
    {AUDIO_RATE_192000, 192000, SNDRV_PCM_RATE_192000},
};

int audio_pcm_hw_params_access(struct audio_pcm *pcm, const struct audio_params_ext *selection,
                               snd_pcm_access_t access);
#endif
