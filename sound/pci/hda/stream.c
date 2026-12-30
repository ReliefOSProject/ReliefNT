#include <linux/irqflags.h>
#include <asm/processor.h>
#include <linux/errno.h>
#include <linux/dma-mapping.h>
#include <linux/gfp_types.h>
#include <linux/pci.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <sound/pcm.h>
#include "hda.h"

#define HDA_STREAM_BASE_REG 0x80u
#define HDA_STREAM_STRIDE_REG 0x20u
#define HDA_REG_INTCTL_REG 0x20u
#define HDA_REG_INTSTS_REG 0x24u
#define HDA_REG_WALLCLK 0x30u
#define HDA_WALLCLK_HZ UINT64_C(24000000)
#define HDA_SDCTL 0x00u
#define HDA_SDSTS 0x03u
#define HDA_SDLPIB 0x04u
#define HDA_SDCBL 0x08u
#define HDA_SDLVI 0x0cu
#define HDA_SDFMT 0x12u
#define HDA_SDBDPL 0x18u
#define HDA_SDBDPU 0x1cu
#define HDA_REG_DPLBASE 0x70u
#define HDA_REG_DPUBASE 0x74u
#define HDA_DPLBASE_ENABLE 1u
#define HDA_SDCTL_SRST (1u << 0)
#define HDA_SDCTL_RUN (1u << 1)
#define HDA_SDCTL_IOCE (1u << 2)
#define HDA_SDCTL_FEIE (1u << 3)
#define HDA_SDCTL_DEIE (1u << 4)
#define HDA_SDCTL_DIR (1u << 19)
#define HDA_SDCTL_TAG_SHIFT 20u
#define HDA_SDCTL_TAG_MASK (0x0fu << HDA_SDCTL_TAG_SHIFT)
#define HDA_SDSTS_BCIS (1u << 2)
#define HDA_SDSTS_FIFOE (1u << 3)
#define HDA_SDSTS_DESE (1u << 4)

/** @brief Compute one stream register offset from its slot index. */
static uint32_t hda_stream_offset(const struct hda_stream *s, uint32_t reg)
{
    return HDA_STREAM_BASE_REG + s->index * HDA_STREAM_STRIDE_REG + reg;
}

/** @brief Report whether a route group still has converter state to release.
 * @param group Route group retained by the stream lease.
 * @return True when any converter assignment or retry marker remains.
 *
 * @par Context
 * Task context while closing a stream; no codec verbs are issued.
 * @par Ownership and locks/IRQ
 * Borrows immutable route metadata under the caller's stream ownership; no lock
 * or interrupt state is changed.
 */
static bool hda_stream_group_needs_release(const struct hda_route_group *group)
{
    if (!group || !group->members) return false;
    for (uint32_t i = 0; i < group->member_count; ++i) {
        const struct hda_route *route = &group->members[i];
        if (route->stream_bound || route->stream_bind_dirty ||
            route->stream_tag || route->stream_format) return true;
    }
    return false;
}

/** @brief Serialize position readers against IRQ updates without sleeping.
 * @param s Live stream metadata.
 * @return Saved interrupt flags, to restore after the position update.
 * Task/IRQ context; the short private lock owns no callback or hardware wait.
 */
static uint64_t hda_stream_position_lock(struct hda_stream *s)
{
    uint64_t flags;
    spin_lock_irqsave(&s->position_lock, flags);
    return flags;
}

/** @brief Release the stream position lock and restore entry interrupt state.
 * @param s Locked stream.
 * @param flags Saved interrupt flags.
 * @return None. Task/IRQ context; no allocation, wait, or callback.
 */
static void hda_stream_position_unlock(struct hda_stream *s, uint64_t flags)
{
    spin_unlock_irqrestore(&s->position_lock, flags);
}

/** @brief Report a rejected hardware position after releasing its private lock.
 * @param s Borrowed prepared stream, unchanged by this diagnostic.
 * @param last Last DMA position captured under the position lock.
 * @param wall_prev Previous WALLCLK captured under the position lock.
 * @param reason Static rejection reason.
 * @param position Observed DMA byte offset.
 * @param before First WALLCLK observation. @param after Last observation.
 * @return None. Task/IRQ error path only; bounded stack formatting, no allocation.
 */
