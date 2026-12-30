#include <linux/spinlock.h>
#include "pcm_internal.h"
#include "pcm_formats.h"
#include <reliefnt/mm.h>

static uint32_t audio_pcm_container_bytes(uint32_t sample_bits);

static uint64_t audio_pcm_format_bit(uint32_t sample_bits);

static uint64_t audio_pcm_rate_bit(uint32_t rate);

static int audio_pcm_validate(const struct audio_pcm *pcm, const struct audio_params *params,
                             uint64_t format, uint32_t *bytes);

/** @brief Select a core-owned DMA ring in OPEN/SETUP/PREPARED.
 * @param pcm Live OFD-owned stream; serialized in task context.
 * @param selection Borrowed validated hardware and memory-format configuration.
 * @return Zero, -EBADFD for state/data mappings, validation/device errno, or
 *         -EFAULT when the selected CPU alias has no kernel physical mapping.
 * The caller retains ownership; IRQ-safe locks protect published counters.
 * The DMA descriptor keeps the CPU alias separately from its physical bus
 * address and retains an existing device bus mapping for an unchanged ring.
 */
static int audio_pcm_hw_params_selected(struct audio_pcm *pcm,
                                         const struct audio_params_ext *selection,
                                         snd_pcm_access_t access);


static uint32_t audio_pcm_container_bytes(uint32_t sample_bits)
{
    if (sample_bits <= 8u) return 1u;
    if (sample_bits <= 16u) return 2u;
    if (sample_bits <= 32u) return 4u;
    return 0u;
}

static uint64_t audio_pcm_format_bit(uint32_t sample_bits)
{
    if (sample_bits == 8u) return AUDIO_FORMAT_S8;
    if (sample_bits == 16u) return AUDIO_FORMAT_S16_LE;
    if (sample_bits == 20u) return AUDIO_FORMAT_S20_LE;
    if (sample_bits == 24u) return AUDIO_FORMAT_S24_LE;
    if (sample_bits == 32u) return AUDIO_FORMAT_S32_LE;
    return 0;
}

static uint64_t audio_pcm_rate_bit(uint32_t rate)
{
    for (size_t i = 0; i < sizeof(audio_alsa_rates) / sizeof(audio_alsa_rates[0]); ++i)
        if (audio_alsa_rates[i].rate == rate)
            return audio_alsa_rates[i].capability;
    return 0;
}

static snd_pcm_subformat_t pcm_subformat(unsigned int format)
{
    switch (format) {
    case AUDIO_SUBFORMAT_MSBITS_20: return SNDRV_PCM_SUBFORMAT_MSBITS_20;
    case AUDIO_SUBFORMAT_MSBITS_24: return SNDRV_PCM_SUBFORMAT_MSBITS_24;
    case AUDIO_SUBFORMAT_MSBITS_MAX: return SNDRV_PCM_SUBFORMAT_MSBITS_MAX;
    default: return SNDRV_PCM_SUBFORMAT_STD;
    }
}

/** @brief Translate provider capabilities once per open or HW_FREE.
 * The PCM owns both substream and runtime. Trusted counters are separate from
 * writable mappings. Before configuration progress has no ring to advance.
 */
