/* SPDX-License-Identifier: Apache-2.0 */
#include <asm/processor.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/delay.h>
#include <linux/printk.h>
#include <linux/pci.h>
#include "pci_playback.h"

#define AC97_VENDOR_INTEL 0x8086U
#define AC97_DEVICE_ICH 0x2415U

static const struct pci_device_id ac97_ids[] = {
    {PCI_DEVICE(AC97_VENDOR_INTEL, AC97_DEVICE_ICH)},
    { }
};
MODULE_DEVICE_TABLE(pci, ac97_ids);

#define AC97_NAM_MASTER_VOLUME 0x02U
#define AC97_NAM_RESET 0x00U
#define AC97_NAM_HEADPHONE_VOLUME 0x04U
#define AC97_NAM_CD_VOLUME 0x12U
#define AC97_NAM_PCM_OUT_VOLUME 0x18U
#define AC97_NAM_POWERDOWN 0x26U
#define AC97_NAM_EXT_AUDIO_ID 0x28U
#define AC97_NAM_EXT_AUDIO_CTRL 0x2aU
#define AC97_NAM_PCM_FRONT_DAC_RATE 0x2cU
#define AC97_EXT_AUDIO_VRA 0x0001U
#define AC97_POWER_READY_MASK 0x000fU

#define AC97_PO_BDBAR 0x10U
#define AC97_PO_CIV 0x14U
#define AC97_PO_LVI 0x15U
#define AC97_PO_SR 0x16U
#define AC97_PO_PICB 0x18U
#define AC97_PO_CR 0x1bU

#define AC97_PO_SR_DCH 0x0001U
#define AC97_PO_SR_LVBCI 0x0004U
#define AC97_PO_SR_BCIS 0x0008U
#define AC97_PO_SR_FIFOE 0x0010U
#define AC97_PO_SR_CLEAR 0x001cU
#define AC97_PO_CR_RUN 0x01U
#define AC97_PO_CR_RESET 0x02U
#define AC97_BDL_IOC 0x8000U

#define AC97_BDL_COUNT 32U
#define AC97_BUFFER_BYTES 2048U
#define AC97_RING_BYTES (AC97_BDL_COUNT * AC97_BUFFER_BYTES)
#define AC97_DMA_PAGES (AC97_RING_BYTES / 4096U)
#define AC97_LEAD_DESCRIPTORS 4U
#define AC97_START_WAIT_SPINS 100000U
#define AC97_RESET_WAIT_SPINS 1000U
#define AC97_CODEC_READY_POLLS 25U
/* A failed codec must return promptly; the caller can retry playback. */

struct ac97_buffer_desc {
    uint32_t address;
    uint16_t samples;
    uint16_t control;
} __attribute__((packed));

struct ac97_state {
    struct pci_playback playback;
    uint32_t present;
    uint32_t active;
    struct pci_dev *pdev;
    bool enabled, regions_requested;
    uint16_t mixer_port;
    uint16_t bus_master_port;
    dma_addr_t bdl_dma;
    dma_addr_t buffers_dma;
    struct ac97_buffer_desc *bdl;
    uint8_t *buffers;
    uint32_t sample_rate;
    uint16_t channels;
    uint16_t bits_per_sample;
    uint32_t queued_bytes;
    uint32_t queued_pcm_bytes;
    uint32_t underruns;
    uint32_t overruns;
    uint32_t write_index;
    uint32_t queued_descriptors;
    uint32_t hw_civ;
    uint32_t hw_picb;
    uint32_t last_hw_civ;
    uint32_t last_hw_picb;
    uint32_t running;
    uint32_t stream_started;
    uint32_t underrun_reported;
    uint32_t overrun_reported;
    uint32_t diagnostic_reported;
    uint32_t nonzero_reported;
    uint32_t nonzero_consumed_reported;
    uint32_t nonzero_descriptor;
    uint16_t slot_bytes[AC97_BDL_COUNT];
    uint8_t slot_pcm[AC97_BDL_COUNT];
    struct mutex io_lock;
    uint8_t variable_rate;
};


