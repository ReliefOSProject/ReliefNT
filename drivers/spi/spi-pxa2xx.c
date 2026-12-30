/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/property.h>
#include "internals.h"
#include "spi-pxa2xx.h"

#define LPSS_CS_CONTROL_SW_MODE BIT(0)
#define LPSS_CS_CONTROL_CS_HIGH BIT(1)
#define LPSS_PRIV_CLOCK_GATE 0x38
#define LPSS_CAPS 0xfc
#define LPSS_CAPS_CS_EN_MASK GENMASK(12, 9)
#define SSP_IRQS (SSCR1_RIE | SSCR1_TIE | SSCR1_TINTE)
#define SSP_ERRORS (SSSR_TINT | SSSR_ROR)

struct lpss_config {
    u16 offset;
    u8 reg_cs_ctrl, rx_threshold, tx_threshold_lo, tx_threshold_hi;
    u8 cs_sel_shift;
    u16 cs_sel_mask;
    bool cs_clk_stays_gated;
};

static const struct lpss_config lpss_platforms[SSP_MAX] = {
    [LPSS_LPT_SSP] = { 0x800, 0x18, 64, 160, 224, 0, 0, false },
    [LPSS_BYT_SSP] = { 0x400, 0x18, 64, 160, 224, 0, 0, false },
    [LPSS_BSW_SSP] = { 0x400, 0x18, 64, 160, 224, 2, BIT(2), false },
    [LPSS_SPT_SSP] = { 0x200, 0x24, 1, 32, 56, 0, 0, false },
    [LPSS_BXT_SSP] = { 0x200, 0x24, 1, 16, 48, 8, GENMASK(9, 8), true },
    [LPSS_CNL_SSP] = { 0x200, 0x24, 1, 32, 56, 8, GENMASK(9, 8), true },
};

static int lpss_ssp_setup(struct driver_data *drv)
{
    struct device *dev = drv->ssp->dev;
    const struct lpss_config *cfg = &lpss_platforms[drv->ssp_type];
    struct platform_device *pdev = to_platform_device(dev);
    struct resource *res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "lpss_priv");
    if (res) {
        if (resource_size(res) < LPSS_CAPS + 4) return -EINVAL;
        drv->lpss_base = devm_ioremap_uc(dev, res->start, resource_size(res));
        if (!drv->lpss_base) return -ENOMEM;
    } else {
        res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
        if (!res || resource_size(res) < cfg->offset + LPSS_CAPS + 4U) return -EINVAL;
        drv->lpss_base = drv->ssp->mmio_base + cfg->offset;
    }
    void __iomem *cs = drv->lpss_base + cfg->reg_cs_ctrl;
    writel(readl(cs) | LPSS_CS_CONTROL_SW_MODE | LPSS_CS_CONTROL_CS_HIGH, cs);
    if (cfg->cs_clk_stays_gated) {
        u32 enabled = (readl(drv->lpss_base + LPSS_CAPS) & LPSS_CAPS_CS_EN_MASK) >> 9;
        drv->controller_info->num_chipselect = __builtin_ctz(~enabled);
    }
    return 0;
}

static void pxa2xx_spi_set_cs(struct spi_device *spi, bool level)
{
    struct driver_data *drv = spi_controller_get_devdata(spi->controller);
    const struct lpss_config *cfg = &lpss_platforms[drv->ssp_type];
    void __iomem *cs = drv->lpss_base + cfg->reg_cs_ctrl;
    u32 value = readl(cs);
    if (cfg->cs_sel_mask && level == !!(spi->mode & SPI_CS_HIGH)) {
        u32 sel = spi_get_chipselect(spi, 0) << cfg->cs_sel_shift;
        if ((value & cfg->cs_sel_mask) != sel) {
            value = (value & ~cfg->cs_sel_mask) | (sel & cfg->cs_sel_mask);
            writel(value, cs);
            ndelay(2000000000UL / spi->controller->max_speed_hz);
        }
    }
    if (level) value |= LPSS_CS_CONTROL_CS_HIGH;
    else value &= ~LPSS_CS_CONTROL_CS_HIGH;
    writel(value, cs);
    if (cfg->cs_clk_stays_gated) {
        void __iomem *gate = drv->lpss_base + LPSS_PRIV_CLOCK_GATE;
        u32 saved = readl(gate);
        writel(saved | GENMASK(1, 0), gate);
        writel(saved, gate);
    }
}

