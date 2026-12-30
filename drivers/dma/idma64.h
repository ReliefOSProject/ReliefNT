/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _IDMA64_H
#define _IDMA64_H
#include <linux/dmapool.h>
#include <linux/io-64-nonatomic-lo-hi.h>
#include "virt-dma.h"

/* Intel integrated DMA register layout. */
#define IDMA64_NR_CHAN 2
#define IDMA64_CH_LENGTH 0x58
#define IDMA64_CH_SAR 0x00
#define IDMA64_CH_DAR 0x08
#define IDMA64_CH_LLP 0x10
#define IDMA64_CH_CTL_LO 0x18
#define IDMA64_CH_CTL_HI 0x1c
#define IDMA64_CH_CFG_LO 0x40
#define IDMA64_CH_CFG_HI 0x44
#define IDMA64C_CTLL_INT_EN BIT(0)
#define IDMA64C_CTLL_DST_WIDTH(x) ((x) << 1)
#define IDMA64C_CTLL_SRC_WIDTH(x) ((x) << 4)
#define IDMA64C_CTLL_DST_FIX BIT(8)
#define IDMA64C_CTLL_SRC_FIX BIT(10)
#define IDMA64C_CTLL_DST_MSIZE(x) ((x) << 11)
#define IDMA64C_CTLL_SRC_MSIZE(x) ((x) << 14)
#define IDMA64C_CTLL_FC_M2P BIT(20)
#define IDMA64C_CTLL_FC_P2M BIT(21)
#define IDMA64C_CTLL_LLP_D_EN BIT(27)
#define IDMA64C_CTLL_LLP_S_EN BIT(28)
#define IDMA64C_CTLH_BLOCK_TS_MASK GENMASK(16, 0)
#define IDMA64C_CFGL_DST_BURST_ALIGN BIT(0)
#define IDMA64C_CFGL_SRC_BURST_ALIGN BIT(1)
#define IDMA64C_CFGL_CH_SUSP BIT(8)
#define IDMA64C_CFGL_FIFO_EMPTY BIT(9)
#define IDMA64C_CFGL_CH_DRAIN BIT(10)
#define IDMA64C_CFGH_SRC_PER(x) ((x) << 0)
#define IDMA64C_CFGH_DST_PER(x) ((x) << 4)
#define IDMA64_INT_XFER 0x00
#define IDMA64_INT_BLOCK 0x08
#define IDMA64_INT_SRC_TRAN 0x10
#define IDMA64_INT_DST_TRAN 0x18
#define IDMA64_INT_ERROR 0x20
#define IDMA64_RAW(x) (0x2c0 + IDMA64_INT_##x)
#define IDMA64_MASK(x) (0x310 + IDMA64_INT_##x)
#define IDMA64_CLEAR(x) (0x338 + IDMA64_INT_##x)
#define IDMA64_STATUS_INT 0x360
#define IDMA64_CFG 0x398
#define IDMA64_CH_EN 0x3a0
#define IDMA64_CFG_DMA_EN BIT(0)

struct idma64_lli {
    u64 sar, dar, llp;
    u32 ctllo, ctlhi, sstat, dstat;
};
struct idma64_hw_desc {
    struct idma64_lli *lli;
    dma_addr_t llp, phys;
    unsigned int len;
};
struct idma64_desc {
    struct virt_dma_desc vdesc;
    enum dma_transfer_direction direction;
    struct idma64_hw_desc *hw;
    unsigned int ndesc;
    size_t length;
    enum dma_status status;
};
struct idma64_chan {
    struct virt_dma_chan vchan;
    void __iomem *regs;
    enum dma_transfer_direction direction;
    unsigned int mask;
    struct dma_slave_config config;
    struct dma_pool *pool;
    struct idma64_desc *desc;
};
struct idma64 {
    struct dma_device dma;
    void __iomem *regs;
    unsigned int all_chan_mask;
    struct idma64_chan chan[IDMA64_NR_CHAN];
};
struct idma64_chip {
    struct device *dev, *sysdev;
    int irq;
    void __iomem *regs;
    struct idma64 *idma64;
};

static inline struct idma64 *to_idma64(struct dma_device *dma)
{ return container_of(dma, struct idma64, dma); }
static inline struct idma64_chan *to_idma64_chan(struct dma_chan *chan)
{ return container_of(chan, struct idma64_chan, vchan.chan); }
static inline struct idma64_desc *to_idma64_desc(struct virt_dma_desc *vd)
{ return container_of(vd, struct idma64_desc, vdesc); }
#endif