void audio_pcm_runtime_init(struct audio_pcm *pcm)
{
    const struct audio_format_caps *ext = &pcm->format_caps;
    const struct audio_caps *caps = &ext->pcm;
    struct snd_pcm_hardware hw = {
        .info = SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_MMAP_VALID | SNDRV_PCM_INFO_INTERLEAVED,
        .channels_min = caps->channels_min, .channels_max = caps->channels_max,
        .period_bytes_min = caps->period_bytes_min, .period_bytes_max = caps->period_bytes_max,
        .periods_min = ext->period_count_min ? ext->period_count_min : 1,
        .periods_max = ext->period_count_max ? ext->period_count_max : UINT_MAX,
        .buffer_bytes_max = caps->buffer_bytes_max && caps->buffer_bytes_max < AUDIO_PCM_BUFFER_BYTES ?
                            caps->buffer_bytes_max : AUDIO_PCM_BUFFER_BYTES,
    };
    for (size_t i = 0; i < sizeof(audio_alsa_formats) / sizeof(audio_alsa_formats[0]); ++i)
        if (caps->formats & audio_alsa_formats[i].capability)
            hw.formats |= 1ULL << audio_alsa_formats[i].number;
    for (size_t i = 0; i < sizeof(audio_alsa_rates) / sizeof(audio_alsa_rates[0]); ++i) {
        const struct audio_alsa_rate *rate = &audio_alsa_rates[i];
        if (!(caps->rates & rate->capability)) continue;
        hw.rates |= rate->mask;
        if (!hw.rate_min) hw.rate_min = rate->rate;
        hw.rate_max = rate->rate;
    }
    for (unsigned i = 0; i < 6; ++i) {
        if (!(ext->format_bits[i] & caps->formats)) continue;
        for (unsigned j = 0; j <= AUDIO_SUBFORMAT_MSBITS_MAX; ++j)
            if (ext->subformats[i] & (1u << j)) hw.subformats |= 1u << pcm_subformat(j);
    }
    struct snd_pcm_hw_constraints constraints = pcm->runtime.hw_constraints;
    if (!pcm->substream.pstr) {
        __builtin_memset(constraints.masks, 0xff, sizeof(constraints.masks));
        for (unsigned int i = 0; i < sizeof(constraints.intervals) / sizeof(*constraints.intervals); ++i)
            constraints.intervals[i].max = UINT_MAX;
    } else hw = pcm->runtime.hw;
    void *driver = pcm->runtime.private_data;
    pcm->runtime = (struct snd_pcm_runtime){
        .hw_constraints = constraints,
        .state = SNDRV_PCM_STATE_OPEN, .hw = hw, .status = &pcm->status,
        .control = &pcm->control, .boundary = 1, .private_data = driver,
    };
    /* HW_FREE resets ring geometry, not the open substream or its driver. */
    pcm->pcm_dev.device = pcm->device;
    if (!pcm->substream.pstr) pcm->substream.pcm = &pcm->pcm_dev;
    pcm->substream.stream = pcm->direction;
    pcm->substream.runtime = &pcm->runtime;
}

/** @brief Intersect the driver's ->open() hardware constraints with the supported UAPI. */
void audio_pcm_apply_hw(struct audio_pcm *pcm)
{
    const struct snd_pcm_hardware *hw = &pcm->runtime.hw;
    struct audio_format_caps *ext = &pcm->format_caps;
    struct audio_caps *caps = &ext->pcm;
    for (size_t i = 0; i < sizeof(audio_alsa_formats) / sizeof(audio_alsa_formats[0]); ++i)
        if (!(hw->formats & (1ULL << audio_alsa_formats[i].number)))
            caps->formats &= ~audio_alsa_formats[i].capability;
    for (size_t i = 0; i < sizeof(audio_alsa_rates) / sizeof(audio_alsa_rates[0]); ++i) {
        const struct audio_alsa_rate *r = &audio_alsa_rates[i];
        if (!(hw->rates & r->mask) || r->rate < hw->rate_min || (hw->rate_max && r->rate > hw->rate_max))
            caps->rates &= ~r->capability;
    }
    if (hw->channels_min > caps->channels_min) caps->channels_min = hw->channels_min;
    if (hw->channels_max < caps->channels_max) caps->channels_max = hw->channels_max;
    if (hw->period_bytes_min > caps->period_bytes_min)
        caps->period_bytes_min = hw->period_bytes_min > UINT_MAX ? UINT_MAX : hw->period_bytes_min;
    if (hw->period_bytes_max < caps->period_bytes_max) caps->period_bytes_max = hw->period_bytes_max;
    if (!caps->buffer_bytes_max || hw->buffer_bytes_max < caps->buffer_bytes_max)
        caps->buffer_bytes_max = hw->buffer_bytes_max > AUDIO_PCM_BUFFER_BYTES ?
                                 AUDIO_PCM_BUFFER_BYTES : hw->buffer_bytes_max;
    if (hw->subformats) {
        for (unsigned int i = 0; i < 6; ++i) {
            if (ext->format_bits[i] != AUDIO_FORMAT_S32_LE) continue;
            ext->subformats[i] = 0;
            for (unsigned int j = 0; j <= AUDIO_SUBFORMAT_MSBITS_MAX; ++j)
                if (hw->subformats & (1U << pcm_subformat(j))) ext->subformats[i] |= 1U << j;
        }
    }
    ext->period_count_min = hw->periods_min;
    ext->period_count_max = hw->periods_max;
    pcm->caps = *caps;
}

