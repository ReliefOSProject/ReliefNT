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

#define ES1371_VENDOR_ENSONIQ 0x1274U
#define ES1371_DEVICE_AUDIOPCI 0x1371U

static const struct pci_device_id es1371_ids[] = {
    {PCI_DEVICE(ES1371_VENDOR_ENSONIQ, ES1371_DEVICE_AUDIOPCI)},
    { }
};
MODULE_DEVICE_TABLE(pci, es1371_ids);

#define ES_REG_CONTROL 0x00U
#define ES_REG_STATUS 0x04U
#define ES_REG_MEM_PAGE 0x0cU
#define ES_REG_SRC 0x10U
#define ES_REG_CODEC 0x14U
#define ES_REG_LEGACY 0x18U
#define ES_REG_SERIAL 0x20U
#define ES_REG_DAC1_COUNT 0x24U
#define ES_REG_DAC1_FRAME 0x30U
#define ES_REG_DAC1_SIZE 0x34U

#define ES_PAGE_DAC 0x0cU

#define ES_CONTROL_SYNC_RESET 0x00004000U
#define ES_CONTROL_DAC1_ENABLE 0x00000040U
#define ES_CONTROL_DMA_ENABLE 0x00000070U /* ADC, DAC2 and DAC1. */

#define ES_STATUS_INTR 0x80000000U
#define ES_STATUS_DAC1 0x00000004U

#define ES_SERIAL_P1_LOOP 0x00000000U
#define ES_SERIAL_P1_PAUSE (1U << 11)
#define ES_SERIAL_P1_INT_EN (1U << 8)
#define ES_SERIAL_P1_SCT_RLD (1U << 7)
#define ES_SERIAL_P1_16BIT_STEREO 0x00000003U
#define ES_SERIAL_DAC1_16BIT_STEREO \
    (ES_SERIAL_P1_INT_EN | ES_SERIAL_P1_16BIT_STEREO)

#define ES_SRC_DISABLE 0x00400000U
#define ES_SRC_DISABLE_DAC1 0x00200000U
#define ES_SRC_DISABLE_DAC2 0x00100000U
#define ES_SRC_DISABLE_ADC 0x00080000U
#define ES_SRC_BUSY 0x00800000U
#define ES_SRC_WRITE 0x01000000U
#define ES_SRC_STATE_MASK (ES_SRC_DISABLE | ES_SRC_DISABLE_DAC1 | \
                           ES_SRC_DISABLE_DAC2 | ES_SRC_DISABLE_ADC)

#define ES_CODEC_READY 0x80000000U
#define ES_CODEC_WRITE_IN_PROGRESS 0x40000000U
#define ES_CODEC_READ_REQUEST 0x00800000U
#define ES_CODEC_SAFE_STATE 0x00010000U
#define ES_CODEC_TRANSITION_MASK (ES_SRC_BUSY | 0x00070000U)

#define ES_SRC_DAC1 0x70U
#define ES_SRC_DAC2 0x74U
#define ES_SRC_ADC 0x78U
#define ES_SRC_VOLUME_ADC 0x6cU
#define ES_SRC_VOLUME_DAC1 0x7cU
#define ES_SRC_VOLUME_DAC2 0x7eU
#define ES_SRC_TRUNC_N 0x00U
#define ES_SRC_INT_REGS 0x01U
#define ES_SRC_VFREQ_FRAC 0x03U

#define ES_AC97_RESET 0x00U
#define ES_AC97_MASTER_VOLUME 0x02U
#define ES_AC97_PCM_VOLUME 0x18U
#define ES_AC97_GENERAL_PURPOSE 0x20U
#define ES_AC97_POWERDOWN 0x26U
#define ES_AC97_VENDOR_ID1 0x7cU
#define ES_AC97_VENDOR_ID2 0x7eU
#define ES_AC97_POWER_READY_MASK 0x000fU

#define ES1371_DMA_BYTES (16U * 1024U)
#define ES1371_DMA_PAGES (ES1371_DMA_BYTES / 4096U)
#define ES1371_DMA_FRAME_BYTES 4U
#define ES1371_DMA_PERIOD_BYTES 2048U
#define ES1371_DMA_LEAD_BYTES (ES1371_DMA_PERIOD_BYTES * 2U)
#define ES1371_DMA_GUARD_BYTES ES1371_DMA_FRAME_BYTES
#define ES1371_WAIT_SPINS 1000000U

struct es1371_state {
    struct pci_playback playback;
    uint32_t present;
    uint32_t active;
    struct pci_dev *pdev;
    bool enabled, regions_requested;
    uint16_t io_port;
    dma_addr_t dma_addr;
    uint8_t *dma_buffer;
    uint32_t control;
    uint32_t serial;
    uint32_t sample_rate;
    uint16_t channels;
    uint16_t bits_per_sample;
    uint32_t queued_bytes;
    uint32_t leading_silence_bytes;
    uint32_t underruns;
    uint32_t overruns;
    uint32_t dma_write;
    uint32_t dma_last_cursor;
    uint32_t dma_configured;
    uint32_t dma_running;
    uint32_t producer_initialized;
    uint32_t empty_reported;
    uint32_t overrun_reported;
    uint32_t cursor_reported;
    uint32_t nonzero_reported;
    uint32_t nonzero_range_start;
    uint32_t nonzero_range_end;
    uint32_t nonzero_range_pending;
    uint32_t nonzero_checksum;
    uint32_t diagnostics_reported;
    uint32_t cursor_probe_pending;
    uint32_t cursor_probe_baseline;
    uint32_t cursor_progress_baseline;
    uint32_t cursor_progress_samples;
    uint32_t cursor_progress_reported;
    struct mutex io_lock;
};


