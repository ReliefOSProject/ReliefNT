/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_SOUND_PCM_H
#define RELIEFNT_SOUND_PCM_H
#include <linux/types.h>
#include <sound/asound.h>
#include <sound/core.h>

#define SNDRV_PCM_TRIGGER_STOP          0
#define SNDRV_PCM_TRIGGER_START         1
#define SNDRV_PCM_TRIGGER_PAUSE_PUSH    3
#define SNDRV_PCM_TRIGGER_PAUSE_RELEASE 4
#define SNDRV_PCM_TRIGGER_SUSPEND       5
#define SNDRV_PCM_TRIGGER_RESUME        6
#define SNDRV_PCM_TRIGGER_DRAIN         7
#define SNDRV_PCM_POS_XRUN ((snd_pcm_uframes_t)-1)

/** Native ALSA time64 status. Timestamps use explicit signed fields in the kernel. */
struct snd_pcm_status64 {
    snd_pcm_state_t state;
    u8 rsvd[4];
    s64 trigger_tstamp_sec, trigger_tstamp_nsec;
    s64 tstamp_sec, tstamp_nsec;
    snd_pcm_uframes_t appl_ptr, hw_ptr;
    snd_pcm_sframes_t delay;
    snd_pcm_uframes_t avail, avail_max, overrange;
    snd_pcm_state_t suspended_state;
    u32 audio_tstamp_data;
    s64 audio_tstamp_sec, audio_tstamp_nsec;
    s64 driver_tstamp_sec, driver_tstamp_nsec;
    u32 audio_tstamp_accuracy;
    u8 reserved[20];
};
#define SNDRV_PCM_IOCTL_STATUS64 _IOR('A', 0x20, struct snd_pcm_status64)
#define SNDRV_PCM_IOCTL_STATUS_EXT64 _IOWR('A', 0x24, struct snd_pcm_status64)

struct snd_pcm_substream;
struct snd_pcm_ops {
    int (*open)(struct snd_pcm_substream *);
    int (*close)(struct snd_pcm_substream *);
    int (*ioctl)(struct snd_pcm_substream *, unsigned int cmd, void *arg);
    int (*hw_params)(struct snd_pcm_substream *, struct snd_pcm_hw_params *);
    int (*hw_free)(struct snd_pcm_substream *);
    int (*prepare)(struct snd_pcm_substream *);
    int (*trigger)(struct snd_pcm_substream *, int cmd);
    int (*sync_stop)(struct snd_pcm_substream *);
    snd_pcm_uframes_t (*pointer)(struct snd_pcm_substream *);
};

struct snd_pcm_str {
    struct device *dev;
    int stream;
    struct snd_pcm *pcm;
    unsigned int substream_count, substream_opened;
    struct snd_pcm_substream *substream;
    const struct snd_pcm_ops *ops;
};
struct snd_pcm {
    struct snd_card *card;
    int device;
    unsigned int info_flags;
    unsigned short dev_class, dev_subclass;
    char id[64], name[80];
    struct snd_pcm_str streams[2];
    void *private_data;
    void (*private_free)(struct snd_pcm *);
    bool nonatomic;
};
int snd_pcm_new(struct snd_card *card, const char *id, int device, int playback_count,
                int capture_count, struct snd_pcm **rpcm);
void snd_pcm_set_ops(struct snd_pcm *pcm, int direction, const struct snd_pcm_ops *ops);

#define SNDRV_PCM_FMTBIT_S8     (1ULL << SNDRV_PCM_FORMAT_S8)
#define SNDRV_PCM_FMTBIT_U8     (1ULL << SNDRV_PCM_FORMAT_U8)
#define SNDRV_PCM_SUBFMTBIT_STD        (1U << SNDRV_PCM_SUBFORMAT_STD)
#define SNDRV_PCM_SUBFMTBIT_MSBITS_MAX (1U << SNDRV_PCM_SUBFORMAT_MSBITS_MAX)
#define SNDRV_PCM_SUBFMTBIT_MSBITS_20  (1U << SNDRV_PCM_SUBFORMAT_MSBITS_20)
#define SNDRV_PCM_SUBFMTBIT_MSBITS_24  (1U << SNDRV_PCM_SUBFORMAT_MSBITS_24)
#define SNDRV_PCM_FMTBIT_S16_LE (1ULL << SNDRV_PCM_FORMAT_S16_LE)
#define SNDRV_PCM_FMTBIT_S20_LE (1ULL << SNDRV_PCM_FORMAT_S20_LE)
#define SNDRV_PCM_FMTBIT_S24_LE (1ULL << SNDRV_PCM_FORMAT_S24_LE)
#define SNDRV_PCM_FMTBIT_S32_LE (1ULL << SNDRV_PCM_FORMAT_S32_LE)
#define SNDRV_PCM_RATE_8000    (1U << 1)
#define SNDRV_PCM_RATE_11025   (1U << 2)
#define SNDRV_PCM_RATE_16000   (1U << 3)
#define SNDRV_PCM_RATE_22050   (1U << 4)
#define SNDRV_PCM_RATE_32000   (1U << 5)
#define SNDRV_PCM_RATE_44100   (1U << 6)
#define SNDRV_PCM_RATE_48000   (1U << 7)
#define SNDRV_PCM_RATE_8000_44100 (SNDRV_PCM_RATE_8000 | SNDRV_PCM_RATE_11025 | \
                                   SNDRV_PCM_RATE_16000 | SNDRV_PCM_RATE_22050 | \
                                   SNDRV_PCM_RATE_32000 | SNDRV_PCM_RATE_44100)