/* Present a single negotiated ALSA tuple for both ALSA and OSS callers. */
static void pcm_set_interval(struct snd_pcm_hw_params *hw, snd_pcm_hw_param_t key, uint32_t value)
{
    *hw_param_interval(hw, key) = (struct snd_interval){.min = value, .max = value, .integer = 1};
}

static int configure_substream(struct audio_pcm *pcm, const struct audio_params_ext *selection,
                               snd_pcm_access_t access, snd_pcm_format_t format)
{
    const struct audio_params *p = &selection->pcm;
    struct snd_pcm_hw_params hw = {
        .msbits = selection->significant_bits, .rate_num = p->rate, .rate_den = 1,
        .info = pcm->runtime.hw.info,
    };
    const unsigned int masks[] = {access, format, pcm_subformat(selection->subformat)};
    for (unsigned int i = 0; i < sizeof(masks) / sizeof(masks[0]); ++i) {
        if (masks[i] >= SNDRV_MASK_MAX) return -EINVAL;
        hw.masks[i].bits[masks[i] / 32] = 1u << (masks[i] % 32);
    }
    pcm_set_interval(&hw, SNDRV_PCM_HW_PARAM_SAMPLE_BITS, p->frame_bytes * 8 / p->channels);
    pcm_set_interval(&hw, SNDRV_PCM_HW_PARAM_FRAME_BITS, p->frame_bytes * 8);
    pcm_set_interval(&hw, SNDRV_PCM_HW_PARAM_CHANNELS, p->channels);
    pcm_set_interval(&hw, SNDRV_PCM_HW_PARAM_RATE, p->rate);
    pcm_set_interval(&hw, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, p->period_frames);
    pcm_set_interval(&hw, SNDRV_PCM_HW_PARAM_PERIOD_BYTES, p->period_frames * p->frame_bytes);
    pcm_set_interval(&hw, SNDRV_PCM_HW_PARAM_PERIODS, p->buffer_frames / p->period_frames);
    pcm_set_interval(&hw, SNDRV_PCM_HW_PARAM_BUFFER_SIZE, p->buffer_frames);
    pcm_set_interval(&hw, SNDRV_PCM_HW_PARAM_BUFFER_BYTES, p->buffer_frames * p->frame_bytes);
    pcm_set_interval(&hw, SNDRV_PCM_HW_PARAM_PERIOD_TIME, (uint64_t)p->period_frames * 1000000 / p->rate);
    pcm_set_interval(&hw, SNDRV_PCM_HW_PARAM_BUFFER_TIME, (uint64_t)p->buffer_frames * 1000000 / p->rate);
    int err = snd_pcm_hw_apply_rules(&pcm->runtime, &hw);
    return err < 0 ? err : audio_stream_hw_params(pcm->stream, &hw);
}

static int audio_pcm_validate(const struct audio_pcm *pcm, const struct audio_params *params,
                             uint64_t format, uint32_t *bytes)
{
    if (!params || !params->rate || !params->channels || !params->sample_bits ||
        !params->period_frames || !params->buffer_frames ||
        params->buffer_frames < params->period_frames ||
        params->buffer_frames % params->period_frames) return -EINVAL;
    uint32_t container = audio_pcm_container_bytes(params->sample_bits);
    if (!container || params->channels > UINT32_MAX / container ||
        params->frame_bytes != params->channels * container) return -EINVAL;
    uint64_t rate = audio_pcm_rate_bit(params->rate);
    if ((pcm->caps.formats && !(pcm->caps.formats & format)) ||
        (pcm->caps.rates && !(pcm->caps.rates & rate)) ||
        (pcm->caps.channels_min && params->channels < pcm->caps.channels_min) ||
        (pcm->caps.channels_max && params->channels > pcm->caps.channels_max)) return -EINVAL;
    if (params->frame_bytes > UINT32_MAX / params->buffer_frames) return -EOVERFLOW;
    *bytes = params->frame_bytes * params->buffer_frames;
    if (*bytes > AUDIO_PCM_BUFFER_BYTES ||
        (pcm->caps.buffer_bytes_max && *bytes > pcm->caps.buffer_bytes_max)) return -EINVAL;
    uint32_t period_bytes = params->frame_bytes * params->period_frames;
    if ((pcm->caps.period_bytes_min && period_bytes < pcm->caps.period_bytes_min) ||
        (pcm->caps.period_bytes_max && period_bytes > pcm->caps.period_bytes_max)) return -EINVAL;
    return 0;
}

