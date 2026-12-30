/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/acpi.h>
#include <linux/compiler.h>
#include <linux/delay.h>
#include <linux/export.h>
#include <linux/gpio/consumer.h>
#include <linux/jiffies.h>
#include <linux/pm_runtime.h>
#include "internals.h"

#define SPI_COUNT(spi, member, n) do { \
    SPI_STATISTICS_ADD_TO_FIELD((spi)->controller->pcpu_statistics, member, n); \
    SPI_STATISTICS_ADD_TO_FIELD((spi)->pcpu_statistics, member, n); \
} while (0)
#define SPI_MULTI_TX (SPI_TX_DUAL | SPI_TX_QUAD | SPI_TX_OCTAL)
#define SPI_MULTI_RX (SPI_RX_DUAL | SPI_RX_QUAD | SPI_RX_OCTAL)

int spi_delay_to_ns(struct spi_delay *delay, struct spi_transfer *xfer)
{
    if (!delay->value) return 0;
    switch (delay->unit) {
    case SPI_DELAY_UNIT_USECS: return delay->value * 1000;
    case SPI_DELAY_UNIT_NSECS: return delay->value;
    case SPI_DELAY_UNIT_SCK: {
        if (!xfer) return -EINVAL;
        u32 hz = xfer->effective_speed_hz ? xfer->effective_speed_hz : xfer->speed_hz / 2;
        if (!hz) return -EINVAL;
        u64 ns = ((1000000000ULL + hz - 1) / hz) * delay->value;
        return ns > __INT_MAX__ ? -ERANGE : (int)ns;
    }
    default: return -EINVAL;
    }
}
EXPORT_SYMBOL_GPL(spi_delay_to_ns);

int spi_delay_exec(struct spi_delay *delay, struct spi_transfer *xfer)
{
    int ns = spi_delay_to_ns(delay, xfer);
    if (ns <= 0) return ns;
    if (ns <= 1000) ndelay(ns);
    else if (ns <= 10000) udelay((ns + 999U) / 1000);
    else {
        unsigned int us = (ns + 999U) / 1000;
        usleep_range(us, us + (us + 9) / 10);
    }
    return 0;
}
EXPORT_SYMBOL_GPL(spi_delay_exec);

void spi_transfer_cs_change_delay_exec(struct spi_message *msg, struct spi_transfer *xfer)
{
    (void)msg;
    struct spi_delay *delay = &xfer->cs_change_delay;
    if ((!delay->value && delay->unit == SPI_DELAY_UNIT_USECS) || spi_delay_exec(delay, xfer))
        udelay(10);
}
EXPORT_SYMBOL_GPL(spi_transfer_cs_change_delay_exec);

static void spi_set_cs(struct spi_device *spi, bool active, bool force)
{
    struct spi_controller *ctlr = spi->controller;
    bool high = !!(spi->mode & SPI_CS_HIGH);
    bool same = ctlr->last_cs_mode_high == high && ctlr->last_cs_index_mask == spi->cs_index_mask;
    for (unsigned int i = 0; i < SPI_CS_CNT_MAX; ++i) {
        int cs = active && (spi->cs_index_mask & BIT(i)) ? spi_get_chipselect(spi, i) : -1;
        if ((u8)ctlr->last_cs[i] != (u8)cs) same = false;
        ctlr->last_cs[i] = cs;
    }
    if (same && !force) return;
    ctlr->last_cs_mode_high = high;
    ctlr->last_cs_index_mask = spi->cs_index_mask;
    bool gpio = spi_is_csgpiod(spi);
    bool delay = gpio || !ctlr->set_cs_timing;
    if (!active && delay) spi_delay_exec(&spi->cs_hold, NULL);
    bool level = high == active;
    if (gpio && !(spi->mode & SPI_NO_CS)) {
        for (unsigned int i = 0; i < SPI_CS_CNT_MAX; ++i) {
            if (!(spi->cs_index_mask & BIT(i)) || !spi->cs_gpiod[i]) continue;
            bool value = ACPI_COMPANION(&spi->dev) ? level : active;
            gpiod_set_value_cansleep(spi->cs_gpiod[i], value);
        }
    }
    if (ctlr->set_cs && (!gpio || (ctlr->flags & SPI_CONTROLLER_GPIO_SS))) ctlr->set_cs(spi, level);
    if (delay) spi_delay_exec(active ? &spi->cs_setup : &spi->cs_inactive, NULL);
}