static uint32_t es1371_read(struct es1371_state *chip, uint16_t offset);
static void es1371_write(struct es1371_state *chip, uint16_t offset, uint32_t value);

static void es1371_log_registers(struct es1371_state *chip)
{
    if (chip->diagnostics_reported) return;
    es1371_write(chip, ES_REG_MEM_PAGE, ES_PAGE_DAC);
    uint32_t control = es1371_read(chip, ES_REG_CONTROL);
    uint32_t serial = es1371_read(chip, ES_REG_SERIAL);
    uint32_t status = es1371_read(chip, ES_REG_STATUS);
    uint32_t size = es1371_read(chip, ES_REG_DAC1_SIZE);
    uint32_t count = es1371_read(chip, ES_REG_DAC1_COUNT);
    pr_debug(
        "[driver] es1371 regs ctl=0x%08x serial=0x%08x status=0x%08x size=0x%08x count=0x%08x\n",
        control, serial, status, size, count);
    chip->diagnostics_reported = 1U;
}

static void es1371_pause(void)
{
    cpu_relax();
}

static uint32_t es1371_read(struct es1371_state *chip, uint16_t offset)
{
    return inl((uint16_t)(chip->io_port + offset));
}

static void es1371_write(struct es1371_state *chip, uint16_t offset, uint32_t value)
{
    outl(value, chip->io_port + offset);
}


static int es1371_wait_src(struct es1371_state *chip, uint32_t *out_value)
{
    uint32_t value = 0;
    for (uint32_t i = 0; i < ES1371_WAIT_SPINS; ++i) {
        value = es1371_read(chip, ES_REG_SRC);
        if (!(value & ES_SRC_BUSY)) {
            if (out_value) {
                *out_value = value;
            }
            return 0;
        }
        es1371_pause();
    }
    return -110;
}

static int es1371_src_write(struct es1371_state *chip, uint16_t address, uint16_t value)
{
    uint32_t state;
    if (es1371_wait_src(chip, &state) < 0) {
        return -110;
    }
    state &= ES_SRC_STATE_MASK;
    es1371_write(chip, ES_REG_SRC, state | ((uint32_t)(address & 0x7fU) << 25) |
                               (uint32_t)value | ES_SRC_WRITE);
    return es1371_wait_src(chip, 0);
}

static int es1371_src_read(struct es1371_state *chip, uint16_t address, uint16_t *out_value)
{
    uint32_t original;
    uint32_t value;
    if (!out_value || es1371_wait_src(chip, &original) < 0) {
        return -110;
    }
    es1371_write(chip, ES_REG_SRC, (original & ES_SRC_STATE_MASK) |
                               ((uint32_t)(address & 0x7fU) << 25) |
                               ES_CODEC_SAFE_STATE);
    for (uint32_t i = 0; i < ES1371_WAIT_SPINS; ++i) {
        value = es1371_read(chip, ES_REG_SRC);
        if ((value & (ES_SRC_BUSY | 0x00070000U)) == ES_CODEC_SAFE_STATE) {
            *out_value = (uint16_t)value;
            es1371_write(chip, ES_REG_SRC, (original & ES_SRC_STATE_MASK) |
                                       ((uint32_t)(address & 0x7fU) << 25));
            return 0;
        }
        es1371_pause();
    }
    es1371_write(chip, ES_REG_SRC, original & ES_SRC_STATE_MASK);
    return -110;
}

static int es1371_set_dac1_rate(struct es1371_state *chip, uint32_t sample_rate)
{
    uint16_t int_regs;
    uint32_t frequency;
    uint32_t state;
    frequency = ((sample_rate << 15) + 1500U) / 3000U;
    if (es1371_wait_src(chip, &state) < 0) {
        return -110;
    }
    es1371_write(chip, ES_REG_SRC, (state & (ES_SRC_DISABLE | ES_SRC_DISABLE_DAC2 |
                                        ES_SRC_DISABLE_ADC)) |
                               ES_SRC_DISABLE_DAC1);
    if (es1371_src_read(chip, ES_SRC_DAC1 + ES_SRC_INT_REGS, &int_regs) < 0 ||
        es1371_src_write(chip, ES_SRC_DAC1 + ES_SRC_INT_REGS,
                          (uint16_t)((int_regs & 0x00ffU) |
                                     ((frequency >> 5) & 0xfc00U))) < 0 ||
        es1371_src_write(chip, ES_SRC_DAC1 + ES_SRC_VFREQ_FRAC,
                          (uint16_t)(frequency & 0x7fffU)) < 0 ||
        es1371_wait_src(chip, &state) < 0) {
        return -110;
    }
    es1371_write(chip, ES_REG_SRC, state & (ES_SRC_DISABLE | ES_SRC_DISABLE_DAC2 |
                                       ES_SRC_DISABLE_ADC));
    return 0;
}

