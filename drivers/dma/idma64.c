/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/delay.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <asm/barrier.h>
#include <asm/processor.h>
#include "idma64.h"

#define IDMA64_BUSWIDTHS (BIT(DMA_SLAVE_BUSWIDTH_1_BYTE) | BIT(DMA_SLAVE_BUSWIDTH_2_BYTES) | \
                          BIT(DMA_SLAVE_BUSWIDTH_4_BYTES))
#define IDMA64_LLP_ENABLE (IDMA64C_CTLL_LLP_D_EN | IDMA64C_CTLL_LLP_S_EN)

/* The high byte selects the channels to update. This register protocol
 * permits simultaneous programming of TX and RX without read/modify/write. */
static void channel_update(struct idma64 *dma, unsigned int reg, u32 mask, bool enabled)
{
    writel((mask << 8) | (enabled ? mask : 0), dma->regs + reg);
}

static void idma64_off(struct idma64 *dma)
{
    writel(0, dma->regs + IDMA64_CFG);
    for (unsigned int reg = IDMA64_MASK(XFER); reg <= IDMA64_MASK(ERROR); reg += 8)
        channel_update(dma, reg, dma->all_chan_mask, false);
    for (int retry = 100; retry && (readl(dma->regs + IDMA64_CFG) & IDMA64_CFG_DMA_EN); retry--)
        cpu_relax();
}

static void idma64_start_transfer(struct idma64_chan *c)
{
    struct idma64 *dma = to_idma64(c->vchan.chan.device);
    struct virt_dma_desc *next = vchan_next_desc(&c->vchan);
    if (!next || !c->regs) return;
    list_del(&next->node);
    c->desc = to_idma64_desc(next);
    c->desc->status = DMA_IN_PROGRESS;
    c->direction = c->desc->direction;
    writel(IDMA64C_CFGL_DST_BURST_ALIGN | IDMA64C_CFGL_SRC_BURST_ALIGN, c->regs + IDMA64_CH_CFG_LO);
    writel(IDMA64C_CFGH_SRC_PER(1) | IDMA64C_CFGH_DST_PER(0), c->regs + IDMA64_CH_CFG_HI);
    channel_update(dma, IDMA64_MASK(XFER), c->mask, true);
    channel_update(dma, IDMA64_MASK(ERROR), c->mask, true);
    writel(IDMA64_CFG_DMA_EN, dma->regs + IDMA64_CFG);

    lo_hi_writeq(0, c->regs + IDMA64_CH_SAR);
    lo_hi_writeq(0, c->regs + IDMA64_CH_DAR);
    writel(IDMA64C_CTLH_BLOCK_TS_MASK, c->regs + IDMA64_CH_CTL_HI);
    writel(IDMA64_LLP_ENABLE, c->regs + IDMA64_CH_CTL_LO);
    dma_wmb();
    lo_hi_writeq(c->desc->hw[0].llp, c->regs + IDMA64_CH_LLP);
    channel_update(dma, IDMA64_CH_EN, c->mask, true);
}

static void idma64_issue_pending(struct dma_chan *chan)
{
    struct idma64_chan *c = to_idma64_chan(chan);
    unsigned long flags;
    spin_lock_irqsave(&c->vchan.lock, flags);
    if (vchan_issue_pending(&c->vchan) && !c->desc) idma64_start_transfer(c);
    spin_unlock_irqrestore(&c->vchan.lock, flags);
}

static irqreturn_t idma64_irq(int irq, void *data)
{
    struct idma64 *dma = data;
    (void)irq;
    u32 summary = readl(dma->regs + IDMA64_STATUS_INT);
    if (!summary || summary == ~0U) return IRQ_NONE;
    u32 xfer = readl(dma->regs + IDMA64_RAW(XFER));
    u32 error = readl(dma->regs + IDMA64_RAW(ERROR));
    for (unsigned int i = 0; i < IDMA64_NR_CHAN; ++i) {
        struct idma64_chan *c = &dma->chan[i];
        if (!((xfer | error) & c->mask)) continue;
        spin_lock(&c->vchan.lock);
        if (xfer & c->mask) writel(c->mask, dma->regs + IDMA64_CLEAR(XFER));
        if (error & c->mask) writel(c->mask, dma->regs + IDMA64_CLEAR(ERROR));
        struct idma64_desc *desc = c->desc;
        if (desc && (error & c->mask)) {
            desc->status = DMA_ERROR;
        } else if (desc) {
            c->desc = NULL;
            desc->status = DMA_COMPLETE;
            this_cpu_ptr(c->vchan.chan.local)->bytes_transferred += desc->length;
            vchan_cookie_complete(&desc->vdesc);
            idma64_start_transfer(c);
        }
        if (!c->desc || (error & c->mask)) channel_update(dma, IDMA64_CH_EN, c->mask, false);
        spin_unlock(&c->vchan.lock);
    }
    return IRQ_HANDLED;
}