static int runtime_get(struct spi_controller *ctlr)
{
    if (!ctlr->auto_runtime_pm) return 0;
    return pm_runtime_resume_and_get(ctlr->dev.parent);
}

static void runtime_put(struct spi_controller *ctlr)
{
    if (ctlr->auto_runtime_pm) {
        pm_runtime_mark_last_busy(ctlr->dev.parent);
        pm_runtime_put_autosuspend(ctlr->dev.parent);
    }
}

static bool more_than_one(u32 bits) { return bits & (bits - 1); }
static bool bpw_valid(struct spi_controller *ctlr, u8 bpw)
{
    return bpw && (!ctlr->bits_per_word_mask ||
                   (bpw <= 32 && (ctlr->bits_per_word_mask & SPI_BPW_MASK(bpw))));
}

/** @brief Validate the electrical mode and program an idle bus with CS inactive. */
int spi_setup(struct spi_device *spi)
{
    struct spi_controller *ctlr = spi->controller;
    u32 mode = spi->mode;
    if (more_than_one(mode & (SPI_TX_DUAL | SPI_TX_QUAD | SPI_NO_TX)) ||
        more_than_one(mode & (SPI_RX_DUAL | SPI_RX_QUAD | SPI_NO_RX)) ||
        more_than_one(mode & (SPI_MOSI_IDLE_HIGH | SPI_MOSI_IDLE_LOW)) ||
        ((mode & SPI_3WIRE) && (mode & (SPI_MULTI_TX | SPI_MULTI_RX)))) return -EINVAL;
    u32 unsupported = mode & ~(ctlr->mode_bits | SPI_CS_WORD | SPI_NO_TX | SPI_NO_RX);
    if (unsupported & ~(SPI_MULTI_TX | SPI_MULTI_RX)) return -EINVAL;
    spi->mode &= ~unsupported;
    if (!spi->bits_per_word) spi->bits_per_word = 8;
    if (!bpw_valid(ctlr, spi->bits_per_word)) return -EINVAL;
    if (ctlr->max_speed_hz && (!spi->max_speed_hz || spi->max_speed_hz > ctlr->max_speed_hz))
        spi->max_speed_hz = ctlr->max_speed_hz;
    mutex_lock(&ctlr->io_mutex);
    int ret = runtime_get(ctlr);
    if (!ret) {
        if (ctlr->setup) ret = ctlr->setup(spi);
        if (!ret && ctlr->set_cs_timing && !spi_get_csgpiod(spi, 0)) ret = ctlr->set_cs_timing(spi);
        spi_set_cs(spi, false, true);
        runtime_put(ctlr);
    }
    mutex_unlock(&ctlr->io_mutex);
    return ret;
}
EXPORT_SYMBOL_GPL(spi_setup);

static bool nbits_valid(u8 bits, u32 mode, bool tx)
{
    if (mode & (tx ? SPI_NO_TX : SPI_NO_RX)) return false;
    u32 dual = tx ? SPI_TX_DUAL : SPI_RX_DUAL, quad = tx ? SPI_TX_QUAD : SPI_RX_QUAD;
    switch (bits) {
    case SPI_NBITS_SINGLE: return true;
    case SPI_NBITS_DUAL: return mode & (dual | quad);
    case SPI_NBITS_QUAD: return mode & quad;
    case SPI_NBITS_OCTAL: return mode & (tx ? SPI_TX_OCTAL : SPI_RX_OCTAL);
    default: return false;
    }
}

