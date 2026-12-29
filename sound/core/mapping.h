/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_SOUND_MAPPING_H
#define RELIEFNT_SOUND_MAPPING_H
#include <reliefnt/audio.h>
#include <reliefnt/device_mapping.h>
/** @brief Transfer one acquired PCM backing lease to a generic VMA object.
 * @param backing Valid acquired PCM mapping, caller-owned through failure.
 * @param out Required empty output, owns the backing only on success.
 * @return Zero or negative errno. Execution-owned task context; preserves the
 * caller's PCM reference on failure, final generic release consumes it once.
 */
int audio_mapping_adopt(const struct audio_pcm_mmap *backing,struct device_mapping **out);
#endif