static int pxa2xx_spi_flush(struct ssp_device *ssp)
{
    for (unsigned int retry = 0; retry < 4096; ++retry) {
        u32 status = pxa_ssp_read_reg(ssp, SSSR);
        if (status & SSSR_RNE) (void)pxa_ssp_read_reg(ssp, SSDR);
        else if (!(status & SSSR_BSY)) {
            pxa_ssp_write_reg(ssp, SSSR, SSP_ERRORS);
            return 0;
        } else udelay(1);
    }
    return -EIO;
}

static void int_stop_and_reset(struct driver_data *drv)
{
    struct ssp_device *ssp = drv->ssp;
    pxa_ssp_write_reg(ssp, SSCR1, pxa_ssp_read_reg(ssp, SSCR1) & ~(SSP_IRQS | DEFAULT_DMA_CR1));
    pxa_ssp_write_reg(ssp, SSSR, SSP_ERRORS);
    pxa_ssp_write_reg(ssp, SSTO, 0);
    drv->dma_running = false;
    drv->xfer = NULL;
}

static void dma_complete_locked(struct driver_data *drv, bool error)
{
    if (!drv->dma_running) return;
    error |= !!(pxa_ssp_read_reg(drv->ssp, SSSR) & SSSR_ROR);
    if (error) drv->xfer->error |= SPI_TRANS_FAIL_IO;
    int_stop_and_reset(drv);
    if (error) pxa_ssp_disable(drv->ssp);
    spi_finalize_current_transfer(drv->controller);
}

void pxa2xx_spi_dma_transfer_complete(struct driver_data *drv, bool error)
{
    unsigned long flags;
    spin_lock_irqsave(&drv->lock, flags);
    dma_complete_locked(drv, error);
    spin_unlock_irqrestore(&drv->lock, flags);
}

static irqreturn_t ssp_int(int irq, void *data)
{
    struct driver_data *drv = data;
    struct ssp_device *ssp = drv->ssp;
    unsigned long flags;
    irqreturn_t result = IRQ_NONE;
    (void)irq;
    spin_lock_irqsave(&drv->lock, flags);
    struct spi_transfer *xfer = drv->xfer;
    if (!xfer) goto out;
    u32 cr1 = pxa_ssp_read_reg(ssp, SSCR1);
    u32 mask = SSP_ERRORS | SSSR_RFS;
    if (cr1 & SSCR1_TIE) mask |= SSSR_TFS;
    u32 sr = pxa_ssp_read_reg(ssp, SSSR);
    if (sr == ~0U || !(sr & mask)) goto out;
    if (drv->dma_running) {
        if (sr & SSSR_ROR) {
            dma_complete_locked(drv, true);
            result = IRQ_HANDLED;
        }
        goto out;
    }
    result = IRQ_HANDLED;
    if (sr & SSSR_TINT) pxa_ssp_write_reg(ssp, SSSR, SSSR_TINT);

    /* Drain before filling to leave RX space for each word clocked out.
     * Bound one pass so a shared interrupt never monopolizes the CPU. */
    for (unsigned int budget = 512; budget; --budget) {
        if (sr & SSSR_ROR) {
            xfer->error |= SPI_TRANS_FAIL_IO;
            break;
        }
        if ((sr & SSSR_RNE) && drv->rx_pos < xfer->len) {
            u32 word = pxa_ssp_read_reg(ssp, SSDR);
            if (xfer->rx_buf) memcpy(xfer->rx_buf + drv->rx_pos, &word, drv->n_bytes);
            drv->rx_pos += drv->n_bytes;
            if (drv->rx_pos == xfer->len) break;
        } else if ((sr & SSSR_TNF) && drv->tx_pos < xfer->len) {
            u32 word = 0;
            if (xfer->tx_buf) memcpy(&word, xfer->tx_buf + drv->tx_pos, drv->n_bytes);
            pxa_ssp_write_reg(ssp, SSDR, word);
            drv->tx_pos += drv->n_bytes;
        } else break;
        sr = pxa_ssp_read_reg(ssp, SSSR);
    }
    if (xfer->error || drv->rx_pos == xfer->len) {
        int_stop_and_reset(drv);
        if (xfer->error) pxa_ssp_disable(ssp);
        spi_finalize_current_transfer(drv->controller);
    } else if (drv->tx_pos == xfer->len && (cr1 & SSCR1_TIE)) {
        pxa_ssp_write_reg(ssp, SSCR1, cr1 & ~SSCR1_TIE);
    }
out:
    spin_unlock_irqrestore(&drv->lock, flags);
    return result;
}

static bool pxa2xx_spi_can_dma(struct spi_controller *ctlr, struct spi_device *spi,
                                struct spi_transfer *xfer)
{
    struct driver_data *drv = spi_controller_get_devdata(ctlr);
    (void)spi;
    return drv->controller_info->enable_dma && xfer->len <= MAX_DMA_LEN &&
           xfer->len >= drv->controller_info->dma_burst_size;
}