static int validate_message(struct spi_device *spi, struct spi_message *msg)
{
    struct spi_controller *ctlr = spi->controller;
    if (list_empty(&msg->transfers)) return -EINVAL;
    bool half = (ctlr->flags & SPI_CONTROLLER_HALF_DUPLEX) || (spi->mode & SPI_3WIRE);
    msg->frame_length = 0;
    msg->spi = spi;
    struct spi_transfer *t;
    list_for_each_entry(t, &msg->transfers, transfer_list) {
        if ((half && t->tx_buf && t->rx_buf) ||
            ((ctlr->flags & SPI_CONTROLLER_NO_TX) && t->tx_buf) ||
            ((ctlr->flags & SPI_CONTROLLER_NO_RX) && t->rx_buf)) return -EINVAL;
        if (t->len > ~0U - msg->frame_length) return -EMSGSIZE;
        msg->frame_length += t->len;
        t->effective_speed_hz = 0;
        if (!t->bits_per_word) t->bits_per_word = spi->bits_per_word;
        if (!bpw_valid(ctlr, t->bits_per_word)) return -EINVAL;
        unsigned int word = t->bits_per_word > 16 ? 4 : t->bits_per_word > 8 ? 2 : 1;
        if (t->len % word) return -EINVAL;
        if (!t->speed_hz) t->speed_hz = spi->max_speed_hz;
        if (ctlr->max_speed_hz && t->speed_hz > ctlr->max_speed_hz) t->speed_hz = ctlr->max_speed_hz;
        if (t->speed_hz && t->speed_hz < ctlr->min_speed_hz) return -EINVAL;
        if (t->tx_buf && !t->tx_nbits) t->tx_nbits = SPI_NBITS_SINGLE;
        if (t->rx_buf && !t->rx_nbits) t->rx_nbits = SPI_NBITS_SINGLE;
        if ((t->tx_buf && !nbits_valid(t->tx_nbits, spi->mode, true)) ||
            (t->rx_buf && !nbits_valid(t->rx_nbits, spi->mode, false))) return -EINVAL;
        int min_ns = spi_delay_to_ns(&spi->word_delay, t);
        int ns = spi_delay_to_ns(&t->word_delay, t);
        if (ns < 0 || min_ns < 0) return -EINVAL;
        if (min_ns > ns) t->word_delay = spi->word_delay;
    }
    return 0;
}

static void release_resources(struct spi_message *msg)
{
    while (!list_empty(&msg->resources)) {
        struct spi_res *res = list_last_entry(&msg->resources, struct spi_res, entry);
        list_del(&res->entry);
        if (res->release) res->release(msg->spi->controller, msg, res->data);
        kfree(res);
    }
}

static void undo_split(struct spi_controller *ctlr, struct spi_message *msg, void *data)
{
    struct spi_replaced_transfers *split = data;
    if (split->release) split->release(ctlr, msg, split);
    for (size_t i = 0; i < split->inserted; ++i)
        spi_transfer_del(&split->inserted_transfers[i]);
    list_move(split->replaced_transfers.next, split->replaced_after);
}

/* The original transfer and all buffer ownership remain with the submitter.
 * Unwind replacements in reverse order, including nested controller splits. */
static int split_one(struct spi_message *msg, struct spi_transfer *t, size_t limit)
{
    if (!limit) return -EINVAL;
    size_t count = 1 + (t->len - 1) / limit;
    struct spi_res *res = kzalloc(sizeof(*res) + sizeof(struct spi_replaced_transfers) +
                                  count * sizeof(*t), GFP_KERNEL);
    if (!res) return -ENOMEM;
    res->release = undo_split;
    list_add_tail(&res->entry, &msg->resources);
    struct spi_replaced_transfers *split = (void *)res->data;
    split->inserted = count;
    split->replaced_after = t->transfer_list.prev;
    INIT_LIST_HEAD(&split->replaced_transfers);
    list_move(&t->transfer_list, &split->replaced_transfers);
    struct list_head *prev = split->replaced_after;
    for (size_t i = 0; i < count; ++i) {
        struct spi_transfer *chunk = &split->inserted_transfers[i];
        size_t offset = i * limit;
        *chunk = *t;
        chunk->len = t->len - offset;
        if (chunk->len > limit) {
            chunk->len = limit;
            chunk->delay.value = 0;
            chunk->cs_change = 0;
        }
        if (t->tx_buf) chunk->tx_buf = (const u8 *)t->tx_buf + offset;
        if (t->rx_buf) chunk->rx_buf = (u8 *)t->rx_buf + offset;
        if (t->tx_dma) chunk->tx_dma = t->tx_dma + offset;
        if (t->rx_dma) chunk->rx_dma = t->rx_dma + offset;
        list_add(&chunk->transfer_list, prev);
        prev = &chunk->transfer_list;
    }
    SPI_COUNT(msg->spi, transfers_split_maxsize, 1);
    return 0;
}

static int split_transfers(struct spi_message *msg, size_t limit, bool words)
{
    struct spi_transfer *t, *next;
    list_for_each_entry_safe(t, next, &msg->transfers, transfer_list) {
        size_t size = t->bits_per_word > 16 ? 4 : t->bits_per_word > 8 ? 2 : 1;
        if (words && limit > SIZE_MAX / size) continue;
        size_t bytes = words ? size * limit : limit - limit % size;
        if (t->len <= bytes) continue;
        int ret = split_one(msg, t, bytes);
        if (ret) return ret;
    }
    return 0;
}

