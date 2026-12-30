/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __LINUX_PXA2XX_SSP_H
#define __LINUX_PXA2XX_SSP_H
#include <linux/bits.h>
#include <linux/io.h>
#include <linux/list.h>

/* Synchronous Serial Port register offsets and bit positions. */
#define SSCR0 0x00
#define SSCR1 0x04
#define SSSR  0x08
#define SSITR 0x0c
#define SSDR  0x10
#define SSTO  0x28
#define SSPSP 0x2c
#define SSITF 0x44
#define SSIRF 0x48
#define SSCR0_DSS GENMASK(3, 0)
#define SSCR0_DataSize(n) ((n) - 1)
#define SSCR0_SSE BIT(7)
#define SSCR0_SCR(n) ((n) << 8)
#define SSCR0_EDSS BIT(20)
#define SSCR1_RIE BIT(0)
#define SSCR1_TIE BIT(1)
#define SSCR1_LBM BIT(2)
#define SSCR1_SPO BIT(3)
#define SSCR1_SPH BIT(4)
#define SSCR1_IFS BIT(16)
#define SSCR1_TINTE BIT(19)
#define SSCR1_RSRE BIT(20)
#define SSCR1_TSRE BIT(21)
#define SSCR1_TRAIL BIT(22)
#define SSSR_TNF BIT(2)
#define SSSR_RNE BIT(3)
#define SSSR_BSY BIT(4)
#define SSSR_TFS BIT(5)
#define SSSR_RFS BIT(6)
#define SSSR_ROR BIT(7)
#define SSSR_TINT BIT(19)
#define SSITF_TxHiThresh(n) ((n) - 1)
#define SSITF_TxLoThresh(n) (((n) - 1) << 8)
#define SSIRF_RxThresh(n) ((n) - 1)
#define SSCR0_Motorola (0U << 4)
enum pxa_ssp_type {
    SSP_UNDEFINED, PXA25x_SSP, PXA25x_NSSP, PXA27x_SSP, PXA3xx_SSP,
    PXA168_SSP, PXA910_SSP, CE4100_SSP, MMP2_SSP, MRFLD_SSP, QUARK_X1000_SSP,
    LPSS_LPT_SSP, LPSS_BYT_SSP, LPSS_BSW_SSP, LPSS_SPT_SSP, LPSS_BXT_SSP,
    LPSS_CNL_SSP, SSP_MAX,
};

struct ssp_device {
    struct device *dev;
    struct list_head node;
    struct clk *clk;
    void __iomem *mmio_base;
    unsigned long phys_base;
    const char *label;
    int port_id;
    enum pxa_ssp_type type;
    int use_count, irq;
    struct device_node *of_node;
};
static inline u32 pxa_ssp_read_reg(struct ssp_device *ssp, u32 reg)
{ return readl(ssp->mmio_base + reg); }
static inline void pxa_ssp_write_reg(struct ssp_device *ssp, u32 reg, u32 value)
{ writel(value, ssp->mmio_base + reg); }
static inline void pxa_ssp_enable(struct ssp_device *ssp)
{ pxa_ssp_write_reg(ssp, SSCR0, pxa_ssp_read_reg(ssp, SSCR0) | SSCR0_SSE); }
static inline void pxa_ssp_disable(struct ssp_device *ssp)
{ pxa_ssp_write_reg(ssp, SSCR0, pxa_ssp_read_reg(ssp, SSCR0) & ~SSCR0_SSE); }
#endif