#define SNDRV_PCM_RATE_8000_48000 (SNDRV_PCM_RATE_8000_44100 | SNDRV_PCM_RATE_48000)
#define SNDRV_PCM_RATE_88200   (1U << 9)
#define SNDRV_PCM_RATE_96000   (1U << 10)
#define SNDRV_PCM_RATE_176400  (1U << 11)
#define SNDRV_PCM_RATE_192000  (1U << 12)

struct snd_pcm_hardware {
    unsigned int info;
    u64 formats;
    u32 subformats;
    unsigned int rates, rate_min, rate_max, channels_min, channels_max;
    size_t buffer_bytes_max, period_bytes_min, period_bytes_max;
    unsigned int periods_min, periods_max;
    size_t fifo_size;
};

struct snd_pcm_hw_rule;
typedef int (*snd_pcm_hw_rule_func_t)(struct snd_pcm_hw_params *, struct snd_pcm_hw_rule *);
struct snd_pcm_hw_rule {
    unsigned int cond;
    int var, deps[5];
    snd_pcm_hw_rule_func_t func;
    void *private;
};
struct snd_pcm_hw_constraints {
    struct snd_mask masks[SNDRV_PCM_HW_PARAM_LAST_MASK - SNDRV_PCM_HW_PARAM_FIRST_MASK + 1];
    struct snd_interval intervals[SNDRV_PCM_HW_PARAM_LAST_INTERVAL - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL + 1];
    unsigned int rules_num, rules_all;
    struct snd_pcm_hw_rule *rules;
};
struct snd_pcm_hw_constraint_list {
    const unsigned int *list;
    unsigned int count, mask;
};
static inline struct snd_mask *constrs_mask(struct snd_pcm_hw_constraints *c, snd_pcm_hw_param_t p)
{
    return &c->masks[p - SNDRV_PCM_HW_PARAM_FIRST_MASK];
}
static inline struct snd_interval *constrs_interval(struct snd_pcm_hw_constraints *c, snd_pcm_hw_param_t p)
{
    return &c->intervals[p - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
}

struct snd_pcm_runtime {
    snd_pcm_state_t state;
    snd_pcm_access_t access;
    snd_pcm_format_t format;
    snd_pcm_subformat_t subformat;
    unsigned int rate, channels;
    snd_pcm_uframes_t period_size;
    unsigned int periods;
    snd_pcm_uframes_t buffer_size, min_align;
    size_t byte_align;
    unsigned int frame_bits, sample_bits, info, rate_num, rate_den;
    int tstamp_mode;
    unsigned int period_step;
    snd_pcm_uframes_t start_threshold, stop_threshold;
    snd_pcm_uframes_t silence_threshold, silence_size, boundary;
    struct snd_pcm_mmap_status *status;
    struct snd_pcm_mmap_control *control;
    void *private_data;
    struct snd_pcm_hardware hw;
    struct snd_pcm_hw_constraints hw_constraints;
    int tstamp_type;
    unsigned char *dma_area;
    dma_addr_t dma_addr;
    size_t dma_bytes;
};

int snd_pcm_hw_rule_add(struct snd_pcm_runtime *runtime, unsigned int cond, int var,
                        snd_pcm_hw_rule_func_t func, void *private, int dep, ...);
int snd_pcm_hw_constraint_mask64(struct snd_pcm_runtime *runtime, snd_pcm_hw_param_t var, u64 mask);
int snd_pcm_hw_constraint_integer(struct snd_pcm_runtime *runtime, snd_pcm_hw_param_t var);
int snd_pcm_hw_constraint_minmax(struct snd_pcm_runtime *runtime, snd_pcm_hw_param_t var,
                                 unsigned int min, unsigned int max);
int snd_pcm_hw_constraint_step(struct snd_pcm_runtime *runtime, unsigned int cond,
                               snd_pcm_hw_param_t var, unsigned long step);
int snd_pcm_hw_constraint_list(struct snd_pcm_runtime *runtime, unsigned int cond,
                               snd_pcm_hw_param_t var, const struct snd_pcm_hw_constraint_list *list);
int snd_pcm_hw_constraint_pow2(struct snd_pcm_runtime *runtime, unsigned int cond,
                               snd_pcm_hw_param_t var);
int snd_interval_refine(struct snd_interval *i, const struct snd_interval *v);
int snd_interval_list(struct snd_interval *i, unsigned int count, const unsigned int *list,
                      unsigned int mask);
static inline int snd_pcm_hw_constraint_single(struct snd_pcm_runtime *runtime,
                                                snd_pcm_hw_param_t var, unsigned int value)
{
    return snd_pcm_hw_constraint_minmax(runtime, var, value, value);
}

struct snd_pcm_substream {
    struct snd_pcm *pcm;
    struct snd_pcm_str *pstr;
    void *private_data;
    int number;
    int stream;
    const struct snd_pcm_ops *ops;
    struct snd_pcm_runtime *runtime;
    uint32_t stream_id;
};

#define snd_pcm_substream_chip(s) ((s)->private_data)
void snd_pcm_period_elapsed(struct snd_pcm_substream *substream);

static inline struct snd_mask *hw_param_mask(struct snd_pcm_hw_params *p, snd_pcm_hw_param_t var)
{
    return &p->masks[var - SNDRV_PCM_HW_PARAM_FIRST_MASK];
}
static inline const struct snd_mask *hw_param_mask_c(const struct snd_pcm_hw_params *p,
                                                      snd_pcm_hw_param_t var)
{
    return &p->masks[var - SNDRV_PCM_HW_PARAM_FIRST_MASK];
}
static inline struct snd_interval *hw_param_interval(struct snd_pcm_hw_params *p,
                                                     snd_pcm_hw_param_t var)
{
    return &p->intervals[var - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
}
static inline const struct snd_interval *hw_param_interval_c(const struct snd_pcm_hw_params *p,
                                                             snd_pcm_hw_param_t var)
{
    return &p->intervals[var - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
}
static inline unsigned int params_channels(const struct snd_pcm_hw_params *p)
{
    return hw_param_interval_c(p, SNDRV_PCM_HW_PARAM_CHANNELS)->min;
}
static inline unsigned int params_rate(const struct snd_pcm_hw_params *p)
{
    return hw_param_interval_c(p, SNDRV_PCM_HW_PARAM_RATE)->min;
}
static inline unsigned int params_period_size(const struct snd_pcm_hw_params *p)
{
    return hw_param_interval_c(p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE)->min;
}
static inline unsigned int params_periods(const struct snd_pcm_hw_params *p)
{
    return hw_param_interval_c(p, SNDRV_PCM_HW_PARAM_PERIODS)->min;
}
static inline unsigned int params_buffer_size(const struct snd_pcm_hw_params *p)
{
    return hw_param_interval_c(p, SNDRV_PCM_HW_PARAM_BUFFER_SIZE)->min;
}
static inline unsigned int params_buffer_bytes(const struct snd_pcm_hw_params *p)
{
    return hw_param_interval_c(p, SNDRV_PCM_HW_PARAM_BUFFER_BYTES)->min;
}

static inline ssize_t frames_to_bytes(struct snd_pcm_runtime *r, snd_pcm_sframes_t frames)
{
    return frames * r->frame_bits / 8;
}
static inline snd_pcm_sframes_t bytes_to_frames(struct snd_pcm_runtime *r, ssize_t bytes)
{
    return bytes * 8 / r->frame_bits;
}
static inline size_t snd_pcm_lib_buffer_bytes(struct snd_pcm_substream *s)
{
    return frames_to_bytes(s->runtime, s->runtime->buffer_size);
}
static inline size_t snd_pcm_lib_period_bytes(struct snd_pcm_substream *s)
{
    return frames_to_bytes(s->runtime, s->runtime->period_size);
}

/* Use only committed pointers. User-writable control pages are imported and
 * validated separately under the stream lock. Values above buffer_size signal
 * a possible XRUN and must not be clamped to the ring capacity here. */
static inline snd_pcm_uframes_t snd_pcm_capture_avail(struct snd_pcm_runtime *r)
{
    snd_pcm_uframes_t hw = r->status->hw_ptr, appl = r->control->appl_ptr;
    return hw >= appl ? hw - appl : r->boundary - (appl - hw);
}
static inline snd_pcm_uframes_t snd_pcm_playback_avail(struct snd_pcm_runtime *r)
{
    snd_pcm_uframes_t avail = snd_pcm_capture_avail(r) + r->buffer_size;
    return avail < r->boundary ? avail : avail - r->boundary;
}
#endif