static int es1371_wait_codec_idle(struct es1371_state *chip, uint32_t *out_value)
{
    uint32_t value = 0;
    for (uint32_t i = 0; i < ES1371_WAIT_SPINS; ++i) {
        value = es1371_read(chip, ES_REG_CODEC);
        if (!(value & ES_CODEC_WRITE_IN_PROGRESS)) {
            if (out_value) {
                *out_value = value;
            }
            return 0;
        }
        es1371_pause();
    }
    return -110;
}

/*
 * ES1371 codec cycles may only be issued from the SRC's short safe window.
 * Keep the transition protocol in one place so a SMP caller cannot leave the
 * SRC exposed after a failed mixer operation.
 */
static int es1371_codec_begin(struct es1371_state *chip, uint32_t *out_original)
{
    uint32_t original;
    uint32_t src;
    if (!out_original || es1371_wait_codec_idle(chip, 0) < 0 ||
        es1371_wait_src(chip, &original) < 0) {
        return -110;
    }
    es1371_write(chip, ES_REG_SRC,
                  (original & ES_SRC_STATE_MASK) | ES_CODEC_SAFE_STATE);
    for (uint32_t i = 0; i < ES1371_WAIT_SPINS; ++i) {
        src = es1371_read(chip, ES_REG_SRC);
        if ((src & ES_CODEC_TRANSITION_MASK) == 0U) {
            break;
        }
        es1371_pause();
        if (i + 1U == ES1371_WAIT_SPINS) {
            es1371_write(chip, ES_REG_SRC, original & ES_SRC_STATE_MASK);
            return -110;
        }
    }
    for (uint32_t i = 0; i < ES1371_WAIT_SPINS; ++i) {
        src = es1371_read(chip, ES_REG_SRC);
        if ((src & ES_CODEC_TRANSITION_MASK) == ES_CODEC_SAFE_STATE) {
            *out_original = original;
            return 0;
        }
        es1371_pause();
    }
    es1371_write(chip, ES_REG_SRC, original & ES_SRC_STATE_MASK);
    return -110;
}

static void es1371_codec_end(struct es1371_state *chip, uint32_t original)
{
    (void)es1371_wait_src(chip, 0);
    es1371_write(chip, ES_REG_SRC, original & ES_SRC_STATE_MASK);
}

static int es1371_codec_write(struct es1371_state *chip, uint16_t address, uint16_t value)
{
    uint32_t original;
    if (es1371_codec_begin(chip, &original) < 0) {
        return -110;
    }
    es1371_write(chip, ES_REG_CODEC, ((uint32_t)(address & 0x7fU) << 16) | value);
    es1371_codec_end(chip, original);
    return es1371_wait_codec_idle(chip, 0);
}

static int es1371_codec_read(struct es1371_state *chip, uint16_t address, uint16_t *out_value)
{
    uint32_t original;
    uint32_t codec;
    if (!out_value || es1371_codec_begin(chip, &original) < 0) {
        return -110;
    }
    es1371_write(chip, ES_REG_CODEC, ((uint32_t)(address & 0x7fU) << 16) |
                                  ES_CODEC_READ_REQUEST);
    es1371_codec_end(chip, original);
    if (es1371_wait_codec_idle(chip, 0) < 0) {
        return -110;
    }
    for (uint32_t i = 0; i < ES1371_WAIT_SPINS; ++i) {
        codec = es1371_read(chip, ES_REG_CODEC);
        if (codec & ES_CODEC_READY) {
            *out_value = (uint16_t)codec;
            return 0;
        }
        es1371_pause();
    }
    return -110;
}

static void es1371_log_codec(uint16_t reset, uint16_t vendor1,
                              uint16_t vendor2, uint16_t power,
                              uint16_t master, uint16_t pcm)
{
    pr_debug(
        "[driver] es1371 codec reset=0x%04x vendor=0x%04x%04x power=0x%04x master=0x%04x pcm=0x%04x\n",
        (unsigned)reset, (unsigned)vendor1, (unsigned)vendor2,
        (unsigned)power, (unsigned)master, (unsigned)pcm);
}

