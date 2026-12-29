#include <reliefos/driver.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/pci.h>
#include "../pci_playback.h"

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
    bool enabled;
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
    volatile uint32_t io_lock;
    uint8_t variable_rate;
};

static const struct reliefos_driver_kernel_api *kernel_api;
static struct ac97_state ac97;

static void ac97_free_dma(void);

static void ac97_copy(void *dst, const void *src, uint32_t length)
{
    uint8_t *out = (uint8_t *)dst;
    const uint8_t *in = (const uint8_t *)src;
    while (length--) {
        *out++ = *in++;
    }
}

static void ac97_zero(void *dst, uint32_t length)
{
    uint8_t *out = (uint8_t *)dst;
    while (length--) {
        *out++ = 0;
    }
}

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

static uint16_t ac97_pci_io_bar(uint8_t offset)
{
    uint32_t bar;
    if (pci_read_config_dword(ac97.pdev, offset, &bar)) return 0;
    uint32_t port;
    if (!(bar & PCI_BASE_ADDRESS_SPACE_IO)) {
        return 0;
    }
    port = bar & PCI_BASE_ADDRESS_IO_MASK;
    return port > 0xffffU ? 0 : (uint16_t)port;
}

static void ac97_pause(void)
{
    __asm__ volatile("pause");
}

static void ac97_lock(void)
{
    while (__sync_lock_test_and_set(&ac97.io_lock, 1U)) {
        ac97_pause();
    }
}

static void ac97_unlock(void)
{
    __sync_lock_release(&ac97.io_lock);
}

static uint8_t ac97_bm_read8(uint16_t offset)
{
    return inb((uint16_t)(ac97.bus_master_port + offset));
}

static void ac97_bm_write8(uint16_t offset, uint8_t value)
{
    outb(value, ac97.bus_master_port + offset);
}

static uint16_t ac97_bm_read16(uint16_t offset)
{
    return inw((uint16_t)(ac97.bus_master_port + offset));
}

static void ac97_bm_write16(uint16_t offset, uint16_t value)
{
    ac97_write16((uint16_t)(ac97.bus_master_port + offset), value);
}

/** @brief Reset both DMA occupancy and application-only drain accounting.
 * @return None. Task context with controller stopped and driver lock held.
 */
static void ac97_reset_stream_state(void)
{
    ac97.queued_bytes = 0;
    ac97.queued_pcm_bytes = 0;
    ac97.write_index = 0;
    ac97.queued_descriptors = 0;
    ac97.hw_civ = 0;
    ac97.hw_picb = 0;
    ac97.last_hw_civ = 0;
    ac97.last_hw_picb = 0;
    ac97.running = 0;
    ac97.stream_started = 0;
    ac97.underrun_reported = 0;
    ac97.overrun_reported = 0;
    ac97.diagnostic_reported = 0;
    ac97.nonzero_reported = 0;
    ac97.nonzero_consumed_reported = 0;
    ac97.nonzero_descriptor = 0;
    ac97_zero(ac97.slot_bytes, sizeof(ac97.slot_bytes));
    ac97_zero(ac97.slot_pcm, sizeof(ac97.slot_pcm));
}

static void ac97_refill_silence_locked(void);

/** @brief Stop and reset playback without forgetting an unacknowledged DMA lease.
 * @return Zero or -ETIMEDOUT; failed reset preserves all software ring state.
 * Task context under the driver lock; bounded port polling, no allocation.
 */
static int ac97_stop_locked(void)
{
    uint32_t attempt;
    if (!ac97.bus_master_port) {
        return 0;
    }
    ac97_bm_write8(AC97_PO_CR, 0);
    ac97_bm_write8(AC97_PO_CR, AC97_PO_CR_RESET);
    for (attempt = 0; attempt < AC97_RESET_WAIT_SPINS; ++attempt) {
        if (!(ac97_bm_read8(AC97_PO_CR) & AC97_PO_CR_RESET)) {
            break;
        }
        ac97_pause();
    }
    if (attempt == AC97_RESET_WAIT_SPINS) return -110;
    ac97_bm_write8(AC97_PO_CR, 0);
    ac97_bm_write16(AC97_PO_SR, AC97_PO_SR_CLEAR);
    ac97_reset_stream_state();
    return 0;
}

