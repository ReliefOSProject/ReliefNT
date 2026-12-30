/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/dmaengine.h>
#include <linux/vmalloc.h>
#include "internals.h"

static int spi_map_buf_attrs(struct spi_controller *ctlr, struct device *dev,
                             struct sg_table *table, const void *buffer, size_t len,
                             enum dma_data_direction dir, unsigned long attrs)
{
    if (!buffer || !len || len - 1 > UINTPTR_MAX - (uintptr_t)buffer) return -EINVAL;
    size_t segment = dma_get_max_seg_size(dev);
    if (ctlr->max_dma_len && ctlr->max_dma_len < segment) segment = ctlr->max_dma_len;
    bool vm = is_vmalloc_addr(buffer);
    if (vm && segment > PAGE_SIZE) segment = PAGE_SIZE;
    size_t count = 0;
    for (size_t pos = 0; pos < len;) {
        size_t size = len - pos < segment ? len - pos : segment;
        size_t left = PAGE_SIZE - ((uintptr_t)(buffer + pos) & ~PAGE_MASK);
        if (vm && size > left) size = left;
        if (++count > __INT_MAX__) return -EINVAL;
        pos += size;
    }
    int ret = sg_alloc_table(table, count, GFP_KERNEL);
    if (ret) return ret;
    struct scatterlist *sg;
    unsigned int i;
    for_each_sgtable_sg(table, sg, i) {
        size_t size = len < segment ? len : segment;
        if (vm) {
            size_t offset = (uintptr_t)buffer & ~PAGE_MASK;
            if (size > PAGE_SIZE - offset) size = PAGE_SIZE - offset;
            struct page *page = vmalloc_to_page(buffer);
            if (!page) {
                ret = -ENOMEM;
                goto error;
            }
            sg_set_page(sg, page, size, offset);
        } else sg_set_buf(sg, buffer, size);
        buffer += size;
        len -= size;
    }
    ret = dma_map_sgtable(dev, table, dir, attrs);
    if (!ret) return 0;
error:
    sg_free_table(table);
    return ret;
}

int spi_map_buf(struct spi_controller *ctlr, struct device *dev, struct sg_table *table,
                void *buf, size_t len, enum dma_data_direction dir)
{
    return spi_map_buf_attrs(ctlr, dev, table, buf, len, dir, 0);
}

static void spi_unmap_buf_attrs(struct device *dev, struct sg_table *table,
                                enum dma_data_direction dir, unsigned long attrs)
{
    if (!table->orig_nents) return;
    dma_unmap_sgtable(dev, table, dir, attrs);
    sg_free_table(table);
}

void spi_unmap_buf(struct spi_controller *ctlr, struct device *dev, struct sg_table *table,
                   enum dma_data_direction dir)
{
    (void)ctlr;
    spi_unmap_buf_attrs(dev, table, dir, 0);
}

void spi_unmap_msg(struct spi_controller *ctlr, struct spi_message *msg)
{
    struct spi_transfer *xfer;
    list_for_each_entry(xfer, &msg->transfers, transfer_list) {
        if (xfer->rx_sg_mapped) {
            spi_unmap_buf_attrs(ctlr->cur_rx_dma_dev, &xfer->rx_sg, DMA_FROM_DEVICE,
                                DMA_ATTR_SKIP_CPU_SYNC);
            xfer->rx_sg_mapped = false;
        }
        if (xfer->tx_sg_mapped) {
            spi_unmap_buf_attrs(ctlr->cur_tx_dma_dev, &xfer->tx_sg, DMA_TO_DEVICE,
                                DMA_ATTR_SKIP_CPU_SYNC);
            xfer->tx_sg_mapped = false;
        }
    }
    ctlr->cur_tx_dma_dev = ctlr->cur_rx_dma_dev = NULL;
}

int spi_map_msg(struct spi_controller *ctlr, struct spi_message *msg)
{
    if (!ctlr->can_dma) return 0;
    struct device *dev = ctlr->dma_map_dev ?: ctlr->dev.parent;
    ctlr->cur_tx_dma_dev = ctlr->dma_tx ? ctlr->dma_tx->device->dev : dev;
    ctlr->cur_rx_dma_dev = ctlr->dma_rx ? ctlr->dma_rx->device->dev : dev;
    struct spi_transfer *xfer;
    int ret;
    list_for_each_entry(xfer, &msg->transfers, transfer_list) {
        if (!xfer->len || !ctlr->can_dma(ctlr, msg->spi, xfer)) continue;
        if (xfer->tx_buf) {
            ret = spi_map_buf_attrs(ctlr, ctlr->cur_tx_dma_dev, &xfer->tx_sg, xfer->tx_buf,
                                    xfer->len, DMA_TO_DEVICE, DMA_ATTR_SKIP_CPU_SYNC);
            if (ret) goto error;
            xfer->tx_sg_mapped = true;
        }
        if (xfer->rx_buf) {
            ret = spi_map_buf_attrs(ctlr, ctlr->cur_rx_dma_dev, &xfer->rx_sg, xfer->rx_buf,
                                    xfer->len, DMA_FROM_DEVICE, DMA_ATTR_SKIP_CPU_SYNC);
            if (ret) goto error;
            xfer->rx_sg_mapped = true;
        }
    }
    return 0;
error:
    spi_unmap_msg(ctlr, msg);
    return ret;
}

void spi_dma_sync_for_device(struct spi_controller *ctlr, struct spi_transfer *xfer)
{
    if (xfer->tx_sg_mapped)
        dma_sync_sgtable_for_device(ctlr->cur_tx_dma_dev, &xfer->tx_sg, DMA_TO_DEVICE);
    if (xfer->rx_sg_mapped)
        dma_sync_sgtable_for_device(ctlr->cur_rx_dma_dev, &xfer->rx_sg, DMA_FROM_DEVICE);
}

void spi_dma_sync_for_cpu(struct spi_controller *ctlr, struct spi_transfer *xfer)
{
    if (xfer->rx_sg_mapped)
        dma_sync_sgtable_for_cpu(ctlr->cur_rx_dma_dev, &xfer->rx_sg, DMA_FROM_DEVICE);
    if (xfer->tx_sg_mapped)
        dma_sync_sgtable_for_cpu(ctlr->cur_tx_dma_dev, &xfer->tx_sg, DMA_TO_DEVICE);
}