int spi_split_transfers_maxsize(struct spi_controller *ctlr, struct spi_message *msg, size_t maxsize)
{
    (void)ctlr;
    return split_transfers(msg, maxsize, false);
}
EXPORT_SYMBOL_GPL(spi_split_transfers_maxsize);

int spi_split_transfers_maxwords(struct spi_controller *ctlr, struct spi_message *msg, size_t maxwords)
{
    (void)ctlr;
    return split_transfers(msg, maxwords, true);
}
EXPORT_SYMBOL_GPL(spi_split_transfers_maxwords);

static int optimize_message(struct spi_device *spi, struct spi_message *msg)
{
    struct spi_controller *ctlr = spi->controller;
    int rc = validate_message(spi, msg);
    if (rc) return rc;
    if ((spi->mode & SPI_CS_WORD) && (!(ctlr->mode_bits & SPI_CS_WORD) || spi_is_csgpiod(spi))) {
        rc = spi_split_transfers_maxwords(ctlr, msg, 1);
        struct spi_transfer *t;
        list_for_each_entry(t, &msg->transfers, transfer_list) {
            if (t->transfer_list.next == &msg->transfers) break;
            t->cs_change = 1;
        }
    } else rc = spi_split_transfers_maxsize(ctlr, msg, spi_max_transfer_size(spi));
    if (!rc && ctlr->optimize_message) rc = ctlr->optimize_message(msg);
    if (rc) release_resources(msg);
    else msg->optimized = true;
    return rc;
}

int spi_optimize_message(struct spi_device *spi, struct spi_message *msg)
{
    if (spi->controller->defer_optimize_message) return 0;
    if (msg->pre_optimized) return -EBUSY;
    int ret = optimize_message(spi, msg);
    if (!ret) msg->pre_optimized = true;
    return ret;
}
EXPORT_SYMBOL_GPL(spi_optimize_message);

void spi_unoptimize_message(struct spi_message *msg)
{
    if (!msg->optimized) return;
    if (msg->spi->controller->unoptimize_message)
        msg->spi->controller->unoptimize_message(msg);
    release_resources(msg);
    msg->opt_state = NULL;
    msg->optimized = false;
    msg->pre_optimized = false;
}
EXPORT_SYMBOL_GPL(spi_unoptimize_message);

static void devm_spi_unoptimize(void *data) { spi_unoptimize_message(data); }

int devm_spi_optimize_message(struct device *dev, struct spi_device *spi, struct spi_message *msg)
{
    int err = spi_optimize_message(spi, msg);
    return err ? err : devm_add_action_or_reset(dev, devm_spi_unoptimize, msg);
}
EXPORT_SYMBOL_GPL(devm_spi_optimize_message);

void spi_finalize_current_transfer(struct spi_controller *ctlr)
{
    complete(&ctlr->xfer_completion);
}
EXPORT_SYMBOL_GPL(spi_finalize_current_transfer);

void spi_finalize_current_message(struct spi_controller *ctlr)
{
    WRITE_ONCE(ctlr->cur_msg_incomplete, false);
    complete(&ctlr->cur_msg_completion);
}
EXPORT_SYMBOL_GPL(spi_finalize_current_message);

static int transfer_wait(struct spi_controller *ctlr, struct spi_transfer *t)
{
    if (ctlr->target) return wait_for_completion_interruptible(&ctlr->xfer_completion);
    u32 speed = t->speed_hz ? t->speed_hz : 100000;
    u64 ms = 2 * (8000ULL * t->len / speed) + 200;
    unsigned long timeout = msecs_to_jiffies(ms > ~0U ? ~0U : (u32)ms);
    return wait_for_completion_timeout(&ctlr->xfer_completion, timeout) ? 0 : -ETIMEDOUT;
}

