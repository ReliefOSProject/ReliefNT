/* SPDX-License-Identifier: Apache-2.0 */
#include "spi-pxa2xx.h"

#ifdef CONFIG_DMA_ENGINE
static void pxa2xx_spi_dma_callback(void *data)
{
    pxa2xx_spi_dma_transfer_complete(data, false);
}

static struct dma_async_tx_descriptor *pxa2xx_spi_dma_prepare_one(struct driver_data *drv,
        enum dma_transfer_direction dir, struct spi_transfer *xfer)
{
    struct dma_slave_config config = { .direction = dir };
    struct dma_chan *chan;
    struct sg_table *sgt;
    dma_addr_t data = drv->ssp->phys_base + SSDR;
    if (dir == DMA_DEV_TO_MEM) {
        config.src_addr = data;
        config.src_addr_width = drv->n_bytes;
        config.src_maxburst = drv->controller_info->dma_burst_size;
        chan = drv->controller->dma_rx;
        sgt = &xfer->rx_sg;
    } else {
        config.dst_addr = data;
        config.dst_addr_width = drv->n_bytes;
        config.dst_maxburst = drv->controller_info->dma_burst_size;
        chan = drv->controller->dma_tx;
        sgt = &xfer->tx_sg;
    }
    if (dmaengine_slave_config(chan, &config)) return NULL;
    return dmaengine_prep_slave_sg(chan, sgt->sgl, sgt->nents, dir, DMA_CTRL_ACK | DMA_PREP_INTERRUPT);
}
#endif

int pxa2xx_spi_dma_prepare(struct driver_data *drv, struct spi_transfer *xfer)
{
#ifdef CONFIG_DMA_ENGINE
    struct dma_async_tx_descriptor *tx = pxa2xx_spi_dma_prepare_one(drv, DMA_MEM_TO_DEV, xfer);
    if (!tx) return -EBUSY;
    struct dma_async_tx_descriptor *rx = pxa2xx_spi_dma_prepare_one(drv, DMA_DEV_TO_MEM, xfer);
    if (rx) {
        rx->callback = pxa2xx_spi_dma_callback;
        rx->callback_param = drv;
        if (!dma_submit_error(dmaengine_submit(rx)) && !dma_submit_error(dmaengine_submit(tx)))
            return 0;
    }
    pxa2xx_spi_dma_stop(drv);
    return -EBUSY;
#else
    (void)drv; (void)xfer;
    return -ENODEV;
#endif
}

void pxa2xx_spi_dma_start(struct driver_data *drv)
{
    drv->dma_running = true;
    dma_async_issue_pending(drv->controller->dma_rx);
    dma_async_issue_pending(drv->controller->dma_tx);
}

void pxa2xx_spi_dma_stop(struct driver_data *drv)
{
    struct spi_controller *ctlr = drv->controller;
    if (ctlr->dma_rx) dmaengine_terminate_sync(ctlr->dma_rx);
    if (ctlr->dma_tx) dmaengine_terminate_sync(ctlr->dma_tx);
}

int pxa2xx_spi_dma_setup(struct driver_data *drv)
{
#ifdef CONFIG_DMA_ENGINE
    struct pxa2xx_spi_controller *info = drv->controller_info;
    struct spi_controller *ctlr = drv->controller;
    struct device *dev = drv->ssp->dev;
    dma_cap_mask_t mask;
    dma_cap_zero(mask);
    dma_cap_set(DMA_SLAVE, mask);
    ctlr->dma_tx = dma_request_slave_channel_compat(mask, info->dma_filter, info->tx_param, dev, "tx");
    if (!ctlr->dma_tx) return -ENODEV;
    ctlr->dma_rx = dma_request_slave_channel_compat(mask, info->dma_filter, info->rx_param, dev, "rx");
    if (!ctlr->dma_rx) {
        dma_release_channel(ctlr->dma_tx);
        ctlr->dma_tx = NULL;
        return -ENODEV;
    }
    return 0;
#else
    (void)drv;
    return -ENODEV;
#endif
}

void pxa2xx_spi_dma_release(struct driver_data *drv)
{
#ifdef CONFIG_DMA_ENGINE
    struct spi_controller *ctlr = drv->controller;
    pxa2xx_spi_dma_stop(drv);
    if (ctlr->dma_rx) dma_release_channel(ctlr->dma_rx);
    if (ctlr->dma_tx) dma_release_channel(ctlr->dma_tx);
    ctlr->dma_rx = ctlr->dma_tx = NULL;
#else
    (void)drv;
#endif
}