static int es1371_codec_initialize(struct es1371_state *chip)
{
    uint16_t reset;
    uint16_t vendor1;
    uint16_t vendor2;
    uint16_t power;
    uint16_t master;
    uint16_t pcm;

    /* Match the ES1371/AC'97 sequence used by mature drivers: reset the
     * codec, give its Vref time to settle, then prove read and write cycles
     * work before enabling DAC1. */
    if (es1371_codec_write(chip, ES_AC97_RESET, 0U) < 0) {
        return -110;
    }
    msleep(750U);
    if (es1371_codec_read(chip, ES_AC97_RESET, &reset) < 0 ||
        es1371_codec_read(chip, ES_AC97_VENDOR_ID1, &vendor1) < 0 ||
        es1371_codec_read(chip, ES_AC97_VENDOR_ID2, &vendor2) < 0) {
        return -110;
    }
    msleep(50U);
    if (es1371_codec_write(chip, ES_AC97_POWERDOWN, 0U) < 0 ||
        es1371_codec_write(chip, ES_AC97_GENERAL_PURPOSE, 0U) < 0 ||
        es1371_codec_write(chip, ES_AC97_MASTER_VOLUME, 0U) < 0 ||
        es1371_codec_write(chip, ES_AC97_PCM_VOLUME, 0U) < 0) {
        return -110;
    }
    for (uint32_t attempt = 0; attempt < 100U; ++attempt) {
        if (es1371_codec_read(chip, ES_AC97_POWERDOWN, &power) < 0) {
            return -110;
        }
        if ((power & ES_AC97_POWER_READY_MASK) == ES_AC97_POWER_READY_MASK) {
            break;
        }
        if (attempt + 1U == 100U) {
            return -110;
        }
        msleep(1U);
    }
    if (es1371_codec_read(chip, ES_AC97_MASTER_VOLUME, &master) < 0 ||
        es1371_codec_read(chip, ES_AC97_PCM_VOLUME, &pcm) < 0) {
        return -110;
    }
    es1371_log_codec(reset, vendor1, vendor2, power, master, pcm);
    if (master != 0U || pcm != 0U) {
        pr_warn("[driver] es1371 codec mixer readback mismatch\n");
        return -5;
    }
    return 0;
}

/** @brief Stop every DMA channel before discarding transport/application occupancy.
 * @return Zero or -ETIMEDOUT retaining state and DMA. Task context, caller
 * serializes register access; bounded polling needs no IRQ progress.
 */
static int es1371_stop(struct pci_playback *playback)
{
    struct es1371_state *chip = container_of(playback, struct es1371_state, playback);
    if (!chip->io_port) {
        return 0;
    }
    es1371_write(chip, ES_REG_SERIAL, 0);
    chip->serial = 0;
    chip->control &= ~ES_CONTROL_DMA_ENABLE;
    es1371_write(chip, ES_REG_CONTROL, chip->control);
    unsigned attempt;
    for (attempt = 0; attempt < 1000; ++attempt) {
        if (!(es1371_read(chip, ES_REG_CONTROL) & ES_CONTROL_DMA_ENABLE)) break;
        es1371_pause();
    }
    if (attempt == 1000) return -110;
    chip->queued_bytes = 0;
    chip->leading_silence_bytes = 0;
    chip->dma_write = 0;
    chip->dma_last_cursor = 0;
    chip->dma_configured = 0;
    chip->dma_running = 0;
    chip->producer_initialized = 0;
    chip->empty_reported = 0;
    chip->overrun_reported = 0;
    return 0;
}

/*
 * DAC1 period status is level-triggered.  An ES1371 acknowledges it by
 * briefly clearing P1_INT_EN then restoring the active serial format.  This
 * is the same sequence used by the Linux driver.  ReliefOS currently polls
 * audio progress rather than registering the PCI audio IRQ, so perform the
 * acknowledgement at each serialized hardware access.
 */
static void es1371_ack_dac1_irq(struct es1371_state *chip)
{
    uint32_t status;
    if (!chip->dma_running || !(chip->serial & ES_SERIAL_P1_INT_EN)) {
        return;
    }
    status = es1371_read(chip, ES_REG_STATUS);
    if ((status & (ES_STATUS_INTR | ES_STATUS_DAC1)) ==
        (ES_STATUS_INTR | ES_STATUS_DAC1)) {
        es1371_write(chip, ES_REG_SERIAL, chip->serial & ~ES_SERIAL_P1_INT_EN);
        es1371_write(chip, ES_REG_SERIAL, chip->serial);
    }
}

static uint32_t es1371_dma_cursor(struct es1371_state *chip)
{
    uint32_t current;
    es1371_write(chip, ES_REG_MEM_PAGE, ES_PAGE_DAC);
    current = (es1371_read(chip, ES_REG_DAC1_SIZE) >> 14) & 0x3fffcU;
    if (current >= ES1371_DMA_BYTES) {
        return 0;
    }
    return current & ~(ES1371_DMA_FRAME_BYTES - 1U);
}

static void es1371_ring_copy(struct es1371_state *chip, uint32_t offset, const uint8_t *data, uint32_t length)
{
    uint32_t first = ES1371_DMA_BYTES - offset;
    if (first > length) {
        first = length;
    }
    memcpy(chip->dma_buffer + offset, data, first);
    if (length > first) {
        memcpy(chip->dma_buffer, data + first, length - first);
    }
}

/*
 * The device may be consuming the ring while a producer detects an
 * underrun.  Never clear the complete allocation in that case: doing so can
 * erase a sample which the DMA engine has already fetched but not yet handed
 * to the codec.  Only initialise the new, known-safe lead region.
 */
static void es1371_ring_zero(struct es1371_state *chip, uint32_t offset, uint32_t length)
{
    uint32_t first = ES1371_DMA_BYTES - offset;
    if (first > length) {
        first = length;
    }
    memset(chip->dma_buffer + offset, 0, first);
    if (length > first) {
        memset(chip->dma_buffer, 0, length - first);
    }
}

/** @brief Initialize a silent cyclic DMA ring while its engine is stopped.
 * @return Zero, -ENODEV for missing DMA, or STOP errno retaining the old ring.
 * Task context; caller holds I/O lock and owns the persistent DMA run.
 */