static void idma64_vdesc_free(struct virt_dma_desc *vd)
{
    struct idma64_chan *c = to_idma64_chan(vd->tx.chan);
    struct idma64_desc *desc = to_idma64_desc(vd);
    for (unsigned int i = 0; i < desc->ndesc; ++i)
        dma_pool_free(c->pool, desc->hw[i].lli, desc->hw[i].llp);
    kfree(desc->hw);
    kfree(desc);
}

static int idma64_slave_config(struct dma_chan *chan, struct dma_slave_config *config)
{
    struct idma64_chan *c = to_idma64_chan(chan);
    if (!config || config->src_maxburst > 128 || config->dst_maxburst > 128) return -EINVAL;
    c->config = *config;
    c->config.src_maxburst = 31 - __builtin_clz(config->src_maxburst ?: 1U);
    c->config.dst_maxburst = 31 - __builtin_clz(config->dst_maxburst ?: 1U);
    return 0;
}

static void idma64_hw_desc_fill(struct idma64_hw_desc *hw, struct dma_slave_config *cfg,
                                enum dma_transfer_direction dir)
{
    struct idma64_lli *lli = hw->lli;
    unsigned int memory_width = __builtin_ctzll(hw->phys | hw->len | 4);
    u32 control = IDMA64C_CTLL_SRC_MSIZE(cfg->src_maxburst) |
                  IDMA64C_CTLL_DST_MSIZE(cfg->dst_maxburst);
    if (dir == DMA_MEM_TO_DEV) {
        lli->sar = hw->phys;
        lli->dar = cfg->dst_addr;
        control |= IDMA64C_CTLL_DST_FIX | IDMA64C_CTLL_FC_M2P |
                   IDMA64C_CTLL_SRC_WIDTH(memory_width) |
                   IDMA64C_CTLL_DST_WIDTH(__builtin_ctz(cfg->dst_addr_width));
    } else {
        lli->sar = cfg->src_addr;
        lli->dar = hw->phys;
        control |= IDMA64C_CTLL_SRC_FIX | IDMA64C_CTLL_FC_P2M |
                   IDMA64C_CTLL_SRC_WIDTH(__builtin_ctz(cfg->src_addr_width)) |
                   IDMA64C_CTLL_DST_WIDTH(memory_width);
    }
    lli->ctllo = control | IDMA64C_CTLL_INT_EN;
    lli->ctlhi = hw->len;
}

static struct dma_async_tx_descriptor *idma64_prep_slave_sg(struct dma_chan *chan,
        struct scatterlist *sgl, unsigned int count, enum dma_transfer_direction dir,
        unsigned long flags, void *context)
{
    struct idma64_chan *c = to_idma64_chan(chan);
    (void)context;
    if (!count || !sgl || !c->pool || (dir != DMA_MEM_TO_DEV && dir != DMA_DEV_TO_MEM)) return NULL;
    unsigned int width = dir == DMA_MEM_TO_DEV ? c->config.dst_addr_width : c->config.src_addr_width;
    if (width != 1 && width != 2 && width != 4) return NULL;
    struct idma64_desc *desc = kzalloc(sizeof(*desc), GFP_NOWAIT);
    if (!desc) return NULL;
    desc->vdesc.tx.chan = chan;
    desc->direction = dir;
    desc->hw = kcalloc(count, sizeof(*desc->hw), GFP_NOWAIT);
    if (!desc->hw) goto fail;
    struct scatterlist *sg;
    unsigned int i;
    for_each_sg(sgl, sg, count, i) {
        struct idma64_hw_desc *hw = &desc->hw[i];
        hw->phys = sg_dma_address(sg);
        hw->len = sg_dma_len(sg);
        if (!hw->len || hw->len > IDMA64C_CTLH_BLOCK_TS_MASK) goto fail;
        hw->lli = dma_pool_zalloc(c->pool, GFP_NOWAIT, &hw->llp);
        if (!hw->lli) goto fail;
        desc->ndesc++;
        desc->length += hw->len;
        idma64_hw_desc_fill(hw, &c->config, dir);
        if (i) {
            struct idma64_lli *prev = desc->hw[i - 1].lli;
            prev->llp = hw->llp;
            prev->ctllo = (prev->ctllo & ~IDMA64C_CTLL_INT_EN) | IDMA64_LLP_ENABLE;
        }
    }
    return vchan_tx_prep(&c->vchan, &desc->vdesc, flags);
fail:
    idma64_vdesc_free(&desc->vdesc);
    return NULL;
}

