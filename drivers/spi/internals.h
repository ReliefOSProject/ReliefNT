/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SPI_INTERNALS_H
#define SPI_INTERNALS_H
#include <linux/spi/spi.h>
#include <linux/dma-direction.h>
int spi_map_buf(struct spi_controller *ctlr, struct device *dev, struct sg_table *table,
                void *buf, size_t len, enum dma_data_direction dir);
void spi_unmap_buf(struct spi_controller *ctlr, struct device *dev, struct sg_table *table,
                   enum dma_data_direction dir);
int spi_map_msg(struct spi_controller *ctlr, struct spi_message *msg);
void spi_unmap_msg(struct spi_controller *ctlr, struct spi_message *msg);
void spi_dma_sync_for_device(struct spi_controller *ctlr, struct spi_transfer *xfer);
void spi_dma_sync_for_cpu(struct spi_controller *ctlr, struct spi_transfer *xfer);
static inline bool spi_xfer_is_dma_mapped(struct spi_controller *ctlr, struct spi_device *spi,
                                           struct spi_transfer *xfer)
{
    return (xfer->rx_sg_mapped || xfer->tx_sg_mapped) && ctlr->can_dma &&
           ctlr->can_dma(ctlr, spi, xfer);
}
extern const struct class spi_master_class;
extern const struct attribute_group spi_device_statistics_group;
extern const struct attribute_group spi_controller_statistics_group;
int spi_controller_initialize_queue(struct spi_controller *ctlr);
void spi_destroy_queue(struct spi_controller *ctlr);
#ifdef CONFIG_ACPI
void acpi_register_spi_devices(struct spi_controller *ctlr);
#else
static inline void acpi_register_spi_devices(struct spi_controller *ctlr) { (void)ctlr; }
#endif
#endif