/** @brief Select a core-owned DMA ring in OPEN/SETUP/PREPARED.
 * @param pcm Live OFD-owned stream; serialized in task context.
 * @param selection Borrowed validated hardware and memory-format configuration.
 * @return Zero, -EBADFD for state/data mappings, or validation/device errno.
 * The caller retains ownership; IRQ-safe locks protect published counters.
 */
static int audio_pcm_hw_params_selected(struct audio_pcm *pcm,
                                         const struct audio_params_ext *selection,
                                         snd_pcm_access_t access)
{
    if (!pcm || !selection) return -EINVAL;
    const struct audio_params *params = &selection->pcm;
    enum audio_pcm_state state;
    int ret = audio_pcm_live_state(pcm, &state);
    if (ret) return ret;
    uint64_t mapping_flags;
    raw_spin_lock_irqsave(&pcm->lock, mapping_flags);
    uint32_t mapping_refs = pcm->data_refs;
    raw_spin_unlock_irqrestore(&pcm->lock, mapping_flags);
    if (mapping_refs) return -EBADFD;
    if (state != AUDIO_PCM_OPEN && state != AUDIO_PCM_SETUP && state != AUDIO_PCM_PREPARED)
        return -EBADFD;
    uint32_t bytes;
    ret = audio_pcm_validate(pcm, params, selection->format, &bytes);
    if (ret) return ret;
    uint32_t period_bytes = params->period_frames * params->frame_bytes;
    uint32_t periods = params->buffer_frames / params->period_frames;
    const struct audio_format_caps *caps = &pcm->format_caps;
    if ((caps->format_step_bytes && period_bytes % caps->format_step_bytes) ||
        (caps->period_count_min && periods < caps->period_count_min) ||
        (caps->period_count_max && periods > caps->period_count_max)) return -EINVAL;
    snd_pcm_format_t format = -1;
    for (size_t i = 0; i < sizeof(audio_alsa_formats) / sizeof(audio_alsa_formats[0]); ++i)
        if (selection->format == audio_alsa_formats[i].capability)
            format = audio_alsa_formats[i].number;
    if (format == (snd_pcm_format_t)-1) return -EINVAL;
    void *new_storage = NULL;
    uint8_t *buffer = NULL;
    ret = audio_pcm_prepare_buffer(pcm, bytes, &new_storage, &buffer);
    if (ret) return ret;
    uint64_t dma_bus = mm_virt_to_phys(buffer);
    uint64_t flags;
    raw_spin_lock_irqsave(&pcm->lock, flags);
    /* A device may have installed an IOMMU/bus address for this same backing.
     * Keep it across format renegotiation; mmap still translates the CPU alias
     * independently to the physical pages that user page tables must map. */
    if (pcm->dma.kernel == buffer && pcm->dma.bus) dma_bus = pcm->dma.bus;
    if (!dma_bus) {
        raw_spin_unlock_irqrestore(&pcm->lock, flags);
        kernel_free(new_storage);
        return -EFAULT;
    }
    if (!audio_pcm_connected_locked(pcm)) {
        raw_spin_unlock_irqrestore(&pcm->lock, flags);
        kernel_free(new_storage);
        return -ENODEV;
    }
    if (pcm->substream.ops) {
        struct snd_pcm_runtime *rt = &pcm->runtime;
        unsigned char *old_area = rt->dma_area;
        uint64_t old_addr = rt->dma_addr;
        size_t old_bytes = rt->dma_bytes;
        rt->dma_area = buffer;
        rt->dma_addr = dma_bus;
        rt->dma_bytes = bytes;
        raw_spin_unlock_irqrestore(&pcm->lock, flags);
        ret = configure_substream(pcm, selection, access, format);
        raw_spin_lock_irqsave(&pcm->lock, flags);
        if (ret) {
            rt->dma_area = old_area;
            rt->dma_addr = old_addr;
            rt->dma_bytes = old_bytes;
            raw_spin_unlock_irqrestore(&pcm->lock, flags);
            kernel_free(new_storage);
            return ret;
        }
        if (!audio_pcm_connected_locked(pcm)) {
            /* A successful hw_params may have retained this backing until close. */
            if (new_storage) {
                pcm->extended_storage = new_storage;
                pcm->extended_buffer = buffer;
            }
            raw_spin_unlock_irqrestore(&pcm->lock, flags);
            return -ENODEV;
        }
    }
    if (new_storage) {
        pcm->extended_storage = new_storage;
        pcm->extended_buffer = buffer;
    }
    pcm->params = *params;
    pcm->selected = *selection;
    pcm->dma = (struct audio_dma){.kernel = buffer,
                                  .bus = dma_bus,
                                  .bytes = bytes};
    struct snd_pcm_runtime *runtime = &pcm->runtime;
    runtime->access = access;
    runtime->format = format;
    runtime->subformat = pcm_subformat(selection->subformat);
    runtime->rate = runtime->rate_num = params->rate;
    runtime->rate_den = 1;
    runtime->channels = params->channels;
    runtime->period_size = params->period_frames;
    runtime->periods = periods;
    runtime->buffer_size = params->buffer_frames;
    runtime->frame_bits = params->frame_bytes * 8;
    runtime->sample_bits = runtime->frame_bits / params->channels;
    runtime->byte_align = params->frame_bytes;
    runtime->min_align = runtime->period_step = 1;
    runtime->info = runtime->hw.info;
    runtime->dma_area = buffer;
    runtime->dma_addr = dma_bus;
    runtime->dma_bytes = bytes;
    runtime->tstamp_mode = SNDRV_PCM_TSTAMP_NONE;
    runtime->control->avail_min = runtime->period_size;
    runtime->start_threshold = 1;
    runtime->stop_threshold = runtime->buffer_size;
    runtime->silence_threshold = runtime->silence_size = 0;
    runtime->boundary = runtime->buffer_size;
    while (runtime->boundary <= (LONG_MAX - runtime->buffer_size) / 2)
        runtime->boundary *= 2;
    ++pcm->generation;
    pcm->file_refs = 1;
    audio_pcm_reset_locked(pcm);
    pcm->runtime.state = AUDIO_PCM_SETUP;
    audio_pcm_publish_locked(pcm);
    raw_spin_unlock_irqrestore(&pcm->lock, flags);
    return 0;
}