static void hda_stream_position_error(const struct hda_stream *s,const char *reason,
                                      uint32_t position,uint32_t before,uint32_t after,
                                      uint32_t last,uint32_t wall_prev)
{
    pr_warn(
        "[hda-pos] reason=%s sd=0x%08x last=0x%08x pos=0x%08x cbl=0x%08x "
        "wall_prev=0x%08x wall_before=0x%08x wall_after=0x%08x frames=0x%08x\n",
        reason, (unsigned)s->index, last, position, s->cbl,
        wall_prev, before, after, (unsigned int)s->buffer_size);
}

/** @brief Advance one hardware byte position into a monotonic frame count.
 * @param s Prepared stream whose position state is advanced.
 * @param frames Receives the resulting monotonic frame count.
 * @return 0 or -EPIPE for invalid geometry or a gap admitting multiple wraps.
 *
 * @par Context
 * Pointer polling or bounded stream IRQ service; no allocation or waiting.
 * @par Ownership and locks/IRQ
 * Caller owns the stream lease. A private IRQ-safe lock serializes pointer and
 * service observations, including the hardware position read bracketed by the
 * 24 MHz WALLCLK. No callback or hardware wait occurs under this lock.
 */
static int hda_stream_position_update(struct hda_stream *s, uint64_t *frames)
{
    if (!s || !frames || !s->controller || !s->frame_bytes ||
        !s->rate || !s->cbl) return -EPIPE;
    uint64_t flags = hda_stream_position_lock(s);
    struct hda_controller *c = s->controller;
    uint64_t tick = get_jiffies_64();
    uint32_t before = hda_mmio_read32(c, HDA_REG_WALLCLK);
    uint32_t position = s->position ? __atomic_load_n(s->position, __ATOMIC_ACQUIRE) :
                        hda_mmio_read32(c, hda_stream_offset(s, HDA_SDLPIB));
    uint32_t after = hda_mmio_read32(c, HDA_REG_WALLCLK);
    uint32_t last = s->last_position, wall_prev = s->position_wallclock;
    if (position > s->cbl || position % s->frame_bytes) {
        hda_stream_position_unlock(s, flags);
        hda_stream_position_error(s,"invalid",position,before,after,last,wall_prev);
        return -EPIPE;
    }
    if (s->state == HDA_STREAM_RUNNING && s->position_valid) {
        /* WALLCLK brackets link-clock samples. One cycle covers quantization;
         * a full ring is ambiguous even if LPIB is unchanged. System timer
         * delivery can bunch up independently of link/DMA progress, so coarse
         * ticks only reject gaps that can alias the entire 32-bit WALLCLK. */
        uint64_t elapsed = (uint32_t)(after - s->position_wallclock);
        uint64_t tick_gap = tick - s->position_tick;
        uint64_t wallclock_ticks = ((UINT64_C(1) << 32) * 100u +
                                   HDA_WALLCLK_HZ - 1u) / HDA_WALLCLK_HZ;
        bool coarse_gap = tick_gap > 1u && tick_gap - 1u >= wallclock_ticks;
        if (coarse_gap || (elapsed + 1u) * s->rate >=
                          (uint64_t)s->buffer_size * HDA_WALLCLK_HZ) {
            hda_stream_position_unlock(s, flags);
            hda_stream_position_error(s,"gap",position,before,after,last,wall_prev);
            return -EPIPE;
        }
    }
    s->position_tick = tick;
    s->position_wallclock = before;
    /* Hardware normally wraps directly to zero; CBL itself is an optional
     * boundary observation and must not count a second wrap at the next zero. */
    if (position == s->cbl) position = 0u;
    if (s->position_valid) {
        if (position == s->last_position) {
            *frames = s->frame_position;
            hda_stream_position_unlock(s, flags);
            return 0;
        }
        if (position < s->last_position) {
            s->position_epoch += s->cbl / s->frame_bytes;
        }
    } else {
        s->position_valid = 1u;
    }
    uint64_t completed = s->position_epoch +
                         position / s->frame_bytes;
    if (completed < s->frame_position) {
        hda_stream_position_unlock(s, flags);
        hda_stream_position_error(s,"backward",position,before,after,last,wall_prev);
        return -EPIPE;
    }
    s->last_position = position;
    s->frame_position = completed;
    *frames = completed;
    hda_stream_position_unlock(s, flags);
    return 0;
}