static size_t pxa2xx_spi_max_dma_transfer_size(struct spi_device *spi)
{
    (void)spi;
    return MAX_DMA_LEN;
}

static int pxa2xx_spi_fw_translate_cs(struct spi_controller *ctlr, unsigned int cs)
{
    struct driver_data *drv = spi_controller_get_devdata(ctlr);
    if (drv->ssp_type == LPSS_BYT_SSP || drv->ssp_type == LPSS_BSW_SSP) return (int)cs - 1;
    return cs;
}

static int pxa2xx_spi_transfer_one(struct spi_controller *ctlr, struct spi_device *spi,
                                   struct spi_transfer *xfer)
{
    struct driver_data *drv = spi_controller_get_devdata(ctlr);
    struct ssp_device *ssp = drv->ssp;
    const struct lpss_config *cfg = &lpss_platforms[drv->ssp_type];
    unsigned int width = xfer->bits_per_word;
    if (!xfer->speed_hz || !xfer->len) return -EINVAL;
    int ret = pxa2xx_spi_flush(ssp);
    if (ret) return ret;
    unsigned int div = 1 + (ctlr->max_speed_hz - 1) / xfer->speed_hz;
    xfer->effective_speed_hz = ctlr->max_speed_hz / div;
    u32 cr0 = SSCR0_SCR(div - 1) | SSCR0_Motorola;
    cr0 |= width > 16 ? SSCR0_EDSS | SSCR0_DataSize(width - 16) : SSCR0_DataSize(width);
    u32 cr1 = 0;
    if (spi->mode & SPI_CPHA) cr1 |= SSCR1_SPH;
    if (spi->mode & SPI_CPOL) cr1 |= SSCR1_SPO;
    if (spi->mode & SPI_LOOP) cr1 |= SSCR1_LBM;

    bool dma = spi_xfer_is_dma_mapped(ctlr, spi, xfer);
    drv->n_bytes = width > 16 ? 4 : width > 8 ? 2 : 1;
    if (dma) {
        ret = pxa2xx_spi_dma_prepare(drv, xfer);
        if (ret) {
            xfer->error |= SPI_TRANS_FAIL_NO_START;
            return ret;
        }
    }
    unsigned long flags;
    spin_lock_irqsave(&drv->lock, flags);
    drv->xfer = xfer;
    drv->tx_pos = drv->rx_pos = 0;
    pxa_ssp_disable(ssp);
    u32 rx = pxa_ssp_read_reg(ssp, SSIRF) & ~GENMASK(7, 0);
    u32 tx = pxa_ssp_read_reg(ssp, SSITF) & ~GENMASK(15, 0);
    pxa_ssp_write_reg(ssp, SSIRF, rx | SSIRF_RxThresh(cfg->rx_threshold));
    pxa_ssp_write_reg(ssp, SSITF, tx | SSITF_TxHiThresh(cfg->tx_threshold_hi) |
                  SSITF_TxLoThresh(cfg->tx_threshold_lo));
    pxa_ssp_write_reg(ssp, SSTO, 1000);
    pxa_ssp_write_reg(ssp, SSCR1, cr1);
    pxa_ssp_write_reg(ssp, SSCR0, cr0);
    if (dma) pxa2xx_spi_dma_start(drv);
    pxa_ssp_enable(ssp);
    pxa_ssp_write_reg(ssp, SSCR1, cr1 | (dma ? DEFAULT_DMA_CR1 : SSP_IRQS));
    spin_unlock_irqrestore(&drv->lock, flags);
    return 1;
}

static void pxa2xx_spi_handle_err(struct spi_controller *ctlr, struct spi_message *msg)
{
    struct driver_data *drv = spi_controller_get_devdata(ctlr);
    unsigned long flags;
    (void)msg;
    spin_lock_irqsave(&drv->lock, flags);
    int_stop_and_reset(drv);
    pxa_ssp_disable(drv->ssp);
    spin_unlock_irqrestore(&drv->lock, flags);
    pxa2xx_spi_dma_stop(drv);
    pxa2xx_spi_flush(drv->ssp);
}

static int pxa2xx_spi_unprepare_transfer(struct spi_controller *ctlr)
{
    struct driver_data *drv = spi_controller_get_devdata(ctlr);
    pxa_ssp_disable(drv->ssp);
    return 0;
}

static int pxa2xx_spi_runtime_suspend(struct device *dev)
{
    struct driver_data *drv = dev_get_drvdata(dev);
    clk_disable_unprepare(drv->ssp->clk);
    return 0;
}