/** @brief Serialize a bounded controller STOP/reset transaction.
 * @return Zero or -ETIMEDOUT with the driver state retained for a later retry.
 * Task context; acquires only the private driver lock.
 */
static int ac97_stop(void)
{
    ac97_lock();
    int error = ac97_stop_locked();
    ac97_unlock();
    return error;
}

/** @brief Allocate persistent descriptors and PCM pages inside the 32-bit DMA mask.
 * @return Zero or -ENOMEM; partial runs are returned to the same DMA allocator.
 * Task initialization only, before publishing or starting the controller.
 */
static int ac97_alloc_dma(void)
{
    struct device *dev = &ac97.pdev->dev;
    ac97.bdl = dma_alloc_coherent(dev, 4096, &ac97.bdl_dma, GFP_KERNEL);
    if (!ac97.bdl) return -ENOMEM;
    ac97.buffers = dma_alloc_coherent(dev, AC97_RING_BYTES, &ac97.buffers_dma, GFP_KERNEL);
    if (!ac97.buffers) {
        ac97_free_dma();
        return -ENOMEM;
    }
    ac97_reset_stream_state();
    return 0;
}

/** @brief Return owned DMA runs after hardware is quiescent or before publication.
 * Task context; caller proves that no DMA engine can retain either run.
 */
static void ac97_free_dma(void)
{
    if (ac97.buffers)
        dma_free_coherent(&ac97.pdev->dev, AC97_RING_BYTES, ac97.buffers, ac97.buffers_dma);
    if (ac97.bdl)
        dma_free_coherent(&ac97.pdev->dev, 4096, ac97.bdl, ac97.bdl_dma);
    ac97.bdl_dma = 0;
    ac97.buffers_dma = 0;
    ac97.bdl = 0;
    ac97.buffers = 0;
}

static int ac97_is_ready(void)
{
    return ac97.active != 0;
}