/** @brief Map converter precision to the HDA format width code. */
static uint32_t hda_stream_format_bits(uint32_t bits)
{
    switch (bits) {
    case 8: return 0u;
    case 16: return 1u;
    case 20: return 2u;
    case 24: return 3u;
    case 32: return 4u;
    default: return UINT32_MAX;
    }
}

/** @brief Encode one HDA stream format word using exact integer rate factors.
 * @param rate Integer sample rate.
 * @param bits Converter precision (8, 16, 20, 24, or 32).
 * @param channels Channel count from 1 through 16.
 * @param out Receives the encoded descriptor value.
 * @return 0, -EINVAL for bad arguments, or -ERANGE for an unsupported rate.
 * Pure conversion; safe in IRQ context with no ownership or waiting.
 */
int hda_format_encode(uint32_t rate, uint32_t bits, uint32_t channels,
                      uint16_t *out)
{
    if (!out || !channels || channels > 16u) return -EINVAL;
    uint32_t width = hda_stream_format_bits(bits);
    if (width == UINT32_MAX) return -EINVAL;
    if (rate != 44100u && rate != 48000u) {
        for (uint32_t base_index = 0u; base_index < 2u; ++base_index) {
            uint32_t base = base_index ? 44100u : 48000u;
            for (uint32_t mult = 1u; mult <= 8u; ++mult) {
                for (uint32_t div = 1u; div <= 8u; ++div) {
                    if (mult > 4u || div > 4u) continue;
                    if ((base * mult) / div != rate || (base * mult) % div) continue;
                    *out = (uint16_t)(((base == 44100u) ? 0x4000u : 0u) |
                                      ((mult - 1u) << 11) | ((div - 1u) << 8) |
                                      (width << 4) | (channels - 1u));
                    return 0;
                }
            }
        }
        return -ERANGE;
    }
    *out = (uint16_t)(((rate == 44100u) ? 0x4000u : 0u) |
                      (width << 4) | (channels - 1u));
    return 0;
}

/** @brief Release initialized descriptors and the shared position table after DMA stops. */
static void hda_free_stream_dma(struct hda_controller *c, struct hda_stream *table, uint32_t count)
{
    struct device *dev = &c->pdev->dev;
    for (uint32_t i = 0; i < count; ++i) {
        dma_free_coherent(dev, 4096, table[i].bdl, table[i].bdl_addr);
        table[i] = (struct hda_stream){0};
    }
    dma_free_coherent(dev, c->position_pages * 4096u, (void *)c->position_buffer, c->position_phys);
    c->position_phys = 0;
    c->position_pages = 0;
    c->position_buffer = NULL;
}

/** @brief Allocate persistent stream descriptor and position DMA runs.
 * @param c Initialized PCI controller with a negotiated coherent DMA mask.
 * @param table Caller-owned stream metadata array.
 * @param count Number of stream slots.
 * @return 0 or negative errno; partial allocation is synchronously reclaimed.
 * Task context only; no stream callbacks or controller waits are performed.
 */