static void count_transfer(struct spi_device *spi, const struct spi_transfer *t)
{
    unsigned int bin = t->len ? 31U - __builtin_clz(t->len) : 0;
    if (bin >= SPI_STATISTICS_HISTO_SIZE) bin = SPI_STATISTICS_HISTO_SIZE - 1;
    SPI_COUNT(spi, transfers, 1);
    SPI_COUNT(spi, transfer_bytes_histo[bin], 1);
    SPI_COUNT(spi, bytes, t->len);
    if (t->rx_buf && t->rx_buf != spi->controller->dummy_rx) SPI_COUNT(spi, bytes_rx, t->len);
    if (t->tx_buf && t->tx_buf != spi->controller->dummy_tx) SPI_COUNT(spi, bytes_tx, t->len);
}

static int spi_transfer_one_message(struct spi_controller *ctlr, struct spi_message *msg)
{
    struct spi_device *spi = msg->spi;
    struct spi_transfer *t = list_first_entry(&msg->transfers, struct spi_transfer, transfer_list);
    bool keep_cs = false;
    int ret = 0;
    spi_set_cs(spi, !t->cs_off, false);
    list_for_each_entry(t, &msg->transfers, transfer_list) {
        count_transfer(spi, t);
        t->error = 0;
        if ((t->rx_buf || t->tx_buf) && t->len) {
retry:
            reinit_completion(&ctlr->xfer_completion);
            spi_dma_sync_for_device(ctlr, t);
            ret = ctlr->transfer_one(ctlr, spi, t);
            if (ret > 0) ret = transfer_wait(ctlr, t);
            spi_dma_sync_for_cpu(ctlr, t);
            if (ret < 0 && (t->error & SPI_TRANS_FAIL_NO_START) &&
                spi_xfer_is_dma_mapped(ctlr, spi, t)) {
                spi_unmap_msg(ctlr, msg);
                ctlr->fallback = true;
                t->error &= ~SPI_TRANS_FAIL_NO_START;
                goto retry;
            }
            if (!ret && (t->error & SPI_TRANS_FAIL_IO)) ret = -EIO;
            if (ret < 0) break;
        }
        if (msg->status != -EINPROGRESS) break;
        ret = spi_transfer_delay_exec(t);
        if (ret) break;
        bool last = spi_transfer_is_last(ctlr, t);
        if (last) keep_cs = t->cs_change;
        else {
            struct spi_transfer *next = list_next_entry(t, transfer_list);
            if (t->cs_change) {
                if (!t->cs_off) spi_set_cs(spi, false, false);
                spi_transfer_cs_change_delay_exec(msg, t);
                if (!next->cs_off) spi_set_cs(spi, true, false);
            } else if (t->cs_off != next->cs_off) spi_set_cs(spi, !next->cs_off, false);
        }
        msg->actual_length += t->len;
    }
    if (ret || !keep_cs) spi_set_cs(spi, false, false);
    if (msg->status == -EINPROGRESS) msg->status = ret;
    if (msg->status && ctlr->handle_err) ctlr->handle_err(ctlr, msg);
    spi_finalize_current_message(ctlr);
    return 0;
}

static int prepare_dummy_buffers(struct spi_controller *ctlr, struct spi_message *msg)
{
    unsigned int tx = 0, rx = 0;
    struct spi_transfer *t;
    if (!(ctlr->flags & (SPI_CONTROLLER_MUST_TX | SPI_CONTROLLER_MUST_RX))) return 0;
    list_for_each_entry(t, &msg->transfers, transfer_list) {
        if ((ctlr->flags & SPI_CONTROLLER_MUST_TX) && !t->tx_buf && t->len > tx) tx = t->len;
        if ((ctlr->flags & SPI_CONTROLLER_MUST_RX) && !t->rx_buf && t->len > rx) rx = t->len;
    }
    if (tx) {
        ctlr->dummy_tx = kzalloc(tx, GFP_KERNEL);
        if (!ctlr->dummy_tx) return -ENOMEM;
    }
    if (rx) {
        ctlr->dummy_rx = kmalloc(rx, GFP_KERNEL);
        if (!ctlr->dummy_rx) {
            kfree(ctlr->dummy_tx);
            ctlr->dummy_tx = NULL;
            return -ENOMEM;
        }
    }
    list_for_each_entry(t, &msg->transfers, transfer_list) {
        if (t->len && !t->tx_buf) t->tx_buf = ctlr->dummy_tx;
        if (t->len && !t->rx_buf) t->rx_buf = ctlr->dummy_rx;
    }
    return 0;
}

