/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_SOUND_PCM_PARAMS_H
#define RELIEFNT_SOUND_PCM_PARAMS_H
#include <sound/pcm.h>

static inline unsigned int snd_mask_min(const struct snd_mask *mask)
{
    for (unsigned i = 0; i < sizeof(mask->bits) / sizeof(mask->bits[0]); ++i)
        if (mask->bits[i]) return i * 32 + __builtin_ctz(mask->bits[i]);
    return 0;
}
static inline snd_pcm_access_t params_access(const struct snd_pcm_hw_params *p)
{
    return snd_mask_min(hw_param_mask_c(p, SNDRV_PCM_HW_PARAM_ACCESS));
}
static inline snd_pcm_format_t params_format(const struct snd_pcm_hw_params *p)
{
    return snd_mask_min(hw_param_mask_c(p, SNDRV_PCM_HW_PARAM_FORMAT));
}
static inline snd_pcm_subformat_t params_subformat(const struct snd_pcm_hw_params *p)
{
    return snd_mask_min(hw_param_mask_c(p, SNDRV_PCM_HW_PARAM_SUBFORMAT));
}
static inline unsigned int params_period_bytes(const struct snd_pcm_hw_params *p)
{
    return hw_param_interval_c(p, SNDRV_PCM_HW_PARAM_PERIOD_BYTES)->min;
}
#endif