static void ac97_free_dma(struct ac97_state *chip);

/* AC'97 NAM and bus-master status/PICB registers are word-wide.  Several
 * emulators (including QEMU and VirtualBox) intentionally ignore byte
 * accesses to these registers, so composing a word from two inb/outb calls
 * returns bogus PICB/status values and leaves the codec muted. */
static uint16_t ac97_read16(uint16_t port)
{
    return inw(port);
}

static void ac97_write16(uint16_t port, uint16_t value)
{
    outw(value, port);
}


static void ac97_pause(void)
{
    cpu_relax();
}

static uint8_t ac97_bm_read8(struct ac97_state *chip, uint16_t offset)
{
    return inb((uint16_t)(chip->bus_master_port + offset));
}

static void ac97_bm_write8(struct ac97_state *chip, uint16_t offset, uint8_t value)
{
    outb(value, chip->bus_master_port + offset);
}

static uint16_t ac97_bm_read16(struct ac97_state *chip, uint16_t offset)
{
    return inw((uint16_t)(chip->bus_master_port + offset));
}

static void ac97_bm_write16(struct ac97_state *chip, uint16_t offset, uint16_t value)
{
    ac97_write16((uint16_t)(chip->bus_master_port + offset), value);
}

/** @brief Reset both DMA occupancy and application-only drain accounting.
 * @return None. Task context with controller stopped and driver lock held.
 */
static void ac97_reset_stream_state(struct ac97_state *chip)
{
    chip->queued_bytes = 0;
    chip->queued_pcm_bytes = 0;
    chip->write_index = 0;
    chip->queued_descriptors = 0;
    chip->hw_civ = 0;
    chip->hw_picb = 0;
    chip->last_hw_civ = 0;
    chip->last_hw_picb = 0;
    chip->running = 0;
    chip->stream_started = 0;
    chip->underrun_reported = 0;
    chip->overrun_reported = 0;
    chip->diagnostic_reported = 0;
    chip->nonzero_reported = 0;
    chip->nonzero_consumed_reported = 0;
    chip->nonzero_descriptor = 0;
    memset(chip->slot_bytes, 0, sizeof(chip->slot_bytes));
    memset(chip->slot_pcm, 0, sizeof(chip->slot_pcm));
}

static void ac97_refill_silence_locked(struct ac97_state *chip);

/** @brief Stop and reset playback without forgetting an unacknowledged DMA lease.
 * @return Zero or -ETIMEDOUT; failed reset preserves all software ring state.
 * Task context under the driver lock; bounded port polling, no allocation.
 */
static int ac97_stop_locked(struct ac97_state *chip)
{
    uint32_t attempt;
    if (!chip->bus_master_port) {
        return 0;
    }
    ac97_bm_write8(chip, AC97_PO_CR, 0);
    ac97_bm_write8(chip, AC97_PO_CR, AC97_PO_CR_RESET);
    for (attempt = 0; attempt < AC97_RESET_WAIT_SPINS; ++attempt) {
        if (!(ac97_bm_read8(chip, AC97_PO_CR) & AC97_PO_CR_RESET)) {
            break;
        }
        ac97_pause();
    }
    if (attempt == AC97_RESET_WAIT_SPINS) return -110;
    ac97_bm_write8(chip, AC97_PO_CR, 0);
    ac97_bm_write16(chip, AC97_PO_SR, AC97_PO_SR_CLEAR);
    ac97_reset_stream_state(chip);
    return 0;
}

/** @brief Serialize a bounded controller STOP/reset transaction.
 * @return Zero or -ETIMEDOUT with the driver state retained for a later retry.
 * Task context; acquires only the private driver lock.
 */
static int ac97_stop(struct pci_playback *playback)
{
    struct ac97_state *chip = container_of(playback, struct ac97_state, playback);
    mutex_lock(&chip->io_lock);
    int error = ac97_stop_locked(chip);
    mutex_unlock(&chip->io_lock);
    return error;
}