static int es1371_start_dma(struct es1371_state *chip)
{
    uint32_t cursor;
    if (!chip->dma_buffer || !chip->dma_addr) {
        return -19;
    }
    if (chip->dma_configured) {
        return 0;
    }

    /* Program DAC1 while stopped.  Starting from a zeroed ring guarantees
     * that an initial scheduling delay produces silence, never stale data. */
    int stop_error = es1371_stop(&chip->playback);
    if (stop_error) return stop_error;
    memset(chip->dma_buffer, 0, ES1371_DMA_BYTES);
    es1371_write(chip, ES_REG_MEM_PAGE, ES_PAGE_DAC);
    es1371_write(chip, ES_REG_DAC1_FRAME, (uint32_t)chip->dma_addr);
    es1371_write(chip, ES_REG_DAC1_SIZE,
                  (ES1371_DMA_BYTES / ES1371_DMA_FRAME_BYTES) - 1U);
    /* ES1371's sample counter is a period counter.  P1_INT_EN is required by
     * both real AudioPCI hardware and VMware's model to advance the DMA
     * engine; the interrupt is harmless because ReliefOS polls the cursor. */
    chip->serial = ES_SERIAL_DAC1_16BIT_STEREO;
    es1371_write(chip, ES_REG_SERIAL, chip->serial);
    es1371_write(chip, ES_REG_DAC1_COUNT,
                  (ES1371_DMA_PERIOD_BYTES / ES1371_DMA_FRAME_BYTES) - 1U);
    chip->control &= ~ES_CONTROL_DAC1_ENABLE;
    es1371_write(chip, ES_REG_CONTROL, chip->control);
    chip->dma_configured = 1;
    chip->dma_running = 0;
    /* VMware can expose a non-zero current-count field immediately after
     * FRAME/SIZE are programmed.  Anchor the software producer to that
     * value instead of assuming the ring starts at byte zero. */
    cursor = es1371_dma_cursor(chip);
    chip->dma_last_cursor = cursor;
    chip->dma_write = 0;
    chip->queued_bytes = 0;
    chip->leading_silence_bytes = 0;
    chip->producer_initialized = 0;
    chip->cursor_reported = 0;
    chip->nonzero_reported = 0;
    chip->nonzero_range_start = 0;
    chip->nonzero_range_end = 0;
    chip->nonzero_range_pending = 0;
    chip->nonzero_checksum = 0;
    chip->cursor_probe_pending = 0;
    chip->cursor_progress_baseline = 0;
    chip->cursor_progress_samples = 0;
    chip->cursor_progress_reported = 0;
    chip->diagnostics_reported = 0;
    pr_info("[driver] es1371 DMA ring prepared (loop, period=2048)\n");
    es1371_log_registers(chip);
    return 0;
}

static int es1371_enable_dma(struct es1371_state *chip)
{
    uint32_t cursor;
    if (!chip->dma_configured) {
        return -19;
    }
    if (chip->dma_running) {
        return 0;
    }
    dma_mb();
    chip->control |= ES_CONTROL_DAC1_ENABLE;
    es1371_write(chip, ES_REG_CONTROL, chip->control);
    cursor = es1371_dma_cursor(chip);
    chip->dma_last_cursor = cursor;
    chip->dma_running = 1;
    if (!(es1371_read(chip, ES_REG_CONTROL) & ES_CONTROL_DAC1_ENABLE)) {
        pr_err("[driver] es1371 DAC1 enable rejected\n");
        chip->dma_running = 0;
        return -5;
    }
    pr_info("[driver] es1371 DMA ring started (loop, period=2048)\n");
    return 0;
}

static uint32_t es1371_cursor_delta(uint32_t previous, uint32_t current)
{
    return current >= previous ? current - previous
                               : ES1371_DMA_BYTES - previous + current;
}

static int es1371_cursor_reached(uint32_t previous, uint32_t current,
                                  uint32_t target)
{
    uint32_t delta = es1371_cursor_delta(previous, current);
    uint32_t distance = es1371_cursor_delta(previous, target);
    return delta && distance && distance <= delta;
}

/** @brief Seed a safe silent lead after all submitted PCM has retired.
 * @param cursor Current aligned DMA byte offset, caller holds the I/O lock.
 * @return None. Keeps transport occupancy separate from application backlog.
 */
static void es1371_recover_empty(struct es1371_state *chip, uint32_t cursor)
{
    /* The whole ring was cleared before its first start.  While DMA is live,
     * only clear the lead which will be consumed before the next producer
     * write; this avoids racing a hardware read of a later ring segment. */
    es1371_ring_zero(chip, cursor, ES1371_DMA_LEAD_BYTES);
    dma_mb();
    chip->dma_write = (cursor + ES1371_DMA_LEAD_BYTES) % ES1371_DMA_BYTES;
    chip->queued_bytes = ES1371_DMA_LEAD_BYTES;
    chip->leading_silence_bytes = ES1371_DMA_LEAD_BYTES;
    chip->producer_initialized = 1;
    chip->empty_reported = 0;
    chip->nonzero_range_pending = 0;
}

/** @brief Retire consumed ring bytes without replaying old PCM on later wraps.
 * @param cursor Current aligned hardware byte offset, caller holds the I/O lock.
 * @return None. Clears retired bytes and updates silent lead and PCM occupancy.
 */