/** @brief Select the legacy signed sample format by its precision.
 * @param pcm Borrowed OFD-owned PCM, serialized in task context.
 * @param params Borrowed hardware geometry and precision.
 * @return Zero or state/geometry errno. No ownership transfer; IRQ-safe commit.
 */
int audio_pcm_hw_params(struct audio_pcm *pcm, const struct audio_params *params)
{
    if (!params) return -EINVAL;
    struct audio_params_ext selection = {.pcm = *params,
        .format = (uint32_t)audio_pcm_format_bit(params->sample_bits),
        .subformat = AUDIO_SUBFORMAT_STD, .significant_bits = params->sample_bits};
    return audio_pcm_hw_params_selected(pcm, &selection, SNDRV_PCM_ACCESS_RW_INTERLEAVED);
}

/** @brief Query the actual selected-format and DMA geometry constraints.
 * @param pcm Borrowed live OFD-owned PCM, serialized in task context.
 * @param caps Receives a copy; caller owns the output storage.
 * @return Zero or -EINVAL/-ENODEV; IRQ-safe snapshot, no module callback.
 */
int audio_pcm_format_caps(struct audio_pcm *pcm, struct audio_format_caps *caps)
{
    if (!pcm || !caps) return -EINVAL;
    uint64_t flags;
    raw_spin_lock_irqsave(&pcm->lock, flags);
    int ret = pcm->live ? 0 : -ENODEV;
    if (!ret) *caps = pcm->format_caps;
    raw_spin_unlock_irqrestore(&pcm->lock, flags);
    return ret;
}