/** @brief Allocate persistent descriptors and PCM pages inside the 32-bit DMA mask.
 * @return Zero or -ENOMEM; partial runs are returned to the same DMA allocator.
 * Task initialization only, before publishing or starting the controller.
 */
static int ac97_alloc_dma(struct ac97_state *chip)
{
    struct device *dev = &chip->pdev->dev;
    chip->bdl = dma_alloc_coherent(dev, 4096, &chip->bdl_dma, GFP_KERNEL);
    if (!chip->bdl) return -ENOMEM;
    chip->buffers = dma_alloc_coherent(dev, AC97_RING_BYTES, &chip->buffers_dma, GFP_KERNEL);
    if (!chip->buffers) {
        ac97_free_dma(chip);
        return -ENOMEM;
    }
    ac97_reset_stream_state(chip);
    return 0;
}

/** @brief Return owned DMA runs after hardware is quiescent or before publication.
 * Task context; caller proves that no DMA engine can retain either run.
 */
static void ac97_free_dma(struct ac97_state *chip)
{
    if (chip->buffers)
        dma_free_coherent(&chip->pdev->dev, AC97_RING_BYTES, chip->buffers, chip->buffers_dma);
    if (chip->bdl)
        dma_free_coherent(&chip->pdev->dev, 4096, chip->bdl, chip->bdl_dma);
    chip->bdl_dma = 0;
    chip->buffers_dma = 0;
    chip->bdl = 0;
    chip->buffers = 0;
}

static int ac97_is_ready(struct ac97_state *chip)
{
    return chip->active != 0;
}

static int ac97_configure_mixer_locked(struct ac97_state *chip)
{
    static const uint8_t mixer_registers[] = {
        AC97_NAM_MASTER_VOLUME,
        AC97_NAM_HEADPHONE_VOLUME,
        AC97_NAM_PCM_OUT_VOLUME,
        AC97_NAM_CD_VOLUME,
    };
    uint32_t index;
    uint8_t warned = 0;
    for (index = 0; index < sizeof(mixer_registers); ++index) {
        uint16_t port = (uint16_t)(chip->mixer_port + mixer_registers[index]);
        ac97_write16(port, 0U);
        if (ac97_read16(port) & 0x8000U) {
            /* Some emulators expose the mute bit for optional mixer paths
             * (notably headphone/CD) as read-only.  The write is still the
             * correct unmute request; do not reject an otherwise usable PCM
             * codec merely because that optional readback is conservative. */
            if (!warned) {
                pr_warn("[driver] ac97 codec mixer readback muted\n");
                warned = 1;
            }
        }
    }
    return 0;
}

/*
 * AC'97 codecs power up asynchronously after a mixer reset.  VirtualBox is
 * deliberately conservative about the power-ready bits, while QEMU may
 * expose them immediately.  Use the same reset/wake sequence for both and
 * keep the wait bounded; a missing optional status bit must not disable an
 * otherwise usable PCM path.
 */
static void ac97_codec_initialize(struct ac97_state *chip)
{
    uint16_t power = 0;
    uint32_t attempt;

    ac97_write16((uint16_t)(chip->mixer_port + AC97_NAM_RESET), 0U);
    msleep(2U);
    ac97_write16((uint16_t)(chip->mixer_port + AC97_NAM_POWERDOWN), 0U);
    for (attempt = 0; attempt < AC97_CODEC_READY_POLLS; ++attempt) {
        power = ac97_read16((uint16_t)(chip->mixer_port + AC97_NAM_POWERDOWN));
        if ((power & AC97_POWER_READY_MASK) == AC97_POWER_READY_MASK) {
            break;
        }
        msleep(1U);
    }
    if ((power & AC97_POWER_READY_MASK) != AC97_POWER_READY_MASK) {
        pr_warn("[driver] ac97 codec power-ready bits unavailable; continuing\n");
    }
}

/** @brief Reconfigure a stopped controller for the caller's validated PCM format.
 * @param format Borrowed stereo S16_LE format.
 * @return Zero or negative errno; failed STOP leaves DMA and ring ownership intact.
 * Task context under the private driver lock, without releasing persistent DMA.
 */