static size_t idma64_active_desc_size(struct idma64_chan *c)
{
    struct idma64_desc *desc = c->desc;
    if (!c->regs) return desc->length;
    dma_addr_t next = lo_hi_readq(c->regs + IDMA64_CH_LLP);
    unsigned int done = readl(c->regs + IDMA64_CH_CTL_HI) & IDMA64C_CTLH_BLOCK_TS_MASK;
    if (next == desc->hw[0].llp) return desc->length;
    size_t left = desc->length;
    for (unsigned int i = 0; i < desc->ndesc; ++i) {
        struct idma64_hw_desc *hw = &desc->hw[i];
        if (hw->lli->llp == next) return done <= hw->len ? left - done : left;
        left -= hw->len;
    }
    return desc->length;
}

static enum dma_status idma64_tx_status(struct dma_chan *chan, dma_cookie_t cookie,
                                        struct dma_tx_state *state)
{
    struct idma64_chan *c = to_idma64_chan(chan);
    unsigned long flags;
    spin_lock_irqsave(&c->vchan.lock, flags);
    enum dma_status status = dma_cookie_status(chan, cookie, state);
    if (status == DMA_IN_PROGRESS) {
        if (c->desc && c->desc->vdesc.tx.cookie == cookie) {
            status = c->desc->status;
            if (state) dma_set_residue(state, idma64_active_desc_size(c));
        } else {
            struct virt_dma_desc *vd = vchan_find_desc(&c->vchan, cookie);
            if (vd) dma_set_residue(state, to_idma64_desc(vd)->length);
        }
    }
    spin_unlock_irqrestore(&c->vchan.lock, flags);
    return status;
}

static void idma64_chan_deactivate(struct idma64_chan *c, bool drain)
{
    void __iomem *reg = c->regs + IDMA64_CH_CFG_LO;
    u32 config = readl(reg) | IDMA64C_CFGL_CH_SUSP;
    if (drain) config |= IDMA64C_CFGL_CH_DRAIN;
    else config &= ~IDMA64C_CFGL_CH_DRAIN;
    writel(config, reg);
    for (int retry = 0; retry < 100; ++retry) {
        if (readl(reg) & IDMA64C_CFGL_FIFO_EMPTY) return;
        udelay(1);
    }
}

static int idma64_pause(struct dma_chan *chan)
{
    struct idma64_chan *c = to_idma64_chan(chan);
    unsigned long flags;
    spin_lock_irqsave(&c->vchan.lock, flags);
    if (c->regs && c->desc && c->desc->status == DMA_IN_PROGRESS) {
        idma64_chan_deactivate(c, false);
        c->desc->status = DMA_PAUSED;
    }
    spin_unlock_irqrestore(&c->vchan.lock, flags);
    return 0;
}

static int idma64_resume(struct dma_chan *chan)
{
    struct idma64_chan *c = to_idma64_chan(chan);
    unsigned long flags;
    spin_lock_irqsave(&c->vchan.lock, flags);
    if (c->regs && c->desc && c->desc->status == DMA_PAUSED) {
        void __iomem *reg = c->regs + IDMA64_CH_CFG_LO;
        writel(readl(reg) & ~IDMA64C_CFGL_CH_SUSP, reg);
        c->desc->status = DMA_IN_PROGRESS;
    }
    spin_unlock_irqrestore(&c->vchan.lock, flags);
    return 0;
}

static int idma64_terminate_all(struct dma_chan *chan)
{
    struct idma64_chan *c = to_idma64_chan(chan);
    struct idma64 *dma = to_idma64(chan->device);
    unsigned long flags;
    LIST_HEAD(list);
    spin_lock_irqsave(&c->vchan.lock, flags);
    if (c->regs) {
        idma64_chan_deactivate(c, true);
        channel_update(dma, IDMA64_CH_EN, c->mask, false);
        writel(c->mask, dma->regs + IDMA64_CLEAR(XFER));
        writel(c->mask, dma->regs + IDMA64_CLEAR(ERROR));
    }
    if (c->desc) {
        vchan_terminate_vdesc(&c->desc->vdesc);
        c->desc = NULL;
    }
    vchan_get_all_descriptors(&c->vchan, &list);
    spin_unlock_irqrestore(&c->vchan.lock, flags);
    vchan_dma_desc_free_list(&c->vchan, &list);
    return 0;
}

static void idma64_synchronize(struct dma_chan *chan)
{
    vchan_synchronize(to_virt_chan(chan));
}

static int idma64_alloc_chan_resources(struct dma_chan *chan)
{
    struct idma64_chan *c = to_idma64_chan(chan);
    if (!c->regs) return -ENODEV;
    c->pool = dma_pool_create(dma_chan_name(chan), chan->device->dev,
                              sizeof(struct idma64_lli), 8, 0);
    return c->pool ? 0 : -ENOMEM;
}