static void release_dummy_buffers(struct spi_controller *ctlr, struct spi_message *msg)
{
    if (!ctlr->dummy_tx && !ctlr->dummy_rx) return;
    struct spi_transfer *t;
    list_for_each_entry(t, &msg->transfers, transfer_list) {
        if (t->tx_buf == ctlr->dummy_tx) t->tx_buf = NULL;
        if (t->rx_buf == ctlr->dummy_rx) t->rx_buf = NULL;
    }
    kfree(ctlr->dummy_tx);
    kfree(ctlr->dummy_rx);
    ctlr->dummy_tx = ctlr->dummy_rx = NULL;
}

/* io_mutex owns current-message state. IRQ callbacks signal the completion
 * without taking that mutex, including controllers completing inline. */
static void run_message(struct spi_controller *ctlr, struct spi_message *msg)
{
    ctlr->cur_msg = msg;
    SPI_COUNT(msg->spi, messages, 1);
    int rc = msg->optimized ? 0 : optimize_message(msg->spi, msg);
    if (rc) goto out;
    rc = runtime_get(ctlr);
    if (rc) goto out;
    if (ctlr->prepare_transfer_hardware) {
        rc = ctlr->prepare_transfer_hardware(ctlr);
        if (rc) goto power;
    }
    if (ctlr->prepare_message) {
        rc = ctlr->prepare_message(ctlr, msg);
        if (rc) goto idle;
        msg->prepared = true;
    }
    rc = prepare_dummy_buffers(ctlr, msg);
    if (!rc) rc = spi_map_msg(ctlr, msg);
    if (!rc) {
        reinit_completion(&ctlr->cur_msg_completion);
        ctlr->cur_msg_incomplete = true;
        ctlr->cur_msg_need_completion = true;
        rc = ctlr->transfer_one_message(ctlr, msg);
        if (!rc) wait_for_completion(&ctlr->cur_msg_completion);
        ctlr->cur_msg_need_completion = false;
        spi_unmap_msg(ctlr, msg);
    }
    release_dummy_buffers(ctlr, msg);
    if (msg->prepared && ctlr->unprepare_message) ctlr->unprepare_message(ctlr, msg);
    msg->prepared = false;
idle:
    if (ctlr->unprepare_transfer_hardware) ctlr->unprepare_transfer_hardware(ctlr);
power:
    runtime_put(ctlr);
out:
    ctlr->cur_msg = NULL;
    ctlr->fallback = false;
    if (rc || msg->status == -EINPROGRESS) msg->status = rc;
    if (msg->status == -ETIMEDOUT) SPI_COUNT(msg->spi, timedout, 1);
    else if (msg->status) SPI_COUNT(msg->spi, errors, 1);
    if (!msg->pre_optimized) spi_unoptimize_message(msg);
    msg->state = NULL;
}

struct spi_message *spi_get_next_queued_message(struct spi_controller *ctlr)
{
    unsigned long flags;
    spin_lock_irqsave(&ctlr->queue_lock, flags);
    struct spi_message *msg = list_first_entry_or_null(&ctlr->queue, struct spi_message, queue);
    spin_unlock_irqrestore(&ctlr->queue_lock, flags);
    return msg;
}
EXPORT_SYMBOL_GPL(spi_get_next_queued_message);

static void pump_messages(struct kthread_work *work)
{
    struct spi_controller *ctlr = container_of(work, struct spi_controller, pump_messages);
    for (;;) {
        unsigned long flags;
        spin_lock_irqsave(&ctlr->queue_lock, flags);
        if (ctlr->busy || list_empty(&ctlr->queue)) {
            ctlr->queue_empty = !ctlr->busy && list_empty(&ctlr->queue);
            spin_unlock_irqrestore(&ctlr->queue_lock, flags);
            return;
        }
        struct spi_message *msg = list_first_entry(&ctlr->queue, struct spi_message, queue);
        list_del_init(&msg->queue);
        ctlr->busy = true;
        spin_unlock_irqrestore(&ctlr->queue_lock, flags);
        mutex_lock(&ctlr->io_mutex);
        run_message(ctlr, msg);
        mutex_unlock(&ctlr->io_mutex);
        struct spi_device *spi = msg->spi;
        if (msg->complete) msg->complete(msg->context);
        spi_dev_put(spi);
        spin_lock_irqsave(&ctlr->queue_lock, flags);
        ctlr->busy = false;
        spin_unlock_irqrestore(&ctlr->queue_lock, flags);
    }
}