static int ac97_configure(struct pci_playback *playback, unsigned int rate)
{
    struct ac97_state *chip = container_of(playback, struct ac97_state, playback);
    uint16_t ext_id;
    uint16_t ext_ctrl;
    if (!ac97_is_ready(chip) || rate < 8000U ||
        rate > 48000U) {
        return -22;
    }
    mutex_lock(&chip->io_lock);
    /* A format change is the one normal operation allowed to stop the
     * controller.  It leaves the persistent BDL in a known empty state. */
    int stop_error = ac97_stop_locked(chip);
    if (stop_error) { mutex_unlock(&chip->io_lock); return stop_error; }
    if (rate != 48000U) {
        ext_id = ac97_read16((uint16_t)(chip->mixer_port + AC97_NAM_EXT_AUDIO_ID));
        if (!(ext_id & AC97_EXT_AUDIO_VRA)) {
            mutex_unlock(&chip->io_lock);
            return -95;
        }
        ext_ctrl = ac97_read16((uint16_t)(chip->mixer_port + AC97_NAM_EXT_AUDIO_CTRL));
        ac97_write16((uint16_t)(chip->mixer_port + AC97_NAM_EXT_AUDIO_CTRL),
                     (uint16_t)(ext_ctrl | AC97_EXT_AUDIO_VRA));
        ac97_write16((uint16_t)(chip->mixer_port + AC97_NAM_PCM_FRONT_DAC_RATE),
                     (uint16_t)rate);
        chip->variable_rate = 1;
    } else {
        ext_ctrl = ac97_read16((uint16_t)(chip->mixer_port + AC97_NAM_EXT_AUDIO_CTRL));
        ac97_write16((uint16_t)(chip->mixer_port + AC97_NAM_EXT_AUDIO_CTRL),
                     (uint16_t)(ext_ctrl & (uint16_t)~AC97_EXT_AUDIO_VRA));
        ac97_write16((uint16_t)(chip->mixer_port + AC97_NAM_PCM_FRONT_DAC_RATE),
                     48000U);
        chip->variable_rate = 0;
    }
    if (ac97_configure_mixer_locked(chip) < 0) {
        mutex_unlock(&chip->io_lock);
        return -5;
    }
    ext_ctrl = ac97_read16((uint16_t)(chip->mixer_port + AC97_NAM_EXT_AUDIO_CTRL));
    (void)ext_ctrl;
    chip->sample_rate = rate;
    chip->channels = 2;
    chip->bits_per_sample = 16;
    mutex_unlock(&chip->io_lock);
    return 0;
}

static uint32_t ac97_civ_distance(uint32_t from, uint32_t to)
{
    return to >= from ? to - from : AC97_BDL_COUNT - from + to;
}

static void ac97_log_position(struct ac97_state *chip, uint16_t status)
{
    if (chip->diagnostic_reported) {
        return;
    }
    pr_debug("[driver] ac97 DMA ring active\n");
    (void)status;
    chip->diagnostic_reported = 1U;
}

static void ac97_program_lvi_locked(struct ac97_state *chip)
{
    uint32_t last;
    if (!chip->queued_descriptors) {
        return;
    }
    last = (chip->write_index + AC97_BDL_COUNT - 1U) % AC97_BDL_COUNT;
    ac97_bm_write8(chip, AC97_PO_LVI, (uint8_t)last);
}

/** @brief Publish one descriptor, distinguishing application data from idle silence.
 * @param data Borrowed application bytes, or NULL for driver-generated silence.
 * @param length Frame-aligned byte count. @return Zero or -EINVAL.
 * Task context with driver lock held; DMA owns the copied bytes after publish.
 */
