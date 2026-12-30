/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/tty_flip.h>
#include "8250.h"

static void dma_tx_complete(void *arg)
{
    struct uart_8250_port *up = arg;
    struct uart_8250_dma *dma = up->dma;
    struct uart_port *port = &up->port;
    unsigned long flags;
    uart_port_lock_irqsave(port, &flags);
    if (!dma->tx_running || dmaengine_tx_status(dma->txchan, dma->tx_cookie, NULL) != DMA_COMPLETE)
        goto out;
    dma_sync_single_for_cpu(dmaengine_get_dma_device(dma->txchan), dma->tx_addr,
                            UART_XMIT_SIZE, DMA_TO_DEVICE);
    dma->tx_running = 0;
    uart_xmit_advance(port, dma->tx_size);
    if (kfifo_len(&port->state->port.xmit_fifo) < WAKEUP_CHARS) uart_write_wakeup(port);
    if (serial8250_tx_dma(up) || !dma->tx_running) serial8250_set_THRI(up);
out:
    uart_port_unlock_irqrestore(port, flags);
}

int serial8250_tx_dma(struct uart_8250_port *up)
{
    struct uart_8250_dma *dma = up->dma;
    struct uart_port *port = &up->port;
    struct tty_port *tport = &port->state->port;
    if (port->x_char) {
        if (dma->tx_running) dmaengine_pause(dma->txchan);
        serial_out(up, UART_TX, port->x_char);
        port->x_char = 0;
        port->icount.tx++;
        if (dma->tx_running) dmaengine_resume(dma->txchan);
    }
    if (dma->tx_running || uart_tx_stopped(port) || kfifo_is_empty(&tport->xmit_fifo)) return 0;
    if (dma->prepare_tx_dma) dma->prepare_tx_dma(up);

    struct scatterlist sg[2];
    sg_init_table(sg, 2);
    unsigned int nr = kfifo_dma_out_prepare_mapped(&tport->xmit_fifo, sg, 2,
                                                    UART_XMIT_SIZE, dma->tx_addr);
    dma->tx_size = 0;
    for (unsigned int i = 0; i < nr; ++i) dma->tx_size += sg_dma_len(&sg[i]);
    struct dma_async_tx_descriptor *tx = dmaengine_prep_slave_sg(dma->txchan, sg, nr,
            DMA_MEM_TO_DEV, DMA_CTRL_ACK | DMA_PREP_INTERRUPT);
    if (!tx) goto pio;
    tx->callback = dma_tx_complete;
    tx->callback_param = up;
    dma->tx_cookie = dmaengine_submit(tx);
    if (dma_submit_error(dma->tx_cookie)) goto pio;
    dma->tx_running = 1;
    dma->tx_err = 0;
    dma_sync_single_for_device(dmaengine_get_dma_device(dma->txchan), dma->tx_addr,
                               UART_XMIT_SIZE, DMA_TO_DEVICE);
    dma_async_issue_pending(dma->txchan);
    serial8250_clear_THRI(up);
    return 0;
pio:
    dma->tx_err = 1;
    return -EBUSY;
}

static void serial8250_receive_dma(struct uart_8250_port *up)
{
    struct uart_8250_dma *dma = up->dma;
    struct dma_tx_state state = {};
    enum dma_status status = dmaengine_tx_status(dma->rxchan, dma->rx_cookie, &state);
    if (status == DMA_IN_PROGRESS) return;
    dma->rx_running = 0;
    if (state.residue > dma->rx_size) return;
    size_t bytes = dma->rx_size - state.residue;
    struct tty_port *tport = &up->port.state->port;
    size_t received = tty_insert_flip_string(tport, dma->rx_buf, bytes);
    up->port.icount.rx += bytes;
    up->port.icount.buf_overrun += bytes - received;
    tty_flip_buffer_push(tport);
}

static void dma_rx_complete(void *arg)
{
    struct uart_8250_port *up = arg;
    struct uart_8250_dma *dma = up->dma;
    unsigned long flags;
    uart_port_lock_irqsave(&up->port, &flags);
    if (dma->rx_running) {
        serial8250_receive_dma(up);
        if (!dma->rx_running && (serial_lsr_in(up) & UART_LSR_DR)) dma->rx_dma(up);
    }
    uart_port_unlock_irqrestore(&up->port, flags);
}

int serial8250_rx_dma(struct uart_8250_port *up)
{
    struct uart_8250_dma *dma = up->dma;
    if (dma->rx_running) return 0;
    if (dma->prepare_rx_dma) dma->prepare_rx_dma(up);
    struct dma_async_tx_descriptor *rx = dmaengine_prep_slave_single(dma->rxchan,
            dma->rx_addr, dma->rx_size, DMA_DEV_TO_MEM, DMA_CTRL_ACK | DMA_PREP_INTERRUPT);
    if (!rx) return -EBUSY;
    rx->callback = dma_rx_complete;
    rx->callback_param = up;
    dma->rx_cookie = dmaengine_submit(rx);
    if (dma_submit_error(dma->rx_cookie)) return dma->rx_cookie;
    dma->rx_running = 1;
    dma_async_issue_pending(dma->rxchan);
    return 0;
}