static void es1371_update_consumption(struct es1371_state *chip, uint32_t cursor)
{
    uint32_t previous;
    uint32_t delta;
    if (!chip->producer_initialized) {
        chip->dma_last_cursor = cursor;
        es1371_recover_empty(chip, cursor);
        return;
    }
    previous = chip->dma_last_cursor;
    delta = es1371_cursor_delta(previous, cursor);
    chip->dma_last_cursor = cursor;
    if (!delta) {
        return;
    }
    /* Retire only bytes strictly behind the observed cursor.  The engine
     * loops continuously, so freed PCM must become silence before a wrap
     * can replay it after the final drain or close. */
    es1371_ring_zero(chip, previous, delta);
    dma_mb();
    if (delta >= chip->queued_bytes) {
        ++chip->underruns;
        if (!chip->empty_reported) {
            pr_warn("[driver] es1371 DMA underrun; refilling silence\n");
            chip->empty_reported = 1;
        }
        es1371_recover_empty(chip, cursor);
        return;
    }
    chip->queued_bytes -= delta;
    if (delta >= chip->leading_silence_bytes)
        chip->leading_silence_bytes = 0;
    else
        chip->leading_silence_bytes -= delta;
    if (chip->cursor_probe_pending) {
        chip->cursor_progress_samples += delta;
        if (chip->cursor_progress_samples >= ES1371_DMA_BYTES &&
            !chip->cursor_progress_reported) {
            pr_debug("[driver] es1371 DMA cursor remains advancing\n");
            chip->cursor_progress_reported = 1U;
        }
    }
    if (chip->nonzero_range_pending &&
        es1371_cursor_reached(previous, cursor, chip->nonzero_range_end)) {
        pr_debug("[driver] es1371 first nonzero DMA range consumed\n");
        chip->nonzero_range_pending = 0;
    }
}

static int es1371_queue_block(struct es1371_state *chip, const uint8_t *data, uint32_t length)
{
    uint32_t cursor;
    uint32_t free_bytes;
    uint32_t nonzero = 0;
    uint32_t checksum = 0;
    uint32_t write_offset;
    if (!data || !length || length > ES1371_DMA_BYTES / 2U ||
        (length & (ES1371_DMA_FRAME_BYTES - 1U)) || !chip->dma_configured) {
        return -22;
    }
    if (!chip->nonzero_reported) {
        for (uint32_t index = 0; index < length; ++index) {
            nonzero |= data[index];
            checksum = (checksum << 5) - checksum + data[index];
        }
    }
    es1371_ack_dac1_irq(chip);
    cursor = chip->dma_running ? es1371_dma_cursor(chip) : chip->dma_last_cursor;
    if (chip->dma_running) {
        es1371_update_consumption(chip, cursor);
    } else if (!chip->producer_initialized) {
        es1371_recover_empty(chip, cursor);
    }
    free_bytes = (ES1371_DMA_BYTES - ES1371_DMA_GUARD_BYTES) -
                 chip->queued_bytes;
    if (free_bytes < length) {
        ++chip->overruns;
        if (!chip->overrun_reported) {
            pr_warn("[driver] es1371 DMA queue full; short write\n");
            chip->overrun_reported = 1;
        }
        return -11;
    }
    write_offset = chip->dma_write;
    es1371_ring_copy(chip, write_offset, data, length);
    dma_mb();
    chip->dma_write = (chip->dma_write + length) % ES1371_DMA_BYTES;
    chip->queued_bytes += length;
    chip->empty_reported = 0;
    if (nonzero && !chip->nonzero_reported) {
        pr_debug("[driver] es1371 first nonzero PCM buffer queued\n");
        chip->nonzero_reported = 1;
        chip->nonzero_range_start = write_offset;
        chip->nonzero_range_end = (write_offset + length) % ES1371_DMA_BYTES;
        chip->nonzero_range_pending = 1;
        chip->nonzero_checksum = checksum;
    }
    return 0;
}

static int es1371_is_ready(struct es1371_state *chip)
{
    return chip->active != 0;
}

/** @brief Change the codec rate only after the old ring is stopped.
 * @param format Borrowed validated stereo S16_LE format.
 * @return Zero or negative errno; failed STOP retains old DMA and occupancy.
 * Task context under the I/O mutex; no DMA release.
 */
static int es1371_configure(struct pci_playback *playback, unsigned int rate)
{
    struct es1371_state *chip = container_of(playback, struct es1371_state, playback);
    int ret;
    if (!es1371_is_ready(chip) || rate < 8000U ||
        rate > 48000U) {
        return -22;
    }
    mutex_lock(&chip->io_lock);
    ret = es1371_stop(&chip->playback);
    if (ret) { mutex_unlock(&chip->io_lock); return ret; }
    ret = es1371_set_dac1_rate(chip, rate);
    if (ret < 0) {
        mutex_unlock(&chip->io_lock);
        return ret;
    }
    chip->sample_rate = rate;
    chip->channels = 2;
    chip->bits_per_sample = 16;
    mutex_unlock(&chip->io_lock);
    return 0;
}