static int ac97_queue_descriptor_locked(struct ac97_state *chip, const uint8_t *data, uint32_t length)
{
    uint32_t index;
    uint8_t *buffer;
    uint32_t nonzero = 0;
    if (!chip->bdl || !chip->buffers || !length || length > AC97_BUFFER_BYTES ||
        (length & 3U) || chip->queued_descriptors >= AC97_BDL_COUNT) {
        return -22;
    }
    index = chip->write_index;
    buffer = chip->buffers + index * AC97_BUFFER_BYTES;
    if (data) {
        memcpy(buffer, data, length);
        for (uint32_t offset = 0; offset < length; ++offset) {
            nonzero |= data[offset];
        }
    } else {
        memset(buffer, 0, length);
    }
    if (length < AC97_BUFFER_BYTES) {
        memset(buffer + length, 0, AC97_BUFFER_BYTES - length);
    }
    chip->bdl[index] = (struct ac97_buffer_desc){
        .address = (uint32_t)(chip->buffers_dma + index * AC97_BUFFER_BYTES),
        .samples = (uint16_t)(length / 2U),
        .control = AC97_BDL_IOC,
    };
    dma_mb();
    chip->slot_bytes[index] = (uint16_t)length;
    chip->slot_pcm[index] = data != NULL;
    if (nonzero && !chip->nonzero_reported) {
        chip->nonzero_reported = 1U;
        chip->nonzero_descriptor = index;
        pr_debug("[driver] ac97 first nonzero PCM descriptor queued\n");
    }
    chip->write_index = (index + 1U) % AC97_BDL_COUNT;
    ++chip->queued_descriptors;
    chip->queued_bytes += length;
    if(data)chip->queued_pcm_bytes+=length;
    dma_mb();
    ac97_program_lvi_locked(chip);
    return 0;
}

/** @brief Consume hardware progress in DMA and application queue accounting.
 * @return None. Task context with driver lock held; idle silence stays in DMA
 * occupancy but cannot keep a user's drain permanently pending.
 */