static int queued_transfer(struct spi_device *spi, struct spi_message *msg)
{
    struct spi_controller *ctlr = spi->controller;
    unsigned long flags;
    spin_lock_irqsave(&ctlr->queue_lock, flags);
    if (!ctlr->running || (ctlr->flags & SPI_CONTROLLER_SUSPENDED)) {
        spin_unlock_irqrestore(&ctlr->queue_lock, flags);
        return -ESHUTDOWN;
    }
    spi_dev_get(spi);
    list_add_tail(&msg->queue, &ctlr->queue);
    ctlr->queue_empty = false;
    if (!ctlr->busy) kthread_queue_work(ctlr->kworker, &ctlr->pump_messages);
    spin_unlock_irqrestore(&ctlr->queue_lock, flags);
    return 0;
}

int spi_controller_initialize_queue(struct spi_controller *ctlr)
{
    if (ctlr->transfer) {
        ctlr->running = true;
        return 0;
    }
    struct kthread_worker *worker = kthread_create_worker(0, "%s", dev_name(&ctlr->dev));
    if (IS_ERR(worker)) return PTR_ERR(worker);
    if (ctlr->rt) sched_set_fifo(worker->task);
    ctlr->kworker = worker;
    kthread_init_work(&ctlr->pump_messages, pump_messages);
    if (!ctlr->transfer_one_message) ctlr->transfer_one_message = spi_transfer_one_message;
    ctlr->transfer = queued_transfer;
    ctlr->queued = ctlr->running = ctlr->queue_empty = true;
    return 0;
}

int spi_controller_suspend(struct spi_controller *ctlr)
{
    unsigned long flags;
    spin_lock_irqsave(&ctlr->queue_lock, flags);
    ctlr->flags |= SPI_CONTROLLER_SUSPENDED;
    ctlr->running = false;
    spin_unlock_irqrestore(&ctlr->queue_lock, flags);
    mutex_lock(&ctlr->bus_lock_mutex);
    if (ctlr->queued) kthread_flush_worker(ctlr->kworker);
    mutex_unlock(&ctlr->bus_lock_mutex);
    return 0;
}
EXPORT_SYMBOL_GPL(spi_controller_suspend);

int spi_controller_resume(struct spi_controller *ctlr)
{
    unsigned long flags;
    spin_lock_irqsave(&ctlr->queue_lock, flags);
    ctlr->flags &= ~SPI_CONTROLLER_SUSPENDED;
    ctlr->running = true;
    spin_unlock_irqrestore(&ctlr->queue_lock, flags);
    return 0;
}
EXPORT_SYMBOL_GPL(spi_controller_resume);

void spi_destroy_queue(struct spi_controller *ctlr)
{
    spi_controller_suspend(ctlr);
    if (ctlr->queued) {
        kthread_destroy_worker(ctlr->kworker);
        ctlr->queued = false;
        ctlr->kworker = NULL;
        ctlr->transfer = NULL;
        if (ctlr->transfer_one_message == spi_transfer_one_message) ctlr->transfer_one_message = NULL;
    }
}

int spi_target_abort(struct spi_device *spi)
{
    struct spi_controller *ctlr = spi->controller;
    return ctlr->target && ctlr->target_abort ? ctlr->target_abort(ctlr) : -EOPNOTSUPP;
}
EXPORT_SYMBOL_GPL(spi_target_abort);

static int prepare_submission(struct spi_device *spi, struct spi_message *msg)
{
    struct spi_controller *ctlr = spi->controller;
    if (!READ_ONCE(ctlr->running)) return -ESHUTDOWN;
    if (msg->pre_optimized && msg->spi != spi) return -EINVAL;
    msg->spi = spi;
    msg->actual_length = 0;
    msg->status = -EINPROGRESS;
    if (!msg->pre_optimized && !ctlr->defer_optimize_message)
        return optimize_message(spi, msg);
    return 0;
}

static int submit_async(struct spi_device *spi, struct spi_message *msg, bool locked)
{
    struct spi_controller *ctlr = spi->controller;
    unsigned long flags;
    spin_lock_irqsave(&ctlr->bus_lock_spinlock, flags);
    int ret;
    if (!locked && ctlr->bus_lock_flag) ret = -EBUSY;
    else if (!ctlr->running) ret = -ESHUTDOWN;
    else {
        SPI_COUNT(spi, spi_async, 1);
        ret = ctlr->transfer(spi, msg);
    }
    spin_unlock_irqrestore(&ctlr->bus_lock_spinlock, flags);
    if (ret && !msg->pre_optimized) spi_unoptimize_message(msg);
    return ret;
}