/** @brief Drain bytes already transferred on line status or receive timeout IRQ. */
void serial8250_rx_dma_flush(struct uart_8250_port *up)
{
    struct uart_8250_dma *dma = up->dma;
    if (!dma->rx_running) return;
    dmaengine_pause(dma->rxchan);
    serial8250_receive_dma(up);
    dma->rx_running = 0;
    dmaengine_terminate_async(dma->rxchan);
}
EXPORT_SYMBOL_GPL(serial8250_rx_dma_flush);

static int serial8250_acquire_channel(struct uart_8250_port *up, bool rx)
{
    struct uart_8250_dma *dma = up->dma;
    struct dma_slave_config *cfg = rx ? &dma->rxconf : &dma->txconf;
    struct dma_slave_caps caps;
    dma_cap_mask_t mask;
    dma_cap_zero(mask);
    dma_cap_set(DMA_SLAVE, mask);
    struct dma_chan *chan = dma_request_slave_channel_compat(mask, dma->fn,
            rx ? dma->rx_param : dma->tx_param, up->port.dev, rx ? "rx" : "tx");
    if (!chan) return -ENODEV;
    int ret = dma_get_slave_caps(chan, &caps);
    if (!ret && (!caps.cmd_terminate || (rx && (!caps.cmd_pause ||
                caps.residue_granularity == DMA_RESIDUE_GRANULARITY_DESCRIPTOR)))) ret = -EINVAL;
    if (!ret) ret = dmaengine_slave_config(chan, cfg);
    if (ret) dma_release_channel(chan);
    else if (rx) dma->rxchan = chan;
    else dma->txchan = chan;
    return ret;
}

int serial8250_request_dma(struct uart_8250_port *up)
{
    struct uart_8250_dma *dma = up->dma;
    dma->rxconf.direction = DMA_DEV_TO_MEM;
    dma->rxconf.src_addr_width = DMA_SLAVE_BUSWIDTH_1_BYTE;
    dma->rxconf.src_addr = (dma->rx_dma_addr ?: up->port.mapbase) + UART_RX;
    dma->txconf.direction = DMA_MEM_TO_DEV;
    dma->txconf.dst_addr_width = DMA_SLAVE_BUSWIDTH_1_BYTE;
    dma->txconf.dst_addr = (dma->tx_dma_addr ?: up->port.mapbase) + UART_TX;
    int ret = serial8250_acquire_channel(up, true);
    if (ret) return ret;
    ret = serial8250_acquire_channel(up, false);
    if (ret) goto release_rx;
    struct device *rxdev = dmaengine_get_dma_device(dma->rxchan);
    struct device *txdev = dmaengine_get_dma_device(dma->txchan);
    if (!dma->rx_size) dma->rx_size = PAGE_SIZE;
    dma->rx_buf = dma_alloc_coherent(rxdev, dma->rx_size, &dma->rx_addr, GFP_KERNEL);
    ret = -ENOMEM;
    if (!dma->rx_buf) goto release_tx;
    dma->tx_addr = dma_map_single(txdev, up->port.state->port.xmit_buf, UART_XMIT_SIZE, DMA_TO_DEVICE);
    if (!dma_mapping_error(txdev, dma->tx_addr)) return 0;
    dma_free_coherent(rxdev, dma->rx_size, dma->rx_buf, dma->rx_addr);
    dma->rx_buf = NULL;
release_tx:
    dma_release_channel(dma->txchan);
    dma->txchan = NULL;
release_rx:
    dma_release_channel(dma->rxchan);
    dma->rxchan = NULL;
    return ret;
}
EXPORT_SYMBOL_GPL(serial8250_request_dma);

void serial8250_release_dma(struct uart_8250_port *up)
{
    struct uart_8250_dma *dma = up->dma;
    if (!dma || !dma->rxchan || !dma->txchan) return;
    unsigned long flags;
    uart_port_lock_irqsave(&up->port, &flags);
    dma->tx_running = dma->rx_running = 0;
    uart_port_unlock_irqrestore(&up->port, flags);
    dmaengine_terminate_sync(dma->rxchan);
    dmaengine_terminate_sync(dma->txchan);
    dma_free_coherent(dmaengine_get_dma_device(dma->rxchan), dma->rx_size, dma->rx_buf, dma->rx_addr);
    dma_unmap_single(dmaengine_get_dma_device(dma->txchan), dma->tx_addr, UART_XMIT_SIZE, DMA_TO_DEVICE);
    dma_release_channel(dma->txchan);
    dma_release_channel(dma->rxchan);
    dma->rxchan = dma->txchan = NULL;
    dma->rx_buf = NULL;
}
EXPORT_SYMBOL_GPL(serial8250_release_dma);