int hda_stream_controller_init(struct hda_controller *c,
                               struct hda_stream *table, uint32_t count)
{
    if (!c || !c->pdev || !table || !count || count > HDA_STREAM_MAX || c->streams) return -EINVAL;
    struct device *dev = &c->pdev->dev;
    uint32_t pages = (count * 8u + 4095u) / 4096u;
    dma_addr_t position;
    c->position_buffer = dma_alloc_coherent(dev, pages * 4096u, &position, GFP_KERNEL);
    if (!c->position_buffer) return -ENOMEM;
    c->position_phys = position;
    c->position_pages = pages;
    for (uint32_t i = 0; i < count; ++i) {
        dma_addr_t bus;
        void *bdl = dma_alloc_coherent(dev, 4096u, &bus, GFP_KERNEL);
        if (!bdl) {
            hda_free_stream_dma(c, table, i);
            return -ENOMEM;
        }
        table[i] = (struct hda_stream){
            .controller = c, .index = i,
            .bdl_addr = bus,
            .bdl = bdl,
            .position = (volatile uint32_t *)(c->position_buffer + i * 8u),
        };
        spin_lock_init(&table[i].position_lock);
        table[i].state = HDA_STREAM_FREE;
    }
    c->streams = table;
    c->stream_count = count;
    c->owns_stream_dma = 1u;
    c->stream_tag_mask = 0u;
    c->stream_irq_mask = 0u;
    hda_mmio_write32(c, HDA_REG_DPLBASE,
                     (uint32_t)(position & ~UINT64_C(0x7f)) | HDA_DPLBASE_ENABLE);
    hda_mmio_write32(c, HDA_REG_DPUBASE, (uint32_t)(position >> 32));
    return 0;
}

/** @brief Release persistent stream DMA after all stream leases are stopped.
 * @param c Controller with a stream table.
 * @return 0, -EBUSY while a stream is live, -EIO while DMA cannot be stopped,
 * or -EINVAL for missing ownership.
 * Task context only; failed quiescence retains every DMA lease for retry.
 */
int hda_stream_controller_destroy(struct hda_controller *c)
{
    if (!c || !c->streams || !c->owns_stream_dma) return -EINVAL;
    for (uint32_t i = 0; i < c->stream_count; ++i)
        if (c->streams[i].state != HDA_STREAM_FREE) return -EBUSY;
    for (uint32_t i = 0; i < c->stream_count; ++i)
        if (hda_mmio_read32(c, hda_stream_offset(&c->streams[i], HDA_SDCTL)) &
            HDA_SDCTL_RUN) return -EIO;
    /* The controller may update the position buffer even with every stream
     * stopped. Disable and verify that DMA writer before freeing its page. */
    hda_mmio_write32(c, HDA_REG_DPLBASE, 0u);
    if (hda_mmio_read32(c, HDA_REG_DPLBASE) & HDA_DPLBASE_ENABLE) return -EIO;
    hda_mmio_write32(c, HDA_REG_DPUBASE, 0u);
    hda_free_stream_dma(c, c->streams, c->stream_count);
    c->streams = NULL;
    c->stream_count = 0u;
    c->owns_stream_dma = 0u;
    return 0;
}

int hda_pcm_open(struct hda_controller *c, unsigned int device, struct snd_pcm_substream *ss)
{
    if (!c || !ss || !c->streams || device >= c->stream_count) return -EINVAL;
    struct hda_stream *s = &c->streams[device];
    if (s->state != HDA_STREAM_FREE) return -EBUSY;
    uint8_t tag = 0u;
    for (uint8_t i = 1u; i < 16u; ++i)
        if (!(c->stream_tag_mask & (uint16_t)(1u << i))) { tag = i; break; }
    if (!tag) return -ENOSPC;
    int ret = hda_controller_stream_acquire(c);
    if (ret) return ret;
    s->controller = c;
    s->direction = ss->stream;
    s->tag = tag;
    c->stream_tag_mask |= (uint16_t)(1u << tag);
    s->substream = ss;
    ss->runtime->private_data = s;
    s->state = HDA_STREAM_OPEN;
    s->configured = 0u;
    s->xrun_reported = 0u;
    return 0;
}

/** @brief Stop/reset a stream and program direction, BDL, CBL, LVI and format.
 * @param s Prepared stream metadata with a validated BDL.
 * @param format Encoded HDA format word.
 * @return 0 or -EIO when reset/run readback fails; no allocation or wait.
 */