/** @brief Commit an explicit ALSA/OSS memory format and subformat.
 * @param pcm Borrowed OFD-owned PCM, serialized in task context.
 * @param selection Borrowed exact format, precision and DMA geometry.
 * @return Zero or -EINVAL/state/device errno. No ownership transfer.
 * Hardware preparation occurs later; IRQ-safe commit never invokes the driver.
 */
int audio_pcm_hw_params_access(struct audio_pcm *pcm, const struct audio_params_ext *selection,
                               snd_pcm_access_t access)
{
    if (!pcm || !selection || selection->subformat > AUDIO_SUBFORMAT_MSBITS_MAX)
        return -EINVAL;
    uint32_t allowed = 0;
    for (unsigned i = 0; i < 6; ++i)
        if (pcm->format_caps.format_bits[i] == selection->format)
            allowed |= pcm->format_caps.subformats[i];
    if (!(allowed & (1u << selection->subformat))) return -EINVAL;
    return audio_pcm_hw_params_selected(pcm, selection, access);
}

int audio_pcm_hw_params_format(struct audio_pcm *pcm, const struct audio_params_ext *selection)
{
    return audio_pcm_hw_params_access(pcm, selection, SNDRV_PCM_ACCESS_RW_INTERLEAVED);
}

/** @brief Release a stopped PCM configuration while retaining its open lease.
 * @param pcm OFD-owned stream, serialized in task context; must be non-NULL.
 * @return Zero, -EBADFD unless SETUP/PREPARED without data mappings, or errno.
 * Hardware STOP precedes clearing the core ring; no backing page is freed.
 * A concurrent fatal disconnect returns -ENODEV even if STOP reports an error.
 */
int audio_pcm_hw_free(struct audio_pcm *pcm)
{
    if (!pcm) return -EINVAL;
    uint64_t flags;
    raw_spin_lock_irqsave(&pcm->lock, flags);
    if (!audio_pcm_connected_locked(pcm)) {
        audio_pcm_publish_locked(pcm);
        raw_spin_unlock_irqrestore(&pcm->lock, flags);
        return -ENODEV;
    }
    if (pcm->data_refs || (pcm->runtime.state != AUDIO_PCM_SETUP &&
                              pcm->runtime.state != AUDIO_PCM_PREPARED)) {
        audio_pcm_publish_locked(pcm);
        raw_spin_unlock_irqrestore(&pcm->lock, flags);
        return -EBADFD;
    }
    enum audio_pcm_state state = pcm->runtime.state;
    audio_pcm_publish_locked(pcm);
    raw_spin_unlock_irqrestore(&pcm->lock, flags);
    int ret = state == AUDIO_PCM_PREPARED
        ? audio_stream_trigger(pcm->stream, AUDIO_STOP) : 0;
    if (!ret && pcm->substream.ops) ret = audio_stream_hw_free(pcm->stream);
    raw_spin_lock_irqsave(&pcm->lock, flags);
    if (!audio_pcm_connected_locked(pcm)) {
        raw_spin_unlock_irqrestore(&pcm->lock, flags);
        return -ENODEV;
    }
    if (ret) {
        raw_spin_unlock_irqrestore(&pcm->lock, flags);
        return ret;
    }
    audio_pcm_reset_locked(pcm);
    pcm->params = (struct audio_params){0};
    pcm->dma = (struct audio_dma){0};
    pcm->control.avail_min = 0;
    audio_pcm_runtime_init(pcm);
    audio_pcm_publish_control_locked(pcm);
    ++pcm->generation;
    audio_pcm_publish_locked(pcm);
    raw_spin_unlock_irqrestore(&pcm->lock, flags);
    return 0;
}

/** @brief Return the Linux identity of the OFD-owned PCM substream.
 * @param pcm Live core object; borrowed and serialized by task execution.
 * @param info Writable kernel-owned ALSA identity output.
 * @return Zero or -EINVAL/-ENODEV. No ownership transfer or user dereference.
 */
int audio_pcm_info(struct audio_pcm *pcm, struct snd_pcm_info *info)
{
    if (!pcm || !info) return -EINVAL;
    *info = (struct snd_pcm_info){.device = pcm->device, .stream = pcm->direction};
    return audio_card_pcm_info(pcm->card, info);
}