static void idma64_free_chan_resources(struct dma_chan *chan)
{
    struct idma64_chan *c = to_idma64_chan(chan);
    idma64_terminate_all(chan);
    idma64_synchronize(chan);
    vchan_free_chan_resources(&c->vchan);
    dma_pool_destroy(c->pool);
    c->pool = NULL;
}

static void idma64_device_release(struct dma_device *device)
{
    kfree(to_idma64(device));
}

static int idma64_probe(struct idma64_chip *chip)
{
    struct idma64 *dma = kzalloc(sizeof(*dma), GFP_KERNEL);
    if (!dma) return -ENOMEM;
    dma->regs = chip->regs;
    dma->all_chan_mask = GENMASK(IDMA64_NR_CHAN - 1, 0);
    idma64_off(dma);
    struct dma_device *d = &dma->dma;
    *d = (struct dma_device) {
        .dev = chip->sysdev,
        .src_addr_widths = IDMA64_BUSWIDTHS, .dst_addr_widths = IDMA64_BUSWIDTHS,
        .directions = BIT(DMA_DEV_TO_MEM) | BIT(DMA_MEM_TO_DEV),
        .residue_granularity = DMA_RESIDUE_GRANULARITY_BURST,
        .device_alloc_chan_resources = idma64_alloc_chan_resources,
        .device_free_chan_resources = idma64_free_chan_resources,
        .device_prep_slave_sg = idma64_prep_slave_sg,
        .device_config = idma64_slave_config,
        .device_issue_pending = idma64_issue_pending, .device_tx_status = idma64_tx_status,
        .device_pause = idma64_pause, .device_resume = idma64_resume,
        .device_terminate_all = idma64_terminate_all, .device_synchronize = idma64_synchronize,
        .device_release = idma64_device_release,
    };
    INIT_LIST_HEAD(&d->channels);
    dma_cap_set(DMA_PRIVATE, d->cap_mask);
    dma_cap_set(DMA_SLAVE, d->cap_mask);
    for (unsigned int i = 0; i < IDMA64_NR_CHAN; ++i) {
        struct idma64_chan *c = &dma->chan[i];
        c->mask = BIT(i);
        c->regs = dma->regs + i * IDMA64_CH_LENGTH;
        c->vchan.desc_free = idma64_vdesc_free;
        vchan_init(&c->vchan, d);
    }
    dma_set_max_seg_size(d->dev, IDMA64C_CTLH_BLOCK_TS_MASK);
    int ret = devm_request_irq(chip->dev, chip->irq, idma64_irq,
                               IRQF_SHARED, dev_name(chip->dev), dma);
    if (ret) goto free_dma;
    ret = dma_async_device_register(d);
    if (ret) {
        devm_free_irq(chip->dev, chip->irq, dma);
        goto free_dma;
    }
    chip->idma64 = dma;
    return 0;
free_dma:
    kfree(dma);
    return ret;
}

static int idma64_platform_probe(struct platform_device *pdev)
{
    struct device *dev = &pdev->dev;
    if (!dev->parent) return -ENODEV;
    struct idma64_chip *chip = devm_kzalloc(dev, sizeof(*chip), GFP_KERNEL);
    if (!chip) return -ENOMEM;
    chip->dev = dev;
    chip->sysdev = dev->parent;
    chip->irq = platform_get_irq(pdev, 0);
    if (chip->irq < 0) return chip->irq;
    struct resource *res;
    chip->regs = devm_platform_get_and_ioremap_resource(pdev, 0, &res);
    if (IS_ERR(chip->regs)) return PTR_ERR(chip->regs);
    if (resource_size(res) < IDMA64_CH_EN + sizeof(u32)) return -EINVAL;
    int ret = dma_coerce_mask_and_coherent(chip->sysdev, DMA_BIT_MASK(64));
    if (ret) return ret;
    ret = idma64_probe(chip);
    if (!ret) platform_set_drvdata(pdev, chip);
    return ret;
}

static void idma64_platform_remove(struct platform_device *pdev)
{
    struct idma64_chip *chip = platform_get_drvdata(pdev);
    struct idma64 *dma = chip->idma64;
    devm_free_irq(chip->dev, chip->irq, dma);
    for (unsigned int i = 0; i < IDMA64_NR_CHAN; ++i) {
        struct idma64_chan *c = &dma->chan[i];
        unsigned long flags;
        spin_lock_irqsave(&c->vchan.lock, flags);
        channel_update(dma, IDMA64_CH_EN, c->mask, false);
        c->regs = NULL;
        spin_unlock_irqrestore(&c->vchan.lock, flags);
        idma64_synchronize(&c->vchan.chan);
    }
    idma64_off(dma);
    dma_async_device_unregister(&dma->dma);
}

static struct platform_driver idma64_platform_driver = {
    .driver = { .name = "idma64" },
    .probe = idma64_platform_probe, .remove = idma64_platform_remove,
};
module_platform_driver(idma64_platform_driver);