static int hda_stream_reset_program(struct hda_stream *s, uint16_t format)
{
    struct hda_controller *c = s->controller;
    uint32_t reg = hda_stream_offset(s, HDA_SDCTL);
    uint32_t control = hda_mmio_read32(c, reg);
    control &= ~HDA_SDCTL_RUN;
    hda_mmio_write32(c, reg, control);
    if (hda_mmio_read32(c, reg) & HDA_SDCTL_RUN) return -EIO;
    hda_mmio_write8(c, hda_stream_offset(s, HDA_SDSTS),
                    HDA_SDSTS_BCIS | HDA_SDSTS_FIFOE | HDA_SDSTS_DESE);
    hda_mmio_write32(c, reg, control | HDA_SDCTL_SRST);
    if (!(hda_mmio_read32(c, reg) & HDA_SDCTL_SRST)) return -EIO;
    hda_mmio_write32(c, reg, control & ~HDA_SDCTL_SRST);
    if (hda_mmio_read32(c, reg) & HDA_SDCTL_SRST) return -EIO;
    control &= ~(HDA_SDCTL_DIR | HDA_SDCTL_TAG_MASK);
    if (s->direction == SNDRV_PCM_STREAM_CAPTURE) control |= HDA_SDCTL_DIR;
    control |= ((uint32_t)s->tag << HDA_SDCTL_TAG_SHIFT);
    hda_mmio_write32(c, reg, control);
    hda_mmio_write32(c, hda_stream_offset(s, HDA_SDCBL), s->cbl);
    hda_mmio_write16(c, hda_stream_offset(s, HDA_SDLVI), (uint16_t)s->lvi);
    hda_mmio_write16(c, hda_stream_offset(s, HDA_SDFMT), format);
    hda_mmio_write32(c, hda_stream_offset(s, HDA_SDBDPL),
                     (uint32_t)s->bdl_addr);
    hda_mmio_write32(c, hda_stream_offset(s, HDA_SDBDPU),
                     (uint32_t)(s->bdl_addr >> 32));
    dma_wmb();
    return 0;
}