static int ac97_configure_mixer_locked(void)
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
        uint16_t port = (uint16_t)(ac97.mixer_port + mixer_registers[index]);
        ac97_write16(port, 0U);
        if (ac97_read16(port) & 0x8000U) {
            /* Some emulators expose the mute bit for optional mixer paths
             * (notably headphone/CD) as read-only.  The write is still the
             * correct unmute request; do not reject an otherwise usable PCM
             * codec merely because that optional readback is conservative. */
            if (!warned) {
                kernel_api->console_log(CONSOLE_LOG_WARN, "[driver] ac97 codec mixer readback muted\n");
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
static void ac97_codec_initialize(void)
{
    uint16_t power = 0;
    uint32_t attempt;

    ac97_write16((uint16_t)(ac97.mixer_port + AC97_NAM_RESET), 0U);
    if (kernel_api->sleep_ms) {
        kernel_api->sleep_ms(2U);
    }
    ac97_write16((uint16_t)(ac97.mixer_port + AC97_NAM_POWERDOWN), 0U);
    for (attempt = 0; attempt < AC97_CODEC_READY_POLLS; ++attempt) {
        power = ac97_read16((uint16_t)(ac97.mixer_port + AC97_NAM_POWERDOWN));
        if ((power & AC97_POWER_READY_MASK) == AC97_POWER_READY_MASK) {
            break;
        }
        if (kernel_api->sleep_ms) {
            kernel_api->sleep_ms(1U);
        } else {
            ac97_pause();
        }
    }
    if ((power & AC97_POWER_READY_MASK) != AC97_POWER_READY_MASK) {
        kernel_api->console_log(CONSOLE_LOG_WARN, "[driver] ac97 codec power-ready bits unavailable; continuing\n");
    }
}

/** @brief Reconfigure a stopped controller for the caller's validated PCM format.
 * @param format Borrowed stereo S16_LE format.
 * @return Zero or negative errno; failed STOP leaves DMA and ring ownership intact.
 * Task context under the private driver lock, without releasing persistent DMA.
 */
static int ac97_configure(unsigned int rate)
{
    uint16_t ext_id;
    uint16_t ext_ctrl;
    if (!ac97_is_ready() || rate < 8000U ||
        rate > 48000U) {
        return -22;
    }
    ac97_lock();
    /* A format change is the one normal operation allowed to stop the
     * controller.  It leaves the persistent BDL in a known empty state. */
    int stop_error = ac97_stop_locked();
    if (stop_error) { ac97_unlock(); return stop_error; }
    if (rate != 48000U) {
        ext_id = ac97_read16((uint16_t)(ac97.mixer_port + AC97_NAM_EXT_AUDIO_ID));
        if (!(ext_id & AC97_EXT_AUDIO_VRA)) {
            ac97_unlock();
            return -95;
        }
        ext_ctrl = ac97_read16((uint16_t)(ac97.mixer_port + AC97_NAM_EXT_AUDIO_CTRL));
        ac97_write16((uint16_t)(ac97.mixer_port + AC97_NAM_EXT_AUDIO_CTRL),
                     (uint16_t)(ext_ctrl | AC97_EXT_AUDIO_VRA));
        ac97_write16((uint16_t)(ac97.mixer_port + AC97_NAM_PCM_FRONT_DAC_RATE),
                     (uint16_t)rate);
        ac97.variable_rate = 1;
    } else {
        ext_ctrl = ac97_read16((uint16_t)(ac97.mixer_port + AC97_NAM_EXT_AUDIO_CTRL));
        ac97_write16((uint16_t)(ac97.mixer_port + AC97_NAM_EXT_AUDIO_CTRL),
                     (uint16_t)(ext_ctrl & (uint16_t)~AC97_EXT_AUDIO_VRA));
        ac97_write16((uint16_t)(ac97.mixer_port + AC97_NAM_PCM_FRONT_DAC_RATE),
                     48000U);
        ac97.variable_rate = 0;
    }
    if (ac97_configure_mixer_locked() < 0) {
        ac97_unlock();
        return -5;
    }
    ext_ctrl = ac97_read16((uint16_t)(ac97.mixer_port + AC97_NAM_EXT_AUDIO_CTRL));
    (void)ext_ctrl;
    ac97.sample_rate = rate;
    ac97.channels = 2;
    ac97.bits_per_sample = 16;
    ac97_unlock();
    return 0;
}

static uint32_t ac97_civ_distance(uint32_t from, uint32_t to)
{
    return to >= from ? to - from : AC97_BDL_COUNT - from + to;
}

static void ac97_log_position(uint16_t status)
{
    if (ac97.diagnostic_reported) {
        return;
    }
    kernel_api->console_log(CONSOLE_LOG_DEBUG, "[driver] ac97 DMA ring active\n");
    (void)status;
    ac97.diagnostic_reported = 1U;
}

static void ac97_program_lvi_locked(void)
{
    uint32_t last;
    if (!ac97.queued_descriptors) {
        return;
    }
    last = (ac97.write_index + AC97_BDL_COUNT - 1U) % AC97_BDL_COUNT;
    ac97_bm_write8(AC97_PO_LVI, (uint8_t)last);
}

/** @brief Publish one descriptor, distinguishing application data from idle silence.
 * @param data Borrowed application bytes, or NULL for driver-generated silence.
 * @param length Frame-aligned byte count. @return Zero or -EINVAL.
 * Task context with driver lock held; DMA owns the copied bytes after publish.
 */
static int ac97_queue_descriptor_locked(const uint8_t *data, uint32_t length)
{
    uint32_t index;
    uint8_t *buffer;
    uint32_t nonzero = 0;
    if (!ac97.bdl || !ac97.buffers || !length || length > AC97_BUFFER_BYTES ||
        (length & 3U) || ac97.queued_descriptors >= AC97_BDL_COUNT) {
        return -22;
    }
    index = ac97.write_index;
    buffer = ac97.buffers + index * AC97_BUFFER_BYTES;
    if (data) {
        ac97_copy(buffer, data, length);
        for (uint32_t offset = 0; offset < length; ++offset) {
            nonzero |= data[offset];
        }
    } else {
        ac97_zero(buffer, length);
    }
    if (length < AC97_BUFFER_BYTES) {
        ac97_zero(buffer + length, AC97_BUFFER_BYTES - length);
    }
    ac97.bdl[index] = (struct ac97_buffer_desc){
        .address = (uint32_t)(ac97.buffers_dma + index * AC97_BUFFER_BYTES),
        .samples = (uint16_t)(length / 2U),
        .control = AC97_BDL_IOC,
    };
    __sync_synchronize();
    ac97.slot_bytes[index] = (uint16_t)length;
    ac97.slot_pcm[index] = data != NULL;
    if (nonzero && !ac97.nonzero_reported) {
        ac97.nonzero_reported = 1U;
        ac97.nonzero_descriptor = index;
        kernel_api->console_log(CONSOLE_LOG_DEBUG, "[driver] ac97 first nonzero PCM descriptor queued\n");
    }
    ac97.write_index = (index + 1U) % AC97_BDL_COUNT;
    ++ac97.queued_descriptors;
    ac97.queued_bytes += length;
    if(data)ac97.queued_pcm_bytes+=length;
    __sync_synchronize();
    ac97_program_lvi_locked();
    return 0;
}

/** @brief Consume hardware progress in DMA and application queue accounting.
 * @return None. Task context with driver lock held; idle silence stays in DMA
 * occupancy but cannot keep a user's drain permanently pending.
 */
static void ac97_refresh_locked(void)
{
    uint16_t status;
    uint32_t civ;
    uint32_t picb;
    uint32_t completed;
    uint32_t consumed = 0;
    uint32_t pcm_consumed = 0;
    uint32_t index;
    uint32_t terminal;

    if (!ac97.stream_started) {
        return;
    }
    status = ac97_bm_read16(AC97_PO_SR);
    civ = ac97_bm_read8(AC97_PO_CIV) % AC97_BDL_COUNT;
    picb = ac97_bm_read16(AC97_PO_PICB);
    ac97.hw_civ = civ;
    ac97.hw_picb = picb;
    if (status & AC97_PO_SR_CLEAR) {
        ac97_bm_write16(AC97_PO_SR, (uint16_t)(status & AC97_PO_SR_CLEAR));
    }
    if (!ac97.running) {
        ac97.running = (status & AC97_PO_SR_DCH) == 0U;
        ac97.last_hw_civ = civ;
        ac97.last_hw_picb = picb;
        if (!ac97.running) {
            ac97_refill_silence_locked();
        }
        return;
    }
    completed = ac97_civ_distance(ac97.last_hw_civ, civ);
    /* AC'97 leaves CIV pointing at the last descriptor when it reaches LVI.
     * PICB=0 plus DCH therefore represents one additional completed
     * descriptor even though CIV did not advance. */
    terminal = (status & AC97_PO_SR_DCH) && picb == 0U &&
               ac97.queued_descriptors > completed;
    if (terminal) {
        ++completed;
    }
    if (completed > ac97.queued_descriptors) {
        ++ac97.underruns;
        if (!ac97.underrun_reported) {
            kernel_api->console_log(CONSOLE_LOG_WARN, "[driver] ac97 DMA underrun; refilling silence\n");
            ac97.underrun_reported = 1U;
        }
        /* The hardware may still be running on the descriptor at CIV.  Drop
         * only software ownership and continue from the descriptor after it;
         * resetting the controller here would turn a transient underrun into
         * an audible click on every producer call. */
        ac97.queued_bytes = 0;
        ac97.queued_pcm_bytes = 0;
        ac97.queued_descriptors = 0;
        ac97.write_index = (civ + 1U) % AC97_BDL_COUNT;
        ac97_zero(ac97.slot_bytes, sizeof(ac97.slot_bytes));
        ac97_zero(ac97.slot_pcm, sizeof(ac97.slot_pcm));
        ac97.stream_started = 1U;
        ac97.running = (status & AC97_PO_SR_DCH) == 0U;
        ac97.last_hw_civ = civ;
        ac97.last_hw_picb = picb;
        ac97_refill_silence_locked();
        return;
    }
    if (completed) {
        index = ac97.last_hw_civ;
        consumed = ac97.last_hw_picb * 2U;
        if (consumed > ac97.slot_bytes[index]) {
            consumed = ac97.slot_bytes[index];
        }
        if(ac97.slot_pcm[index])pcm_consumed=consumed;
        for (uint32_t count = 0; count < completed; ++count) {
            index = (ac97.last_hw_civ + count) % AC97_BDL_COUNT;
            if (count) {
                consumed += ac97.slot_bytes[index];
                if(ac97.slot_pcm[index])pcm_consumed+=ac97.slot_bytes[index];
            }
            ac97.slot_bytes[index] = 0;
            ac97.slot_pcm[index] = 0;
            if (index == ac97.nonzero_descriptor &&
                ac97.nonzero_reported && !ac97.nonzero_consumed_reported) {
                kernel_api->console_log(CONSOLE_LOG_DEBUG, "[driver] ac97 first nonzero DMA descriptor consumed\n");
                ac97.nonzero_consumed_reported = 1U;
            }
            if (ac97.queued_descriptors) {
                --ac97.queued_descriptors;
            }
        }
        /* CIV may already have advanced into a partly played descriptor.
         * Retire that prefix now: the next query only sees PICB deltas. A
         * terminal CIV still names the descriptor retired above. */
        if (!terminal && ac97.queued_descriptors &&
            picb * 2U < ac97.slot_bytes[civ]) {
            uint32_t prefix = ac97.slot_bytes[civ] - picb * 2U;
            consumed += prefix;
            if (ac97.slot_pcm[civ]) pcm_consumed += prefix;
        }
    } else if (picb < ac97.last_hw_picb) {
        consumed = (ac97.last_hw_picb - picb) * 2U;
        if (consumed > ac97.queued_bytes) {
            consumed = ac97.queued_bytes;
        }
        if(ac97.slot_pcm[ac97.last_hw_civ])pcm_consumed=consumed;
    }
    if (consumed >= ac97.queued_bytes) {
        ac97.queued_bytes = 0;
    } else {
        ac97.queued_bytes -= consumed;
    }
    ac97.queued_pcm_bytes=pcm_consumed>=ac97.queued_pcm_bytes?0:
        ac97.queued_pcm_bytes-pcm_consumed;
    ac97.last_hw_civ = civ;
    ac97.last_hw_picb = picb;
    if (status & AC97_PO_SR_DCH) {
        ac97.running = 0;
        /* Keep the controller fed even when the producer missed an entire
         * queue window.  The next write is appended after this silent lead,
         * so it is never discarded and DMA is not repeatedly reset. */
        ac97_refill_silence_locked();
    }
}

/** @brief Start an idle engine or adopt the automatic LVI restart.
 * @return Zero when DMA runs, or -EIO if the controller stays halted.
 * Task context with driver lock held. Updating LVI resumes a halted RUN
 * engine; rewriting RUN would fetch PIV again and skip that descriptor.
 */
static int ac97_start_locked(void)
{
    uint16_t status;
    uint32_t attempt;
    if (!ac97.queued_descriptors || ac97.running) {
        return 0;
    }
    if (!ac97.stream_started) {
        outl((uint32_t)ac97.bdl_dma, ac97.bus_master_port + AC97_PO_BDBAR);
    }
    ac97_program_lvi_locked();
    ac97_bm_write16(AC97_PO_SR, AC97_PO_SR_CLEAR);
    if (!(ac97_bm_read8(AC97_PO_CR) & AC97_PO_CR_RUN)) {
        ac97_bm_write8(AC97_PO_CR, AC97_PO_CR_RUN);
    }
    status = AC97_PO_SR_DCH;
    for (attempt = 0; attempt < AC97_START_WAIT_SPINS; ++attempt) {
        status = ac97_bm_read16(AC97_PO_SR);
        if (!(status & AC97_PO_SR_DCH)) {
            break;
        }
        ac97_pause();
    }
    ac97.running = (status & AC97_PO_SR_DCH) == 0U;
    ac97.stream_started = ac97.running ? 1U : ac97.stream_started;
    ac97.last_hw_civ = ac97_bm_read8(AC97_PO_CIV) % AC97_BDL_COUNT;
    ac97.last_hw_picb = ac97_bm_read16(AC97_PO_PICB);
    ac97.hw_civ = ac97.last_hw_civ;
    ac97.hw_picb = ac97.last_hw_picb;
    if (ac97.running) {
        kernel_api->console_log(CONSOLE_LOG_INFO, "[driver] ac97 DMA ring started (loop, period=2048)\n");
        ac97_log_position(status);
    } else {
        kernel_api->console_log(CONSOLE_LOG_ERROR, "[driver] ac97 DMA start rejected\n");
    }
    return ac97.running ? 0 : -5;
}

/** @brief Refill the bounded idle lead and resume through the LVI frontier.
 * @return None; idle silence is excluded from application drain accounting.
 * Task context with driver lock held; descriptors stay owned until consumed.
 */
static void ac97_refill_silence_locked(void)
{
    while (ac97.queued_descriptors < AC97_LEAD_DESCRIPTORS &&
           ac97.queued_descriptors < AC97_BDL_COUNT) {
        if (ac97_queue_descriptor_locked(0, AC97_BUFFER_BYTES) < 0) {
            break;
        }
    }
    if (!ac97.running && ac97.queued_descriptors) {
        (void)ac97_start_locked();
    }
}

/** @brief Queue committed stereo frames into the controller-owned DMA ring. */
static int ac97_enqueue(const void *data, unsigned int frames)
{
    uint32_t length = frames * 4;
    const uint8_t *bytes = (const uint8_t *)data;
    uint32_t written = 0;
    if (!ac97_is_ready() || (!data && length) || (length & 3U)) {
        return -22;
    }
    ac97_lock();
    ac97_refresh_locked();
    if (!ac97.stream_started && !ac97.queued_descriptors) {
        /* Prime two complete periods before exposing the stream to the
         * controller.  This gives the first real PCM block a stable lead and
         * prevents a just-started DMA engine from racing the producer. */
        while (ac97.queued_descriptors < 2U) {
            if (ac97_queue_descriptor_locked(0, AC97_BUFFER_BYTES) < 0) {
                break;
            }
        }
    }
    while (written < length) {
        uint32_t chunk;
        if (ac97.queued_descriptors >= AC97_BDL_COUNT) {
            ++ac97.overruns;
            if (!ac97.overrun_reported) {
                kernel_api->console_log(CONSOLE_LOG_WARN, "[driver] ac97 DMA queue full; short write\n");
                ac97.overrun_reported = 1U;
            }
            break;
        }
        chunk = length - written;
        if (chunk > AC97_BUFFER_BYTES) {
            chunk = AC97_BUFFER_BYTES;
        }
        chunk &= ~3U;
        if (!chunk || ac97_queue_descriptor_locked(bytes + written, chunk) < 0) {
            break;
        }
        written += chunk;
    }
    if (!ac97.running && written) {
        ac97_refill_silence_locked();
        if (!ac97.running) { ac97_unlock(); return -EIO; }
    }
    ac97_unlock();
    return (int)(written / 4);
}

/** @brief Read outstanding application frames, excluding device-generated silence. */
static unsigned int ac97_pending(void)
{
    ac97_lock();
    ac97_refresh_locked();
    unsigned int bytes = ac97.queued_pcm_bytes;
    ac97_unlock();
    return (bytes + 3u) / 4u;
}

/** @brief Probe one controller and prepare persistent 32-bit DMA before publication.
 * @return Zero, -ENODEV if absent, or initialization errno. Partial ownership
 * remains in ac97 for the registration ledger's fini, including failed STOP.
 * Task initialization only; hardware is unpublished until successful return.
 */
static int ac97_hardware_init(struct pci_dev *pdev)
{
    uint16_t command;
    ac97.pdev = pdev;
    int ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
    if (ret) return ret;
    ret = pci_enable_device(pdev);
    if (ret) return ret;
    ac97.enabled = true;
    ac97.present = 1;
    ac97.mixer_port = ac97_pci_io_bar(PCI_BASE_ADDRESS_0);
    ac97.bus_master_port = ac97_pci_io_bar(PCI_BASE_ADDRESS_1);
    if (!ac97.mixer_port || !ac97.bus_master_port) {
        return -19;
    }
    pci_set_master(pdev);
    if (pci_read_config_word(pdev, PCI_COMMAND, &command) || command == UINT16_MAX ||
        (command & (PCI_COMMAND_IO | PCI_COMMAND_MASTER)) != (PCI_COMMAND_IO | PCI_COMMAND_MASTER))
        return -EIO;
    ac97_codec_initialize();
    if (ac97_alloc_dma() < 0) {
        return -12;
    }
    ac97.active = 1;
    int error = ac97_stop();
    if (!error) error = ac97_configure(48000);
    if (error) return error;
    kernel_api->console_log(CONSOLE_LOG_INFO, "[driver] ac97 ready\n");
    return 0;
}

/* The PCM provider has one hardware slot. Reserve it throughout
 * probe rollback so another matching function cannot overwrite live DMA. */
static int probe_error;
static bool pci_registered;

static int ac97_quiesce(void)
{
    int rc = playback_disconnect(&ac97.playback);
    if (rc) return rc;
    struct pci_dev *pdev = ac97.pdev;
    if (pdev && ac97.present) {
        uint16_t command;
        pci_clear_master(pdev);
        if (pci_read_config_word(pdev, PCI_COMMAND, &command) || (command & PCI_COMMAND_MASTER))
            return -EIO;
    }
    int ret = ac97_stop();
    if (ret) return ret;
    ac97_free_dma();
    if (ac97.enabled) pci_disable_device(pdev);
    if (pdev) pci_set_drvdata(pdev, NULL);
    ac97_zero(&ac97, sizeof(ac97));
    return 0;
}

static int ac97_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    (void)id;
    if (ac97.pdev) return -EBUSY;
    int ret = ac97_hardware_init(pdev);
    if (ret) {
        probe_error = ret;
        /* The manager retries any failed STOP from its fallible fini phase. */
        (void)ac97_quiesce();
        return ret;
    }
    pci_set_drvdata(pdev, &ac97);
    return 0;
}

static void ac97_remove(struct pci_dev *pdev)
{
    if (pci_get_drvdata(pdev) == &ac97 && ac97_quiesce())
        kernel_api->console_log(CONSOLE_LOG_ERROR, "[ac97] STOP failed, retaining DMA\n");
}

static struct pci_driver ac97_pci_driver = {
    .name = "ac97", .id_table = ac97_ids,
    .probe = ac97_probe, .remove = ac97_remove,
};

/** @brief Initialize the AC97 controller and publish its ALSA playback device.
 * @param api Borrowed checked service table, retained until safe fini.
 * @return Zero or negative errno; caller owns unwind of partial hardware state.
 * Task initialization, no module registry lock held across hardware operations.
 */
static int ac97_driver_init(const struct reliefos_driver_kernel_api *api)
{
    if (!api || api->abi_version != RELIEFOS_DRIVER_ABI_VERSION ||
        api->struct_size < RELIEFOS_DRIVER_LOG_API_SIZE || !api->console_log ||
        !api->audio_register_card || !api->audio_unregister_card || !api->report_teardown_failure)
        return -EINVAL;
    kernel_api = api;
    probe_error = -ENODEV;
    int ret = pci_register_driver(&ac97_pci_driver);
    if (ret) return ret;
    pci_registered = true;
    if (!ac97.pdev || pci_get_drvdata(ac97.pdev) != &ac97) return probe_error;
    ac97.playback = (struct pci_playback){
        .set_rate = ac97_configure, .enqueue = ac97_enqueue,
        .pending = ac97_pending, .stop = ac97_stop,
        .variable_rate = !!(ac97_read16(ac97.mixer_port + AC97_NAM_EXT_AUDIO_ID) & AC97_EXT_AUDIO_VRA),
    };
    return playback_register(&ac97.playback, ac97.pdev, api,
                             (struct audio_card_identity){.id="AC97", .name="Intel ICH AC97"});
}

/* STOP is fallible, unlike PCI remove. Keep the function bound on failure
 * until the owner manager can retry, and only then drop the registration. */
static void ac97_driver_fini(void)
{
    int error = ac97_quiesce();
    if (error) {
        kernel_api->report_teardown_failure(error);
        return;
    }
    if (pci_registered) {
        pci_unregister_driver(&ac97_pci_driver);
        pci_registered = false;
    }
    kernel_api = NULL;
}

const struct reliefos_driver_module ac97_driver_module = {
    .magic = RELIEFOS_DRIVER_MODULE_MAGIC,
    .abi_version = RELIEFOS_DRIVER_ABI_VERSION,
    .struct_size = sizeof(struct reliefos_driver_module),
    .kind = RELIEFOS_DRIVER_KIND_AUDIO,
    .name = "ac97",
    .version = 1U,
    .reserved = 0,
    .init = ac97_driver_init,
    .fini = ac97_driver_fini,
};