static int pxa2xx_spi_runtime_resume(struct device *dev)
{
    struct driver_data *drv = dev_get_drvdata(dev);
    return clk_prepare_enable(drv->ssp->clk);
}

const struct dev_pm_ops pxa2xx_spi_pm_ops = {
    RUNTIME_PM_OPS(pxa2xx_spi_runtime_suspend, pxa2xx_spi_runtime_resume, NULL)
};

int pxa2xx_spi_probe(struct device *dev, struct ssp_device *ssp,
                     struct pxa2xx_spi_controller *info)
{
    if (ssp->type < LPSS_LPT_SSP || ssp->type >= SSP_MAX || info->is_target)
        return -EOPNOTSUPP;
    struct spi_controller *ctlr = devm_spi_alloc_host(dev, sizeof(struct driver_data));
    if (!ctlr) return -ENOMEM;
    struct driver_data *drv = spi_controller_get_devdata(ctlr);
    drv->controller = ctlr;
    drv->ssp = ssp;
    drv->ssp_type = ssp->type;
    drv->controller_info = info;
    spin_lock_init(&drv->lock);
    device_set_node(&ctlr->dev, dev_fwnode(dev));
    ctlr->bus_num = ssp->port_id;
    ctlr->flags = SPI_CONTROLLER_MUST_TX | SPI_CONTROLLER_MUST_RX;
    ctlr->dma_alignment = DMA_ALIGNMENT;
    ctlr->fw_translate_cs = pxa2xx_spi_fw_translate_cs;
    ctlr->mode_bits = SPI_CPOL | SPI_CPHA | SPI_CS_HIGH | SPI_LOOP;
    ctlr->bits_per_word_mask = SPI_BPW_RANGE_MASK(4, 32);
    ctlr->transfer_one = pxa2xx_spi_transfer_one;
    ctlr->set_cs = pxa2xx_spi_set_cs;
    ctlr->handle_err = pxa2xx_spi_handle_err;
    ctlr->unprepare_transfer_hardware = pxa2xx_spi_unprepare_transfer;
    ctlr->auto_runtime_pm = true;
    ctlr->use_gpio_descriptors = true;
    int ret = devm_request_irq(dev, ssp->irq, ssp_int, IRQF_SHARED, dev_name(dev), drv);
    if (ret) return ret;
    ret = clk_prepare_enable(ssp->clk);
    if (ret) return ret;
    ctlr->max_speed_hz = clk_get_rate(ssp->clk);
    if (!ctlr->max_speed_hz) {
        ret = -EINVAL;
        goto disable;
    }
    ctlr->min_speed_hz = 1 + (ctlr->max_speed_hz - 1) / 4096;
    pxa_ssp_disable(ssp);
    pxa_ssp_write_reg(ssp, SSCR1, 0);
    pxa_ssp_write_reg(ssp, SSCR0, SSCR0_DataSize(8) | SSCR0_SCR(2));
    pxa_ssp_write_reg(ssp, SSPSP, 0);
    ret = lpss_ssp_setup(drv);
    if (ret) goto disable;
    if (info->enable_dma) {
        if (pxa2xx_spi_dma_setup(drv)) info->enable_dma = false;
        else {
            ctlr->can_dma = pxa2xx_spi_can_dma;
            ctlr->max_dma_len = MAX_DMA_LEN;
            ctlr->max_transfer_size = pxa2xx_spi_max_dma_transfer_size;
        }
    }
    ctlr->num_chipselect = info->num_chipselect;
    dev_set_drvdata(dev, drv);
    ret = pm_runtime_set_active(dev);
    if (ret) goto disable;
    pm_runtime_set_autosuspend_delay(dev, 50);
    pm_runtime_use_autosuspend(dev);
    pm_runtime_enable(dev);
    ret = spi_register_controller(ctlr);
    if (!ret) return 0;
    pm_runtime_get_sync(dev);
    pm_runtime_disable(dev);
    pm_runtime_dont_use_autosuspend(dev);
    pm_runtime_put_noidle(dev);
disable:
    pxa2xx_spi_dma_release(drv);
    clk_disable_unprepare(ssp->clk);
    return ret;
}

void pxa2xx_spi_remove(struct device *dev)
{
    struct driver_data *drv = dev_get_drvdata(dev);
    pm_runtime_get_sync(dev);
    spi_unregister_controller(drv->controller);
    pxa2xx_spi_dma_release(drv);
    pm_runtime_disable(dev);
    pm_runtime_dont_use_autosuspend(dev);
    pm_runtime_put_noidle(dev);
    pxa_ssp_disable(drv->ssp);
    clk_disable_unprepare(drv->ssp->clk);
}