/** Program this stream using the physical ring negotiated by ALSA. */
int hda_pcm_prepare(struct hda_stream *s)
{
    if (!s || !s->controller || !s->substream ||
        (s->state != HDA_STREAM_OPEN && s->state != HDA_STREAM_STOPPED)) return -EINVAL;
    struct hda_controller *c = s->controller;
    struct snd_pcm_runtime *r = s->substream->runtime;
    if (!r->dma_area || (r->dma_addr & 127u) || !r->channels || r->channels > 16 ||
        !r->period_size || r->buffer_size < r->period_size ||
        r->buffer_size > UINT32_MAX) return -EINVAL;
    unsigned int sample_bytes = r->format == SNDRV_PCM_FORMAT_S16_LE ? 2 :
                                r->format == SNDRV_PCM_FORMAT_S32_LE ? 4 : 0;
    if (!sample_bytes || r->frame_bits != 8 * sample_bytes * r->channels) return -EINVAL;
    unsigned int frame_bytes = r->frame_bits / 8;
    unsigned int bits = sample_bytes * 8;
    if (r->format == SNDRV_PCM_FORMAT_S16_LE && r->subformat != SNDRV_PCM_SUBFORMAT_STD)
        return -EINVAL;
    switch (r->subformat) {
    case SNDRV_PCM_SUBFORMAT_STD:
    case SNDRV_PCM_SUBFORMAT_MSBITS_MAX:
        break;
    case SNDRV_PCM_SUBFORMAT_MSBITS_20:
        bits = 20;
        break;
    case SNDRV_PCM_SUBFORMAT_MSBITS_24:
        bits = 24;
        break;
    default:
        return -EINVAL;
    }
    if (r->rate != 44100 && r->rate != 48000) return -ERANGE;
    if (s->group) {
        if (!s->group->active || r->channels != s->group->total_channels)
            return -EBUSY;
        for (uint32_t i = 0; i < s->group->member_count; ++i) {
            if (s->group->members[i].stream_bound) return -EBUSY;
            if (!s->group->members[i].channel_count ||
                s->group->members[i].channel_start + s->group->members[i].channel_count > 16u)
                return -EINVAL;
        }
    }
    uint64_t period_bytes64 = (uint64_t)r->period_size * frame_bytes;
    uint64_t buffer_bytes64 = (uint64_t)r->buffer_size * frame_bytes;
    if (period_bytes64 < 128u || period_bytes64 > UINT32_MAX || (period_bytes64 & 127u) ||
        buffer_bytes64 > UINT32_MAX || buffer_bytes64 != period_bytes64 *
        (r->buffer_size / r->period_size) ||
        r->buffer_size % r->period_size) return -EINVAL;
    uint32_t periods = r->buffer_size / r->period_size;
    if (periods < 2u || periods > HDA_BDL_MAX || r->dma_bytes < buffer_bytes64) return -EINVAL;
    uint16_t format;
    int ret = hda_format_encode(r->rate, bits,
                                r->channels, &format);
    if (ret) return ret;
    bool reacquired = false;
    bool group_bound = false;
    if (s->state == HDA_STREAM_STOPPED) {
        ret = hda_controller_stream_acquire(c);
        if (ret) return ret;
        reacquired = true;
    }
    if (!s->bdl || !s->position) {
        ret = -EFAULT;
        goto prepare_fail;
    }
    if (s->group) {
        ret = hda_route_group_stream_bind(s->group, s->tag, format);
        if (ret) goto prepare_fail;
        group_bound = true;
    }
    s->period_bytes = (uint32_t)period_bytes64;
    s->period_count = periods;
    s->cbl = (uint32_t)buffer_bytes64;
    s->lvi = periods - 1u;
    s->bdl_entries = periods;
    for (uint32_t i = 0; i < periods; ++i) {
        uint64_t address = r->dma_addr + (uint64_t)i * s->period_bytes;
        uint64_t end = address + (uint64_t)s->period_bytes - 1u;
        if ((address & 127u) || end < address ||
            ((c->gcap & 1u) == 0u && end > UINT32_MAX)) {
            ret = -EINVAL;
            goto prepare_fail;
        }
    }
    for (uint32_t i = 0; i < periods; ++i) {
        uint64_t address = r->dma_addr + (uint64_t)i * s->period_bytes;
        s->bdl[i].address = address;
        s->bdl[i].length = s->period_bytes;
        s->bdl[i].flags = HDA_BDL_IOC;
    }
    *s->position = 0u;
    s->frame_bytes = frame_bytes;
    s->buffer_size = r->buffer_size;
    s->period_size = r->period_size;
    s->rate = r->rate;
    s->last_position = 0u;
    s->last_period = 0u;
    s->position_epoch = 0u;
    s->frame_position = 0u;
    s->reported_frames = 0u;
    s->position_valid = 1u;
    s->hw_position = 0u;
    s->generation++;
    s->xrun_reported = 0u;
    ret = hda_stream_reset_program(s, format);
    if (ret) goto prepare_fail;
    if (s->group) {
        for (uint32_t i = 0; i < s->group->member_count; ++i) {
            if (s->group->members[i].stream_bound) {
                ret = -EBUSY;
                goto prepare_fail;
            }
            s->group->members[i].stream_tag = s->tag;
            s->group->members[i].stream_format = format;
            s->group->members[i].stream_bound = 1u;
        }
    }
    s->configured = 1u;
    s->state = HDA_STREAM_PREPARED;
    return 0;

prepare_fail:
    if (group_bound && hda_route_group_stream_bind(s->group, 0u, 0u) && !ret)
        ret = -EIO;
    if (reacquired) (void)hda_controller_stream_release(c);
    return ret;
}

/** @brief Trigger a stream while enforcing RUN/readback and stop retention.
 * @param opaque Controller context.
 * @param stream Borrowed stream lease.
 * @param trigger START, STOP, PAUSE, or UNPAUSE.
 * @return 0 or negative errno. Allocation-free and no codec waits.
 */
