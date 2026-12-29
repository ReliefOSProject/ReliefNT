/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_PCI_PLAYBACK_H
#define RELIEFNT_PCI_PLAYBACK_H
#include <linux/pci.h>
#include <linux/mutex.h>
#include <sound/pcm.h>
#include <reliefnt/sound_card.h>
#include <reliefos/driver.h>

/* AC97 and AudioPCI both have a 32-bit hardware ring. Keep runtime->dma_area
 * as the ALSA application ring so high memory and mmap use the same path.
 * All accounting across the hardware boundary is in stereo S16_LE frames. */
struct pci_playback {
    struct snd_card *card;
    struct snd_pcm_substream *stream;
    int (*set_rate)(unsigned int rate);
    int (*enqueue)(const void *data, unsigned int frames);
    unsigned int (*pending)(void);
    int (*stop)(void);
    uint64_t submitted, played;
    snd_pcm_uframes_t position;
    bool variable_rate, running, prepared;
    struct mutex lock;
};

/* Control calls and task service can overlap. The interrupt side only reads
 * the published position and never spins on a driver programming registers. */
static inline void playback_lock(struct pci_playback *p)
{
    mutex_lock(&p->lock);
}

static inline void playback_unlock(struct pci_playback *p)
{
    mutex_unlock(&p->lock);
}

static int playback_open(struct snd_pcm_substream *ss)
{
    struct pci_playback *p = snd_pcm_substream_chip(ss);
    if (ss->stream != SNDRV_PCM_STREAM_PLAYBACK) return -ENODEV;
    playback_lock(p);
    int rc = p->stream ? -EBUSY : 0;
    if (!rc) p->stream = ss;
    playback_unlock(p);
    return rc;
}

static int playback_prepare(struct snd_pcm_substream *ss)
{
    struct pci_playback *p = snd_pcm_substream_chip(ss);
    struct snd_pcm_runtime *rt = ss->runtime;
    if (!rt->dma_area || rt->format != SNDRV_PCM_FORMAT_S16_LE || rt->channels != 2 ||
        rt->frame_bits != 32 || !rt->period_size || rt->buffer_size < 2 * rt->period_size ||
        rt->buffer_size > rt->dma_bytes / 4 || rt->boundary < rt->buffer_size ||
        (!p->variable_rate && rt->rate != 48000)) return -EINVAL;
    playback_lock(p);
    p->running = false;
    int rc = p->set_rate(rt->rate);
    p->prepared = !rc;
    if (!rc) {
        p->played = p->submitted = 0;
        __atomic_store_n(&p->position, 0, __ATOMIC_RELEASE);
    }
    playback_unlock(p);
    return rc;
}

/** @brief Submit only committed application frames, splitting at the ring boundary.
 * Keep less than one software revolution outstanding so a delayed poll cannot
 * confuse a full revolution with an unchanged cursor. Short writes are retried.
 */
static int playback_fill(struct pci_playback *p)
{
    struct snd_pcm_runtime *rt = p->stream->runtime;
    snd_pcm_uframes_t appl = __atomic_load_n(&rt->control->appl_ptr, __ATOMIC_ACQUIRE);
    if (appl >= rt->boundary) return -EPIPE;
    snd_pcm_uframes_t next = p->submitted % rt->boundary;
    snd_pcm_uframes_t ready = appl >= next ? appl - next : rt->boundary - next + appl;
    uint64_t queued = p->submitted - p->played;
    if (ready > rt->buffer_size || queued > rt->buffer_size - ready) return -EPIPE;
    unsigned int limit = rt->buffer_size - 1;
    if (limit > 8192) limit = 8192;
    if (queued >= limit) return 0;
    if (ready > limit - queued) ready = limit - queued;
    while (ready) {
        unsigned int offset = p->submitted % rt->buffer_size;
        unsigned int n = rt->buffer_size - offset;
        if (n > ready) n = ready;
        int accepted = p->enqueue(rt->dma_area + offset * 4, n);
        if (accepted < 0) return accepted;
        if ((unsigned int)accepted > n) return -EIO;
        p->submitted += accepted;
        if ((unsigned int)accepted < n) break;
        ready -= n;
    }
    return 0;
}

static int playback_trigger(struct snd_pcm_substream *ss, int cmd)
{
    struct pci_playback *p = snd_pcm_substream_chip(ss);
    playback_lock(p);
    int rc = 0;
    switch (cmd) {
    case SNDRV_PCM_TRIGGER_START:
    case SNDRV_PCM_TRIGGER_PAUSE_RELEASE:
        rc = p->prepared ? playback_fill(p) : -EBADFD;
        p->running = !rc;
        break;
    case SNDRV_PCM_TRIGGER_PAUSE_PUSH:
    case SNDRV_PCM_TRIGGER_STOP:
    case SNDRV_PCM_TRIGGER_SUSPEND:
        if (p->prepared) rc = p->stop();
        if (!rc) {
            p->running = false;
            p->submitted = p->played;
            p->prepared = cmd == SNDRV_PCM_TRIGGER_PAUSE_PUSH && p->prepared;
        }
        break;
    default:
        rc = -EINVAL;
    }
    playback_unlock(p);
    return rc;
}