static void ac97_refresh_locked(struct ac97_state *chip)
{
    uint16_t status;
    uint32_t civ;
    uint32_t picb;
    uint32_t completed;
    uint32_t consumed = 0;
    uint32_t pcm_consumed = 0;
    uint32_t index;
    uint32_t terminal;

    if (!chip->stream_started) {
        return;
    }
    status = ac97_bm_read16(chip, AC97_PO_SR);
    civ = ac97_bm_read8(chip, AC97_PO_CIV) % AC97_BDL_COUNT;
    picb = ac97_bm_read16(chip, AC97_PO_PICB);
    chip->hw_civ = civ;
    chip->hw_picb = picb;
    if (status & AC97_PO_SR_CLEAR) {
        ac97_bm_write16(chip, AC97_PO_SR, (uint16_t)(status & AC97_PO_SR_CLEAR));
    }
    if (!chip->running) {
        chip->running = (status & AC97_PO_SR_DCH) == 0U;
        chip->last_hw_civ = civ;
        chip->last_hw_picb = picb;
        if (!chip->running) {
            ac97_refill_silence_locked(chip);
        }
        return;
    }
    completed = ac97_civ_distance(chip->last_hw_civ, civ);
    /* AC'97 leaves CIV pointing at the last descriptor when it reaches LVI.
     * PICB=0 plus DCH therefore represents one additional completed
     * descriptor even though CIV did not advance. */
    terminal = (status & AC97_PO_SR_DCH) && picb == 0U &&
               chip->queued_descriptors > completed;
    if (terminal) {
        ++completed;
    }
    if (completed > chip->queued_descriptors) {
        ++chip->underruns;
        if (!chip->underrun_reported) {
            pr_warn("[driver] ac97 DMA underrun; refilling silence\n");
            chip->underrun_reported = 1U;
        }
        /* The hardware may still be running on the descriptor at CIV.  Drop
         * only software ownership and continue from the descriptor after it;
         * resetting the controller here would turn a transient underrun into
         * an audible click on every producer call. */
        chip->queued_bytes = 0;
        chip->queued_pcm_bytes = 0;
        chip->queued_descriptors = 0;
        chip->write_index = (civ + 1U) % AC97_BDL_COUNT;
        memset(chip->slot_bytes, 0, sizeof(chip->slot_bytes));
        memset(chip->slot_pcm, 0, sizeof(chip->slot_pcm));
        chip->stream_started = 1U;
        chip->running = (status & AC97_PO_SR_DCH) == 0U;
        chip->last_hw_civ = civ;
        chip->last_hw_picb = picb;
        ac97_refill_silence_locked(chip);
        return;
    }
    if (completed) {
        index = chip->last_hw_civ;
        consumed = chip->last_hw_picb * 2U;
        if (consumed > chip->slot_bytes[index]) {
            consumed = chip->slot_bytes[index];
        }
        if(chip->slot_pcm[index])pcm_consumed=consumed;
        for (uint32_t count = 0; count < completed; ++count) {
            index = (chip->last_hw_civ + count) % AC97_BDL_COUNT;
            if (count) {
                consumed += chip->slot_bytes[index];
                if(chip->slot_pcm[index])pcm_consumed+=chip->slot_bytes[index];
            }
            chip->slot_bytes[index] = 0;
            chip->slot_pcm[index] = 0;
            if (index == chip->nonzero_descriptor &&
                chip->nonzero_reported && !chip->nonzero_consumed_reported) {
                pr_debug("[driver] ac97 first nonzero DMA descriptor consumed\n");
                chip->nonzero_consumed_reported = 1U;
            }
            if (chip->queued_descriptors) {
                --chip->queued_descriptors;
            }
        }
        /* CIV may already have advanced into a partly played descriptor.
         * Retire that prefix now: the next query only sees PICB deltas. A
         * terminal CIV still names the descriptor retired above. */
        if (!terminal && chip->queued_descriptors &&
            picb * 2U < chip->slot_bytes[civ]) {
            uint32_t prefix = chip->slot_bytes[civ] - picb * 2U;
            consumed += prefix;
            if (chip->slot_pcm[civ]) pcm_consumed += prefix;
        }
    } else if (picb < chip->last_hw_picb) {
        consumed = (chip->last_hw_picb - picb) * 2U;
        if (consumed > chip->queued_bytes) {
            consumed = chip->queued_bytes;
        }
        if(chip->slot_pcm[chip->last_hw_civ])pcm_consumed=consumed;
    }
    if (consumed >= chip->queued_bytes) {
        chip->queued_bytes = 0;
    } else {
        chip->queued_bytes -= consumed;
    }
    chip->queued_pcm_bytes=pcm_consumed>=chip->queued_pcm_bytes?0:
        chip->queued_pcm_bytes-pcm_consumed;
    chip->last_hw_civ = civ;
    chip->last_hw_picb = picb;
    if (status & AC97_PO_SR_DCH) {
        chip->running = 0;
        /* Keep the controller fed even when the producer missed an entire
         * queue window.  The next write is appended after this silent lead,
         * so it is never discarded and DMA is not repeatedly reset. */
        ac97_refill_silence_locked(chip);
    }
}

/** @brief Start an idle engine or adopt the automatic LVI restart.
 * @return Zero when DMA runs, or -EIO if the controller stays halted.
 * Task context with driver lock held. Updating LVI resumes a halted RUN
 * engine; rewriting RUN would fetch PIV again and skip that descriptor.
 */
static int ac97_start_locked(struct ac97_state *chip)
{
    uint16_t status;
    uint32_t attempt;
    if (!chip->queued_descriptors || chip->running) {
        return 0;
    }
    if (!chip->stream_started) {
        outl((uint32_t)chip->bdl_dma, chip->bus_master_port + AC97_PO_BDBAR);
    }
    ac97_program_lvi_locked(chip);
    ac97_bm_write16(chip, AC97_PO_SR, AC97_PO_SR_CLEAR);
    if (!(ac97_bm_read8(chip, AC97_PO_CR) & AC97_PO_CR_RUN)) {
        ac97_bm_write8(chip, AC97_PO_CR, AC97_PO_CR_RUN);
    }
    status = AC97_PO_SR_DCH;
    for (attempt = 0; attempt < AC97_START_WAIT_SPINS; ++attempt) {
        status = ac97_bm_read16(chip, AC97_PO_SR);
        if (!(status & AC97_PO_SR_DCH)) {
            break;
        }
        ac97_pause();
    }
    chip->running = (status & AC97_PO_SR_DCH) == 0U;
    chip->stream_started = chip->running ? 1U : chip->stream_started;
    chip->last_hw_civ = ac97_bm_read8(chip, AC97_PO_CIV) % AC97_BDL_COUNT;
    chip->last_hw_picb = ac97_bm_read16(chip, AC97_PO_PICB);
    chip->hw_civ = chip->last_hw_civ;
    chip->hw_picb = chip->last_hw_picb;
    if (chip->running) {
        pr_info("[driver] ac97 DMA ring started (loop, period=2048)\n");
        ac97_log_position(chip, status);
    } else {
        pr_err("[driver] ac97 DMA start rejected\n");
    }
    return chip->running ? 0 : -5;
}