int hda_pcm_trigger(struct hda_stream *s, int trigger)
{
    if (!s || !s->controller || s->state == HDA_STREAM_FREE) return -EINVAL;
    struct hda_controller *c = s->controller;
    uint32_t reg = hda_stream_offset(s, HDA_SDCTL);
    uint32_t control = hda_mmio_read32(c, reg);
    if (trigger == SNDRV_PCM_TRIGGER_START || trigger == SNDRV_PCM_TRIGGER_PAUSE_RELEASE) {
        if (!s->configured || (s->state != HDA_STREAM_PREPARED && s->state != HDA_STREAM_PAUSED))
            return -EINVAL;
        control |= HDA_SDCTL_RUN | HDA_SDCTL_IOCE | HDA_SDCTL_FEIE | HDA_SDCTL_DEIE;
        s->position_wallclock = hda_mmio_read32(c, HDA_REG_WALLCLK);
        hda_mmio_write32(c, reg, control);
        if (!(hda_mmio_read32(c, reg) & HDA_SDCTL_RUN)) return -EIO;
        uint32_t intctl = hda_mmio_read32(c, HDA_REG_INTCTL_REG);
        hda_mmio_write32(c, HDA_REG_INTCTL_REG, intctl | (1u << s->index));
        s->position_tick = get_jiffies_64();
        s->state = HDA_STREAM_RUNNING;
        return 0;
    }
    if (trigger == SNDRV_PCM_TRIGGER_PAUSE_PUSH) {
        if (s->state != HDA_STREAM_RUNNING) return -EINVAL;
        hda_mmio_write32(c, reg, control & ~HDA_SDCTL_RUN);
        if (hda_mmio_read32(c, reg) & HDA_SDCTL_RUN) return -EIO;
        s->state = HDA_STREAM_PAUSED;
        return 0;
    }
    if (trigger != SNDRV_PCM_TRIGGER_STOP) return -EINVAL;
    hda_mmio_write32(c, reg, control & ~HDA_SDCTL_RUN);
    if (hda_mmio_read32(c, reg) & HDA_SDCTL_RUN) return -EIO;
    hda_mmio_write32(c, HDA_REG_INTCTL_REG,
                     hda_mmio_read32(c, HDA_REG_INTCTL_REG) & ~(1u << s->index));
    if (s->state != HDA_STREAM_FREE && s->state != HDA_STREAM_STOPPED) {
        s->state = HDA_STREAM_STOPPED;
        (void)hda_controller_stream_release(c);
    }
    return 0;
}

/** @brief Read a monotonic frame count and detect unprovable wraps.
 * @param opaque Controller context.
 * @param stream Borrowed stream lease.
 * @param frames Receives completed frames.
 * @return 0 or -EPIPE for XRUN/unprovable position. IRQ-safe, no wait.
 */
int hda_pcm_pointer(struct hda_stream *s, uint64_t *frames)
{
    if (!s || !frames || !s->configured || !s->frame_bytes) return -EINVAL;
    if (s->state == HDA_STREAM_XRUN) return -EPIPE;
    return hda_stream_position_update(s, frames);
}

/** @brief Close a stopped lease while retaining persistent descriptor DMA.
 * @param opaque Controller context.
 * @param stream Borrowed lease consumed by close.
 * @return None; no wait, allocation, or codec operation.
 */
int hda_pcm_close(struct hda_stream *s)
{
    if (!s || !s->controller) return -EINVAL;
    struct hda_controller *c = s->controller;
    if (s->state == HDA_STREAM_RUNNING || s->state == HDA_STREAM_PAUSED) return -EBUSY;
    if (s->state != HDA_STREAM_STOPPED && s->state != HDA_STREAM_FREE) {
        int ret = hda_pcm_trigger(s, SNDRV_PCM_TRIGGER_STOP);
        if (ret) return ret;
    }
    if (s->group && (s->configured || hda_stream_group_needs_release(s->group)) &&
        hda_route_group_stream_bind(s->group, 0u, 0u)) return -EIO;
    if (s->tag) c->stream_tag_mask &= (uint16_t)~(1u << s->tag);
    s->tag = 0u;
    if (s->group && s->group->members) {
        for (uint32_t i = 0; i < s->group->member_count; ++i) {
            s->group->members[i].stream_bound = 0u;
            s->group->members[i].stream_tag = 0u;
            s->group->members[i].stream_format = 0u;
        }
    }
    s->group = NULL;
    s->substream = NULL;
    s->configured = 0u;
    s->state = HDA_STREAM_FREE;
    return 0;
}