/** @brief Queue committed stereo frames into the controller-owned DMA ring. */
static int es1371_enqueue(struct pci_playback *playback, const void *data, unsigned int frames)
{
    struct es1371_state *chip = container_of(playback, struct es1371_state, playback);
    uint32_t length = frames * 4;
    const uint8_t *bytes = (const uint8_t *)data;
    uint32_t written = 0;
    if (!es1371_is_ready(chip) || (!data && length) || (length & 3U)) {
        return -22;
    }
    mutex_lock(&chip->io_lock);
    if (!chip->dma_configured) {
        if (es1371_start_dma(chip) < 0) {
            mutex_unlock(&chip->io_lock);
            return -5;
        }
    }
    es1371_ack_dac1_irq(chip);
    if (chip->cursor_probe_pending && !chip->cursor_reported) {
        uint32_t after = es1371_dma_cursor(chip);
        dev_printk(after != chip->cursor_probe_baseline ? KERN_DEBUG : KERN_WARNING,
            &chip->pdev->dev,
            "[driver] es1371 DMA cursor %s\n",
            after != chip->cursor_probe_baseline ? "advancing" : "stalled");
        chip->cursor_reported = 1U;
        chip->cursor_probe_pending = 0U;
    }
    while (written < length) {
        uint32_t chunk = length - written;
        if (chunk > ES1371_DMA_BYTES / 2U) {
            chunk = ES1371_DMA_BYTES / 2U;
        }
        if (es1371_queue_block(chip, bytes + written, chunk) < 0) {
            mutex_unlock(&chip->io_lock);
            return (int)(written / 4);
        }
        written += chunk;
        if (!chip->dma_running && chip->queued_bytes >= ES1371_DMA_LEAD_BYTES) {
            if (es1371_enable_dma(chip) < 0) {
                mutex_unlock(&chip->io_lock);
                return -EIO;
            }
        }
    }
    if (chip->nonzero_reported && !chip->cursor_reported &&
        !chip->cursor_probe_pending) {
        chip->cursor_probe_baseline = chip->dma_last_cursor;
        chip->cursor_progress_baseline = chip->dma_last_cursor;
        chip->cursor_progress_samples = 0;
        chip->cursor_probe_pending = 1U;
    }
    mutex_unlock(&chip->io_lock);
    return (int)(written / 4);
}

/** @brief Read outstanding application frames, excluding device-generated silence. */
static unsigned int es1371_pending(struct pci_playback *playback)
{
    struct es1371_state *chip = container_of(playback, struct es1371_state, playback);
    mutex_lock(&chip->io_lock);
    es1371_ack_dac1_irq(chip);
    if (chip->dma_running) {
        es1371_update_consumption(chip, es1371_dma_cursor(chip));
    }
    unsigned int bytes = chip->queued_bytes - chip->leading_silence_bytes;
    mutex_unlock(&chip->io_lock);
    return (bytes + 3u) / 4u;
}

/** @brief Allocate the persistent 32-bit playback ring before hardware publication.
 * @return Zero or allocation/mapping errno, with any partial run reclaimed.
 * Task initialization only; no DMA engine uses the new run yet.
 */
static int es1371_alloc_dma(struct es1371_state *chip)
{
    chip->dma_buffer = dma_alloc_coherent(&chip->pdev->dev, ES1371_DMA_BYTES,
                                            &chip->dma_addr, GFP_KERNEL);
    return chip->dma_buffer ? 0 : -ENOMEM;
}

static void es1371_free_dma(struct es1371_state *chip)
{
    if (chip->dma_buffer)
        dma_free_coherent(&chip->pdev->dev, ES1371_DMA_BYTES, chip->dma_buffer, chip->dma_addr);
    chip->dma_buffer = NULL;
    chip->dma_addr = 0;
}

/** @brief Probe/reset one AudioPCI controller and allocate its masked playback DMA.
 * @return Zero, -ENODEV if absent, or initialization errno. Partial hardware
 * state remains owned for the binding ledger's fini, with no published users.
 * Task initialization only; no global module lock spans hardware access.
 */