/** @brief Commit validated Linux software thresholds and clock selection.
 * @param pcm Configured live object borrowed by the OFD in task context.
 * @param params In/out kernel copy; boundary is returned on success.
 * @return Zero or -EINVAL/-EBADFD/-ENODEV. Validate before mutation under
 * the IRQ-safe PCM lock; caller retains all storage and reference ownership.
 */
int audio_pcm_sw_params(struct audio_pcm *pcm, struct snd_pcm_sw_params *params)
{
    if (!pcm || !params) return -EINVAL;
    uint64_t flags;
    raw_spin_lock_irqsave(&pcm->lock, flags);
    int ret = !pcm->live || pcm->runtime.state == AUDIO_PCM_DISCONNECTED ? -ENODEV :
              pcm->runtime.state == AUDIO_PCM_OPEN ? -EBADFD : 0;
    if (!ret && (params->tstamp_mode < 0 || params->tstamp_mode > SNDRV_PCM_TSTAMP_LAST ||
        (params->proto >= SNDRV_PCM_VERSION && params->tstamp_type > SNDRV_PCM_TSTAMP_TYPE_LAST) ||
        !params->avail_min ||
        (params->silence_size >= pcm->runtime.boundary ? params->silence_threshold != 0 :
         params->silence_size > params->silence_threshold ||
         params->silence_threshold > pcm->params.buffer_frames))) ret = -EINVAL;
    if (!ret) {
        pcm->runtime.tstamp_mode = params->tstamp_mode;
        if (params->proto >= SNDRV_PCM_VERSION) pcm->runtime.tstamp_type = params->tstamp_type;
        pcm->control.avail_min = params->avail_min;
        pcm->auto_start = 1;
        pcm->runtime.start_threshold = params->start_threshold;
        pcm->runtime.stop_threshold = params->stop_threshold;
        pcm->runtime.silence_threshold = params->silence_threshold;
        pcm->runtime.silence_size = params->silence_size;
        pcm->silence_initialized = 0;
        pcm->silence_covered = 0;
        if (pcm->runtime.state == AUDIO_PCM_RUNNING) audio_pcm_silence_locked(pcm);
        params->boundary = pcm->runtime.boundary;
        audio_pcm_publish_control_locked(pcm);
        audio_pcm_publish_locked(pcm);
    }
    raw_spin_unlock_irqrestore(&pcm->lock, flags);
    return ret;
}

/** @brief Select the Linux clock used by status and mmap timestamps.
 * @param pcm Borrowed live core object in serialized task context.
 * @param type Realtime, monotonic, or monotonic-raw ALSA clock selector.
 * @return Zero or -EINVAL/-ENODEV; selection changes under the IRQ-safe lock.
 */
int audio_pcm_tstamp(struct audio_pcm *pcm, int type)
{
    if (!pcm || type < 0 || type > SNDRV_PCM_TSTAMP_TYPE_LAST) return -EINVAL;
    uint64_t flags;
    raw_spin_lock_irqsave(&pcm->lock, flags);
    int ret = pcm->live ? 0 : -ENODEV;
    if (!ret) pcm->runtime.tstamp_type = type;
    raw_spin_unlock_irqrestore(&pcm->lock, flags);
    return ret;
}

/** @brief Report the selected interleaved mmap channel layout.
 * @param pcm Configured OFD-owned object; borrowed in task context.
 * @param info In/out kernel copy containing a zero-based channel index.
 * @return Zero, -EINVAL for invalid channel, or -EBADFD before HW_PARAMS.
 */
int audio_pcm_channel_info(struct audio_pcm *pcm, struct snd_pcm_channel_info *info)
{
    if (!pcm || !info) return -EINVAL;
    uint64_t flags;
    raw_spin_lock_irqsave(&pcm->lock, flags);
    int ret = !pcm->live ? -ENODEV : !pcm->params.frame_bytes ? -EBADFD :
              info->channel >= pcm->params.channels ? -EINVAL : 0;
    if (!ret) {
        info->offset = 0;
        info->first = info->channel * (pcm->params.frame_bytes / pcm->params.channels) * 8u;
        info->step = pcm->params.frame_bytes * 8u;
    }
    raw_spin_unlock_irqrestore(&pcm->lock, flags);
    return ret;
}