static void notify_period(struct hda_stream *s)
{
    if (s->substream) snd_pcm_period_elapsed(s->substream);
}

/** @brief Publish bounded stream IRQ completions and W1C only observed status.
 * @param c Initialized controller while its short state lock is held.
 * @param budget Remaining global completion budget.
 * @return Number of period/error notifications consumed, no greater than budget.
 * IRQ-safe, allocation-free, and never waits for codec or core locks.
 * Position and descriptor/FIFO errors clear RUN before XRUN notification;
 * failed STOP retains the running lease and backing for a later retry.
 */
uint32_t hda_stream_service_locked(struct hda_controller *c, uint32_t budget)
{
    if (!c || !c->streams || !budget) return 0u;
    uint32_t status = hda_mmio_read32(c, HDA_REG_INTSTS_REG);
    uint32_t consumed = 0u;
    for (uint32_t i = 0; i < c->stream_count && consumed < budget; ++i) {
        struct hda_stream *s = &c->streams[i];
        if (!(status & (1u << i)) || s->state != HDA_STREAM_RUNNING) continue;
        uint32_t sd_status = hda_mmio_read8(c, hda_stream_offset(s, HDA_SDSTS));
        uint32_t observed = sd_status & (HDA_SDSTS_BCIS | HDA_SDSTS_FIFOE | HDA_SDSTS_DESE);
        if (observed) hda_mmio_write8(c, hda_stream_offset(s, HDA_SDSTS), (uint8_t)observed);
        if (observed & (HDA_SDSTS_FIFOE | HDA_SDSTS_DESE)) {
            uint32_t control = hda_mmio_read32(c, hda_stream_offset(s, HDA_SDCTL));
            hda_mmio_write32(c, hda_stream_offset(s, HDA_SDCTL), control & ~HDA_SDCTL_RUN);
            if (hda_mmio_read32(c, hda_stream_offset(s, HDA_SDCTL)) & HDA_SDCTL_RUN)
                continue;
            s->state = HDA_STREAM_XRUN;
            if (!s->xrun_reported) {
                s->xrun_reported = 1u;
                notify_period(s);
            }
            ++consumed;
            continue;
        }
        if (!(observed & HDA_SDSTS_BCIS)) continue;
        uint64_t completed = 0u;
        if (hda_stream_position_update(s, &completed)) {
            uint32_t control = hda_mmio_read32(c, hda_stream_offset(s, HDA_SDCTL));
            hda_mmio_write32(c, hda_stream_offset(s, HDA_SDCTL), control & ~HDA_SDCTL_RUN);
            if (hda_mmio_read32(c, hda_stream_offset(s, HDA_SDCTL)) & HDA_SDCTL_RUN)
                continue;
            s->state = HDA_STREAM_XRUN;
            if (!s->xrun_reported) {
                s->xrun_reported = 1u;
                notify_period(s);
            }
            ++consumed;
            continue;
        }
        /* A pointer query may already have observed this IRQ's position.
         * A repeated status does not invent progress or force an XRUN. */
        if (completed == s->reported_frames) continue;
        s->reported_frames = completed;
        s->last_period = (uint32_t)(completed / s->period_size) % s->period_count;
        notify_period(s);
        ++consumed;
    }
    return consumed;
}

/** @brief Bind an accepted H3 group without changing route snapshots.
 * @param stream Open stream lease.
 * @param group H3 group retained by the caller through stream close.
 * @return 0 or a validation/state errno. Task context only.
 */
int hda_stream_bind_group(struct hda_stream *stream,
                          struct hda_route_group *group)
{
    if (!stream || !group || stream->state != HDA_STREAM_OPEN ||
        !group->members || !group->member_count || !group->total_channels ||
        group->total_channels > 16u || !group->active) return -EINVAL;
    for (uint32_t i = 0; i < group->member_count; ++i) {
        const struct hda_route *route = &group->members[i];
        if (!route->channel_count || route->channel_start + route->channel_count > 16u)
            return -ERANGE;
    }
    stream->group = group;
    return 0;
}