static int es1371_hardware_init(struct es1371_state *chip, struct pci_dev *pdev)
{
    uint16_t command;

    chip->pdev = pdev;
    int ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
    if (ret) return ret;
    ret = pci_enable_device(pdev);
    if (ret) return ret;
    chip->enabled = true;
    if (!(pci_resource_flags(pdev, 0) & IORESOURCE_IO) || pci_resource_len(pdev, 0) < 0x40)
        return -ENODEV;
    ret = pci_request_region(pdev, 0, "snd_ens1371");
    if (ret) return ret;
    chip->regions_requested = true;
    chip->io_port = pci_resource_start(pdev, 0);
    chip->present = 1;
    pci_set_master(pdev);
    if (pci_read_config_word(pdev, PCI_COMMAND, &command) || command == UINT16_MAX ||
        (command & (PCI_COMMAND_IO | PCI_COMMAND_MASTER)) != (PCI_COMMAND_IO | PCI_COMMAND_MASTER))
        return -EIO;

    es1371_write(chip, ES_REG_CONTROL, 0);
    es1371_write(chip, ES_REG_SERIAL, 0);
    es1371_write(chip, ES_REG_LEGACY, 0);
    es1371_write(chip, ES_REG_CONTROL, ES_CONTROL_SYNC_RESET);
    /* Flush the reset write before holding the AC-link warm-reset pulse.
     * The hardware requires at least 20 us; the bounded spin is deliberately
     * longer and avoids depending on a scheduler tick during early boot. */
    (void)es1371_read(chip, ES_REG_CONTROL);
    for (uint32_t i = 0; i < 20000U; ++i) {
        es1371_pause();
    }
    /* ES1371 playback uses the codec clock generated by the normal reset
     * state.  Do not enable the optional joystick gate: VMware's AudioPCI
     * emulation can leave DAC1 halted when that unrelated gate is asserted. */
    chip->control = 0;
    es1371_write(chip, ES_REG_CONTROL, chip->control);
    if (es1371_wait_src(chip, 0) < 0) {
        return -110;
    }
    es1371_write(chip, ES_REG_SRC, ES_SRC_DISABLE);
    for (uint16_t index = 0; index < 0x80U; ++index) {
        if (es1371_src_write(chip, index, 0) < 0) {
            return -110;
        }
    }
    if (es1371_src_write(chip, ES_SRC_DAC1 + ES_SRC_TRUNC_N, 16U << 4) < 0 ||
        es1371_src_write(chip, ES_SRC_DAC1 + ES_SRC_INT_REGS, 16U << 10) < 0 ||
        es1371_src_write(chip, ES_SRC_DAC2 + ES_SRC_TRUNC_N, 16U << 4) < 0 ||
        es1371_src_write(chip, ES_SRC_DAC2 + ES_SRC_INT_REGS, 16U << 10) < 0 ||
        es1371_src_write(chip, ES_SRC_VOLUME_ADC, 1U << 12) < 0 ||
        es1371_src_write(chip, ES_SRC_VOLUME_ADC + 1U, 1U << 12) < 0 ||
        es1371_src_write(chip, ES_SRC_VOLUME_DAC1, 1U << 12) < 0 ||
        es1371_src_write(chip, ES_SRC_VOLUME_DAC1 + 1U, 1U << 12) < 0 ||
        es1371_src_write(chip, ES_SRC_VOLUME_DAC2, 1U << 12) < 0 ||
        es1371_src_write(chip, ES_SRC_VOLUME_DAC2 + 1U, 1U << 12) < 0 ||
        es1371_set_dac1_rate(chip, 48000) < 0 ||
        es1371_wait_src(chip, 0) < 0) {
        return -110;
    }
    es1371_write(chip, ES_REG_SRC, 0);
    if (es1371_codec_initialize(chip) < 0) {
        pr_err("[driver] es1371 codec initialization failed\n");
        return -110;
    }

    int dma_error = es1371_alloc_dma(chip);
    if (dma_error) return dma_error;
    chip->active = 1;
    chip->sample_rate = 48000;
    chip->channels = 2;
    chip->bits_per_sample = 16;
    pr_info("[driver] es1371 ready (PCM DAC1 stereo, nonblocking)\n");
    return 0;
}

static void es1371_release(struct es1371_state *chip)
{
    struct pci_dev *pdev = chip->pdev;
    pci_set_drvdata(pdev, NULL);
    int busy = playback_disconnect(&chip->playback);
    if (chip->present) {
        int err = es1371_stop(&chip->playback);
        pci_clear_master(pdev);
        u16 command;
        if (pci_read_config_word(pdev, PCI_COMMAND, &command) ||
            (command & PCI_COMMAND_MASTER) || !pci_wait_for_pending_transaction(pdev) || busy) {
            pr_err("[es1371] DMA did not quiesce, retaining buffers\n");
            return;
        }
        if (err) pr_warn("[es1371] stopped PCI bus mastering after stream error\n");
    }
    es1371_free_dma(chip);
    if (chip->regions_requested) pci_release_selected_regions(pdev, 1);
    if (chip->enabled) pci_disable_device(pdev);
    kfree(chip);
}

static int es1371_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    (void)id;
    struct es1371_state *chip = kzalloc(sizeof(*chip), GFP_KERNEL);
    if (!chip) return -ENOMEM;
    mutex_init(&chip->io_lock);
    int ret = es1371_hardware_init(chip, pdev);
    if (ret) goto error;
    chip->playback = (struct pci_playback){
        .set_rate = es1371_configure, .enqueue = es1371_enqueue,
        .pending = es1371_pending, .stop = es1371_stop,
        .variable_rate = true,
    };
    ret = playback_register(&chip->playback, pdev, "AudioPCI", "Ensoniq AudioPCI ES1371");
    if (ret) goto error;
    pci_set_drvdata(pdev, chip);
    return 0;
error:
    es1371_release(chip);
    return ret;
}

static void es1371_remove(struct pci_dev *pdev)
{
    es1371_release(pci_get_drvdata(pdev));
}

static struct pci_driver es1371_pci_driver = {
    .name = KBUILD_MODNAME, .id_table = es1371_ids,
    .probe = es1371_probe, .remove = es1371_remove,
};

module_pci_driver(es1371_pci_driver);
MODULE_LICENSE("Apache-2.0");
MODULE_DESCRIPTION("Ensoniq ES1371 AudioPCI");
#ifndef MODULE
MODULE_ALIAS("pci:v00001274d00001371sv*sd*bc*sc*i*");
#endif