/** @brief Refill the bounded idle lead and resume through the LVI frontier.
 * @return None; idle silence is excluded from application drain accounting.
 * Task context with driver lock held; descriptors stay owned until consumed.
 */
static void ac97_refill_silence_locked(struct ac97_state *chip)
{
    while (chip->queued_descriptors < AC97_LEAD_DESCRIPTORS &&
           chip->queued_descriptors < AC97_BDL_COUNT) {
        if (ac97_queue_descriptor_locked(chip, 0, AC97_BUFFER_BYTES) < 0) {
            break;
        }
    }
    if (!chip->running && chip->queued_descriptors) {
        (void)ac97_start_locked(chip);
    }
}

/** @brief Queue committed stereo frames into the controller-owned DMA ring. */
static int ac97_enqueue(struct pci_playback *playback, const void *data, unsigned int frames)
{
    struct ac97_state *chip = container_of(playback, struct ac97_state, playback);
    uint32_t length = frames * 4;
    const uint8_t *bytes = (const uint8_t *)data;
    uint32_t written = 0;
    if (!ac97_is_ready(chip) || (!data && length) || (length & 3U)) {
        return -22;
    }
    mutex_lock(&chip->io_lock);
    ac97_refresh_locked(chip);
    if (!chip->stream_started && !chip->queued_descriptors) {
        /* Prime two complete periods before exposing the stream to the
         * controller.  This gives the first real PCM block a stable lead and
         * prevents a just-started DMA engine from racing the producer. */
        while (chip->queued_descriptors < 2U) {
            if (ac97_queue_descriptor_locked(chip, 0, AC97_BUFFER_BYTES) < 0) {
                break;
            }
        }
    }
    while (written < length) {
        uint32_t chunk;
        if (chip->queued_descriptors >= AC97_BDL_COUNT) {
            ++chip->overruns;
            if (!chip->overrun_reported) {
                pr_warn("[driver] ac97 DMA queue full; short write\n");
                chip->overrun_reported = 1U;
            }
            break;
        }
        chunk = length - written;
        if (chunk > AC97_BUFFER_BYTES) {
            chunk = AC97_BUFFER_BYTES;
        }
        chunk &= ~3U;
        if (!chunk || ac97_queue_descriptor_locked(chip, bytes + written, chunk) < 0) {
            break;
        }
        written += chunk;
    }
    if (!chip->running && written) {
        ac97_refill_silence_locked(chip);
        if (!chip->running) { mutex_unlock(&chip->io_lock); return -EIO; }
    }
    mutex_unlock(&chip->io_lock);
    return (int)(written / 4);
}

/** @brief Read outstanding application frames, excluding device-generated silence. */
static unsigned int ac97_pending(struct pci_playback *playback)
{
    struct ac97_state *chip = container_of(playback, struct ac97_state, playback);
    mutex_lock(&chip->io_lock);
    ac97_refresh_locked(chip);
    unsigned int bytes = chip->queued_pcm_bytes;
    mutex_unlock(&chip->io_lock);
    return (bytes + 3u) / 4u;
}

/** @brief Probe one controller and prepare persistent 32-bit DMA before publication.
 * @return Zero, -ENODEV if absent, or initialization errno. Partial ownership
 * remains in ac97 for the registration ledger's fini, including failed STOP.
 * Task initialization only; hardware is unpublished until successful return.
 */