static int playback_hw_free(struct snd_pcm_substream *ss)
{
    return playback_trigger(ss, SNDRV_PCM_TRIGGER_STOP);
}

static int playback_close(struct snd_pcm_substream *ss)
{
    struct pci_playback *p = snd_pcm_substream_chip(ss);
    int rc = playback_hw_free(ss);
    if (rc) return rc;
    playback_lock(p);
    p->stream = NULL;
    playback_unlock(p);
    return 0;
}

static snd_pcm_uframes_t playback_pointer(struct snd_pcm_substream *ss)
{
    struct pci_playback *p = snd_pcm_substream_chip(ss);
    return __atomic_load_n(&p->position, __ATOMIC_ACQUIRE);
}

static const struct snd_pcm_ops playback_ops = {
    .open = playback_open, .close = playback_close, .prepare = playback_prepare,
    .hw_free = playback_hw_free, .trigger = playback_trigger, .pointer = playback_pointer,
};

/** @brief Sample actual DMA consumption in task context, excluding idle silence. */
static uint32_t playback_service(void *opaque, uint32_t budget)
{
    struct pci_playback *p = opaque;
    if (!budget || !mutex_trylock(&p->lock)) return 0;
    struct snd_pcm_substream *ss = p->stream;
    if (!ss || !p->running) {
        playback_unlock(p);
        return 0;
    }
    struct snd_pcm_runtime *rt = ss->runtime;
    unsigned int pending = p->pending();
    uint64_t before = p->played;
    int rc = pending > p->submitted - before ? -EIO : 0;
    if (!rc) {
        p->played = p->submitted - pending;
        rc = playback_fill(p);
    }
    if (rc) p->running = false;
    __atomic_store_n(&p->position, rc ? SNDRV_PCM_POS_XRUN : p->played % rt->buffer_size,
                     __ATOMIC_RELEASE);
    bool period = before / rt->period_size != p->played / rt->period_size;
    bool tail = before != p->played && p->played == p->submitted;
    if (period || tail || rc) snd_pcm_period_elapsed(ss);
    playback_unlock(p);
    return 1;
}

static int playback_caps(void *opaque, uint32_t device, enum audio_direction dir,
                         struct audio_caps *caps)
{
    struct pci_playback *p = opaque;
    if (device || dir != AUDIO_PLAYBACK) return -ENODEV;
    *caps = (struct audio_caps){
        .formats = AUDIO_FORMAT_S16_LE, .channels_min = 2, .channels_max = 2,
        .rates = p->variable_rate ? (AUDIO_RATE_48000 << 1) - 1 : AUDIO_RATE_48000,
        .period_bytes_min = 64, .period_bytes_max = 32768, .buffer_bytes_max = 65536,
    };
    return 0;
}

static int playback_formats(void *opaque, uint32_t device, enum audio_direction dir,
                            struct audio_format_caps *caps)
{
    *caps = (struct audio_format_caps){
        .format_bits[1] = AUDIO_FORMAT_S16_LE, .subformats[1] = 1u << AUDIO_SUBFORMAT_STD,
        .format_step_bytes = 4, .period_count_min = 2, .period_count_max = 1024,
    };
    return playback_caps(opaque, device, dir, &caps->pcm);
}

static uint32_t playback_controls(void *opaque) { (void)opaque; return 0; }

static int playback_register(struct pci_playback *p, struct pci_dev *pdev,
                             const struct reliefos_driver_kernel_api *api,
                             struct audio_card_identity id)
{
    static const struct audio_card_ops provider = {
        .version = AUDIO_CARD_OPS_VERSION, .size = sizeof(provider),
        .pcm_caps = playback_caps, .pcm_format_caps = playback_formats,
        .control_count = playback_controls, .task_service = playback_service,
    };
    id.vendor = pdev->vendor;
    mutex_init(&p->lock);
    id.device = pdev->device;
    id.bus = pdev->bus->number;
    id.slot = PCI_SLOT(pdev->devfn);
    id.function = PCI_FUNC(pdev->devfn);
    int rc = snd_card_new(&pdev->dev, -1, id.id, THIS_MODULE, 0, &p->card);
    if (rc) return rc;
    struct snd_card *card = p->card;
    card->private_data = p;
    __builtin_memcpy(card->driver, id.id, sizeof(card->driver));
    __builtin_memcpy(card->shortname, id.name, sizeof(card->shortname) - 1);
    __builtin_memcpy(card->longname, id.name, sizeof(card->longname));
    struct snd_pcm *pcm;
    rc = snd_pcm_new(card, id.name, 0, 1, 0, &pcm);
    if (rc) return rc;
    pcm->private_data = p;
    pcm->nonatomic = true;
    snd_pcm_set_ops(pcm, SNDRV_PCM_STREAM_PLAYBACK, &playback_ops);
    rc = audio_card_bind_provider(card, api, &id, &provider);
    return rc ? rc : snd_card_register(card);
}

static int playback_disconnect(struct pci_playback *p)
{
    if (!p->card) return 0;
    int rc = audio_card_stop(p->card);
    if (rc) return rc;
    snd_card_free(p->card);
    p->card = NULL;
    return 0;
}
#endif