int spi_async(struct spi_device *spi, struct spi_message *msg)
{
    int ret = prepare_submission(spi, msg);
    return ret ? ret : submit_async(spi, msg, false);
}
EXPORT_SYMBOL_GPL(spi_async);

static void spi_complete(void *context) { complete(context); }

int spi_sync_locked(struct spi_device *spi, struct spi_message *msg)
{
    struct spi_controller *ctlr = spi->controller;
    int ret = prepare_submission(spi, msg);
    if (ret) return ret;
    SPI_COUNT(spi, spi_sync, 1);
    unsigned long flags;
    spin_lock_irqsave(&ctlr->queue_lock, flags);
    bool immediate = ctlr->queued && ctlr->running && ctlr->queue_empty &&
                     !ctlr->busy && !ctlr->must_async;
    if (immediate) {
        ctlr->busy = true;
        ctlr->queue_empty = false;
    }
    spin_unlock_irqrestore(&ctlr->queue_lock, flags);
    if (immediate) {
        SPI_COUNT(spi, spi_sync_immediate, 1);
        mutex_lock(&ctlr->io_mutex);
        run_message(ctlr, msg);
        mutex_unlock(&ctlr->io_mutex);
        spin_lock_irqsave(&ctlr->queue_lock, flags);
        ctlr->busy = false;
        ctlr->queue_empty = list_empty(&ctlr->queue);
        if (!ctlr->queue_empty) kthread_queue_work(ctlr->kworker, &ctlr->pump_messages);
        spin_unlock_irqrestore(&ctlr->queue_lock, flags);
        return msg->status;
    }
    struct completion done;
    init_completion(&done);
    msg->complete = spi_complete;
    msg->context = &done;
    ret = submit_async(spi, msg, true);
    if (!ret) {
        wait_for_completion(&done);
        ret = msg->status;
        if (!ctlr->queued && !msg->pre_optimized) spi_unoptimize_message(msg);
    }
    msg->complete = NULL;
    msg->context = NULL;
    return ret;
}
EXPORT_SYMBOL_GPL(spi_sync_locked);

int spi_sync(struct spi_device *spi, struct spi_message *msg)
{
    mutex_lock(&spi->controller->bus_lock_mutex);
    int ret = spi_sync_locked(spi, msg);
    mutex_unlock(&spi->controller->bus_lock_mutex);
    return ret;
}
EXPORT_SYMBOL_GPL(spi_sync);

int spi_bus_lock(struct spi_controller *ctlr)
{
    unsigned long flags;
    mutex_lock(&ctlr->bus_lock_mutex);
    spin_lock_irqsave(&ctlr->bus_lock_spinlock, flags);
    ctlr->bus_lock_flag = true;
    spin_unlock_irqrestore(&ctlr->bus_lock_spinlock, flags);
    return 0;
}
EXPORT_SYMBOL_GPL(spi_bus_lock);

int spi_bus_unlock(struct spi_controller *ctlr)
{
    unsigned long flags;
    spin_lock_irqsave(&ctlr->bus_lock_spinlock, flags);
    ctlr->bus_lock_flag = false;
    spin_unlock_irqrestore(&ctlr->bus_lock_spinlock, flags);
    mutex_unlock(&ctlr->bus_lock_mutex);
    return 0;
}
EXPORT_SYMBOL_GPL(spi_bus_unlock);

int spi_write_then_read(struct spi_device *spi, const void *tx, unsigned int nt,
                        void *rx, unsigned int nr)
{
    if (!nt && !nr) return -EINVAL;
    u8 *buf = kmalloc((size_t)nt + nr, GFP_KERNEL);
    if (!buf) return -ENOMEM;
    struct spi_transfer xfer[2] = {0};
    unsigned int count = 0;
    if (nt) {
        memcpy(buf, tx, nt);
        xfer[count++] = (struct spi_transfer){ .tx_buf = buf, .len = nt };
    }
    if (nr) xfer[count++] = (struct spi_transfer){ .rx_buf = buf + nt, .len = nr };
    int ret = spi_sync_transfer(spi, xfer, count);
    if (!ret && nr) memcpy(rx, buf + nt, nr);
    kfree(buf);
    return ret;
}
EXPORT_SYMBOL_GPL(spi_write_then_read);