static int ac97_hardware_init(struct ac97_state *chip, struct pci_dev *pdev)
{
    uint16_t command;
    chip->pdev = pdev;
    int ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
    if (ret) return ret;
    ret = pci_enable_device(pdev);
    if (ret) return ret;
    chip->enabled = true;
    if (!(pci_resource_flags(pdev, 0) & IORESOURCE_IO) ||
        !(pci_resource_flags(pdev, 1) & IORESOURCE_IO) ||
        pci_resource_len(pdev, 0) < 0x100 || pci_resource_len(pdev, 1) < 0x40)
        return -ENODEV;
    ret = pci_request_selected_regions(pdev, 3, "snd_intel8x0");
    if (ret) return ret;
    chip->regions_requested = true;
    chip->mixer_port = pci_resource_start(pdev, 0);
    chip->bus_master_port = pci_resource_start(pdev, 1);
    chip->present = 1;
    pci_set_master(pdev);
    if (pci_read_config_word(pdev, PCI_COMMAND, &command) || command == UINT16_MAX ||
        (command & (PCI_COMMAND_IO | PCI_COMMAND_MASTER)) != (PCI_COMMAND_IO | PCI_COMMAND_MASTER))
        return -EIO;
    ac97_codec_initialize(chip);
    if (ac97_alloc_dma(chip) < 0) {
        return -12;
    }
    chip->active = 1;
    int error = ac97_stop(&chip->playback);
    if (!error) error = ac97_configure(&chip->playback, 48000);
    if (error) return error;
    pr_info("[driver] ac97 ready\n");
    return 0;
}

static void ac97_release(struct ac97_state *chip)
{
    struct pci_dev *pdev = chip->pdev;
    pci_set_drvdata(pdev, NULL);
    int busy = playback_disconnect(&chip->playback);
    if (chip->present) {
        int err = ac97_stop(&chip->playback);
        pci_clear_master(pdev);
        u16 command;
        if (pci_read_config_word(pdev, PCI_COMMAND, &command) ||
            (command & PCI_COMMAND_MASTER) || !pci_wait_for_pending_transaction(pdev) || busy) {
            pr_err("[ac97] DMA did not quiesce, retaining buffers\n");
            return;
        }
        if (err) pr_warn("[ac97] stopped PCI bus mastering after stream error\n");
    }
    ac97_free_dma(chip);
    if (chip->regions_requested) pci_release_selected_regions(pdev, 3);
    if (chip->enabled) pci_disable_device(pdev);
    kfree(chip);
}

static int ac97_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    (void)id;
    struct ac97_state *chip = kzalloc(sizeof(*chip), GFP_KERNEL);
    if (!chip) return -ENOMEM;
    mutex_init(&chip->io_lock);
    int ret = ac97_hardware_init(chip, pdev);
    if (ret) goto error;
    chip->playback = (struct pci_playback){
        .set_rate = ac97_configure, .enqueue = ac97_enqueue,
        .pending = ac97_pending, .stop = ac97_stop,
        .variable_rate = !!(ac97_read16(chip->mixer_port + AC97_NAM_EXT_AUDIO_ID) & AC97_EXT_AUDIO_VRA),
    };
    ret = playback_register(&chip->playback, pdev, "AC97", "Intel ICH AC97");
    if (ret) goto error;
    pci_set_drvdata(pdev, chip);
    return 0;
error:
    ac97_release(chip);
    return ret;
}

static void ac97_remove(struct pci_dev *pdev)
{
    ac97_release(pci_get_drvdata(pdev));
}

static struct pci_driver ac97_pci_driver = {
    .name = KBUILD_MODNAME, .id_table = ac97_ids,
    .probe = ac97_probe, .remove = ac97_remove,
};

module_pci_driver(ac97_pci_driver);
MODULE_LICENSE("Apache-2.0");
MODULE_DESCRIPTION("Intel ICH AC97 playback");
#ifndef MODULE
MODULE_ALIAS("pci:v00008086d00002415sv*sd*bc*sc*i*");
#endif
