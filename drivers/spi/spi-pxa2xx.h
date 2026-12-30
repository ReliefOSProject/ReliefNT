/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SPI_PXA2XX_H
#define SPI_PXA2XX_H
#include <linux/clk.h>
#include <linux/dmaengine.h>
#include <linux/pxa2xx_ssp.h>
#include <linux/spi/spi.h>

#define MAX_DMA_LEN 65536U
#define DMA_ALIGNMENT 8
#define DEFAULT_DMA_CR1 (SSCR1_TSRE | SSCR1_RSRE | SSCR1_TRAIL)
struct pxa2xx_spi_controller {
    u8 num_chipselect, enable_dma, dma_burst_size;
    bool is_target;
    dma_filter_fn dma_filter;
    void *tx_param, *rx_param;
    struct ssp_device ssp;
};

struct driver_data {
    struct spi_controller *controller;
    struct ssp_device *ssp;
    struct pxa2xx_spi_controller *controller_info;
    enum pxa_ssp_type ssp_type;
    void __iomem *lpss_base;
    spinlock_t lock;
    struct spi_transfer *xfer;
    bool dma_running;
    unsigned int n_bytes, tx_pos, rx_pos;
};

int pxa2xx_spi_probe(struct device *dev, struct ssp_device *ssp,
                     struct pxa2xx_spi_controller *info);
void pxa2xx_spi_remove(struct device *dev);
int pxa2xx_spi_dma_setup(struct driver_data *drv);
void pxa2xx_spi_dma_release(struct driver_data *drv);
int pxa2xx_spi_dma_prepare(struct driver_data *drv, struct spi_transfer *xfer);
void pxa2xx_spi_dma_start(struct driver_data *drv);
void pxa2xx_spi_dma_stop(struct driver_data *drv);
void pxa2xx_spi_dma_transfer_complete(struct driver_data *drv, bool error);
extern const struct dev_pm_ops pxa2xx_spi_pm_ops;
#endif
