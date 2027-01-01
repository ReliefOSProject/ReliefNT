/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/hardirq.h>
#include <linux/interrupt.h>
#include <linux/irqflags.h>
#include <linux/jiffies.h>
#include <linux/property.h>
#include <linux/string.h>
#include "i2c-designware-core.h"

static void i2c_dw_mask(struct dw_i2c_dev *dev, unsigned int mask)
{
    dev->sw_mask = mask;
    if (!(dev->flags & ACCESS_POLLING))
        regmap_write(dev->map, DW_IC_INTR_MASK, mask);
}

static int i2c_dw_init_master(struct dw_i2c_dev *dev)
{
    int ret = i2c_dw_disable(dev);
    if (ret)
        return ret;
    regmap_write(dev->map, DW_IC_DMA_CR, 0);
    regmap_write(dev->map, DW_IC_SS_SCL_HCNT, dev->ss_hcnt);
    regmap_write(dev->map, DW_IC_SS_SCL_LCNT, dev->ss_lcnt);
    regmap_write(dev->map, DW_IC_FS_SCL_HCNT, dev->fs_hcnt);
    regmap_write(dev->map, DW_IC_FS_SCL_LCNT, dev->fs_lcnt);
    if (dev->hs_hcnt && dev->hs_lcnt) {
        regmap_write(dev->map, DW_IC_HS_SCL_HCNT, dev->hs_hcnt);
        regmap_write(dev->map, DW_IC_HS_SCL_LCNT, dev->hs_lcnt);
    }
    if (dev->sda_hold_time)
        regmap_write(dev->map, DW_IC_SDA_HOLD, dev->sda_hold_time);
    regmap_write(dev->map, DW_IC_TX_TL, dev->tx_fifo_depth / 2);
    regmap_write(dev->map, DW_IC_RX_TL, 0);
    return regmap_write(dev->map, DW_IC_CON, dev->master_cfg);
}

static int i2c_dw_xfer_init(struct dw_i2c_dev *dev)
{
    u32 addr = dev->msgs[0].addr;
    u32 cfg = dev->master_cfg;
    u32 val;
    int ret = i2c_dw_disable(dev);
    if (ret)
        return ret;
    if (dev->msgs[0].flags & I2C_M_TEN) {
        cfg |= DW_IC_CON_10BITADDR_MASTER;
        addr |= DW_IC_TAR_10BITADDR_MASTER;
    }
    regmap_write(dev->map, DW_IC_CON, cfg);
    regmap_write(dev->map, DW_IC_TAR, addr);
    regmap_write(dev->map, DW_IC_ENABLE, DW_IC_ENABLE_ENABLE);
    regmap_read(dev->map, DW_IC_ENABLE_STATUS, &val);
    regmap_read(dev->map, DW_IC_CLR_INTR, &val);
    dev->status = STATUS_ACTIVE;
    i2c_dw_mask(dev, DW_IC_INTR_MASTER_MASK);
    return 0;
}

/* A read command consumes a receive slot before the byte reaches RXFLR. */
static void i2c_dw_xfer_msg(struct dw_i2c_dev *dev)
{
    unsigned int mask = DW_IC_INTR_MASTER_MASK & ~DW_IC_INTR_TX_EMPTY;
    u32 level;
    regmap_read(dev->map, DW_IC_TXFLR, &level);
    while (dev->msg_write_idx < dev->msgs_num) {
        struct i2c_msg *msg = &dev->msgs[dev->msg_write_idx];
        bool read = msg->flags & I2C_M_RD;
        if (!(dev->status & STATUS_WRITE_IN_PROGRESS)) {
            if (level >= dev->tx_fifo_depth)
                break;
            dev->tx_buf = msg->buf;
            dev->tx_buf_len = (msg->flags & I2C_M_RECV_LEN) ? 1 : msg->len;
            dev->status |= STATUS_WRITE_IN_PROGRESS;
        }
        while (dev->tx_buf_len && level < dev->tx_fifo_depth) {
            bool last = dev->msg_write_idx == dev->msgs_num - 1;
            u32 cmd = 0;
            if (read && (unsigned int)dev->rx_outstanding >= dev->rx_fifo_depth)
                goto wait_rx;
            if (dev->msg_write_idx && dev->tx_buf == msg->buf)
                cmd |= DW_IC_DATA_CMD_RESTART;
            if (last && dev->tx_buf_len == 1 && !(msg->flags & I2C_M_RECV_LEN))
                cmd |= DW_IC_DATA_CMD_STOP;
            if (read) {
                cmd |= DW_IC_DATA_CMD_READ;
                dev->rx_outstanding++;
            } else {
                cmd |= *dev->tx_buf;
            }
            regmap_write(dev->map, DW_IC_DATA_CMD, cmd);
            dev->tx_buf++;
            dev->tx_buf_len--;
            level++;
        }
        if (dev->tx_buf_len)
            break;
        /* The length byte decides how many more reads to queue, including PEC. */
        if (msg->flags & I2C_M_RECV_LEN)
            goto wait_rx;
        dev->status &= ~STATUS_WRITE_IN_PROGRESS;
        dev->msg_write_idx++;
    }
    if (dev->msg_write_idx < dev->msgs_num)
        mask |= DW_IC_INTR_TX_EMPTY;
wait_rx:
    i2c_dw_mask(dev, mask);
}

static void i2c_dw_read(struct dw_i2c_dev *dev)
{
    u32 count, data;
    regmap_read(dev->map, DW_IC_RXFLR, &count);
    while (count && dev->msg_read_idx < dev->msgs_num) {
        struct i2c_msg *msg = &dev->msgs[dev->msg_read_idx];
        if (!(msg->flags & I2C_M_RD)) {
            dev->msg_read_idx++;
            continue;
        }
        if (!(dev->status & STATUS_READ_IN_PROGRESS)) {
            dev->rx_buf = msg->buf;
            dev->rx_buf_len = msg->len;
            dev->status |= STATUS_READ_IN_PROGRESS;
        }
        if (!dev->rx_outstanding) {
            dev->msg_err = -EIO;
            return;
        }
        regmap_read(dev->map, DW_IC_DATA_CMD, &data);
        if (msg->flags & I2C_M_RECV_LEN) {
            u8 len = data;
            if (!len || len > I2C_SMBUS_BLOCK_MAX) {
                dev->msg_err = -EPROTO;
                return;
            }
            msg->len += len;
            msg->flags &= ~I2C_M_RECV_LEN;
            dev->rx_buf_len = msg->len;
            dev->tx_buf_len = msg->len - 1;
        }
        *dev->rx_buf++ = data;
        count--;
        dev->rx_outstanding--;
        if (!--dev->rx_buf_len) {
            dev->status &= ~STATUS_READ_IN_PROGRESS;
            dev->msg_read_idx++;
        }
    }
}

static void i2c_dw_process_irq(struct dw_i2c_dev *dev, u32 stat)
{
    u32 discard;
    if (stat & DW_IC_INTR_TX_ABRT) {
        /* Reading CLR_TX_ABRT also invalidates the abort source. */
        regmap_read(dev->map, DW_IC_TX_ABRT_SOURCE, &dev->abort_source);
        regmap_read(dev->map, DW_IC_CLR_TX_ABRT, &discard);
        dev->cmd_err = DW_IC_ERR_TX_ABRT;
        dev->rx_outstanding = 0;
    }
    if (stat & DW_IC_INTR_STOP_DET) {
        regmap_read(dev->map, DW_IC_CLR_STOP_DET, &discard);
        dev->stop_seen = true;
    }
    if (!dev->cmd_err) {
        if (stat & (DW_IC_INTR_RX_FULL | DW_IC_INTR_STOP_DET))
            i2c_dw_read(dev);
        if (dev->stop_seen && dev->msg_write_idx != dev->msgs_num)
            dev->msg_err = -EIO;
        if (!dev->msg_err && !dev->stop_seen &&
            (stat & (DW_IC_INTR_TX_EMPTY | DW_IC_INTR_RX_FULL)))
            i2c_dw_xfer_msg(dev);
    }
    if (dev->cmd_err || dev->msg_err || (dev->stop_seen && !dev->rx_outstanding)) {
        i2c_dw_mask(dev, 0);
        dev->status = STATUS_IDLE;
        complete(&dev->cmd_complete);
    } else if (dev->flags & ACCESS_INTR_MASK) {
        regmap_write(dev->map, DW_IC_INTR_MASK, 0);
        i2c_dw_mask(dev, dev->sw_mask);
    }
}

static irqreturn_t i2c_dw_isr(int irq, void *data)
{
    (void)irq;
    struct dw_i2c_dev *dev = data;
    u32 stat;
    if (pm_runtime_suspended(dev->dev)) return IRQ_NONE;
    regmap_read(dev->map, DW_IC_INTR_STAT, &stat);
    if (!(stat & DW_IC_INTR_MASTER_MASK) || stat == UINT32_MAX ||
        !(dev->status & STATUS_ACTIVE))
        return IRQ_NONE;
    i2c_dw_process_irq(dev, stat);
    return IRQ_HANDLED;
}

static bool i2c_dw_wait_complete(struct dw_i2c_dev *dev)
{
    if (!(dev->flags & ACCESS_POLLING))
        return !!wait_for_completion_timeout(&dev->cmd_complete, dev->adapter.timeout);
    ktime_t start = ktime_get();
    unsigned int budget = jiffies_to_usecs(dev->adapter.timeout);
    do {
        u32 stat;
        regmap_read(dev->map, DW_IC_RAW_INTR_STAT, &stat);
        if (stat & dev->sw_mask)
            i2c_dw_process_irq(dev, stat & dev->sw_mask);
        if (try_wait_for_completion(&dev->cmd_complete))
            return true;
        udelay(1);
    } while (ktime_us_delta(ktime_get(), start) < budget);
    return false;
}

static void i2c_dw_report_failure(struct dw_i2c_dev *dev, const char *stage,
                                  unsigned int addr, int ret, ktime_t start,
                                  bool transfer_started)
{
    unsigned long now = jiffies;
    if (dev->next_transfer_diagnostic && time_before(now, dev->next_transfer_diagnostic))
        return;
    dev->next_transfer_diagnostic = now + HZ;

    u32 status = 0, raw = 0, tx = 0, rx = 0, enabled = 0, abort = 0;
    regmap_read(dev->map, DW_IC_STATUS, &status);
    regmap_read(dev->map, DW_IC_RAW_INTR_STAT, &raw);
    regmap_read(dev->map, DW_IC_TXFLR, &tx);
    regmap_read(dev->map, DW_IC_RXFLR, &rx);
    regmap_read(dev->map, DW_IC_ENABLE_STATUS, &enabled);
    if (transfer_started)
        abort = dev->abort_source;
    if (raw & DW_IC_INTR_TX_ABRT)
        regmap_read(dev->map, DW_IC_TX_ABRT_SOURCE, &abort);

    dev_warn(dev->dev, "%s for I2C address 0x%02x failed: %d after %lld us, %s IRQ %d\n",
             stage, addr, ret, (long long)ktime_us_delta(ktime_get(), start),
             dev->flags & ACCESS_POLLING ? "polling" : "interrupt", dev->irq);
    dev_warn(dev->dev, "status=%#x raw_intr=%#x enable=%#x tx_fifo=%u rx_fifo=%u abort=%#x\n",
             status, raw, enabled, tx, rx, abort);
}

static int __i2c_dw_xfer(struct i2c_adapter *adap, struct i2c_msg *msgs, int num)
{
    struct dw_i2c_dev *dev = i2c_get_adapdata(adap);
    for (int i = 0; i < num; i++) {
        if (msgs[i].addr != msgs[0].addr || ((msgs[0].flags ^ msgs[i].flags) & I2C_M_TEN))
            return -EINVAL;
        if ((msgs[i].flags & I2C_M_RECV_LEN) &&
            (!(msgs[i].flags & I2C_M_RD) || msgs[i].len > 2))
            return -EINVAL;
        if (msgs[i].flags & ~(I2C_M_TEN | I2C_M_RD | I2C_M_RECV_LEN | I2C_M_DMA_SAFE))
            return -EOPNOTSUPP;
    }
    ktime_t start = ktime_get();
    int ret = i2c_dw_wait_bus_not_busy(dev);
    if (ret) {
        i2c_dw_report_failure(dev, "wait for idle bus", msgs[0].addr, ret, start, false);
        return ret;
    }
    u32 flags = dev->flags;
    if (irqs_disabled())
        dev->flags |= ACCESS_POLLING;
    reinit_completion(&dev->cmd_complete);
    dev->msgs = msgs;
    dev->msgs_num = num;
    dev->msg_write_idx = dev->msg_read_idx = 0;
    dev->msg_err = dev->cmd_err = dev->rx_outstanding = 0;
    dev->abort_source = 0;
    dev->stop_seen = false;
    ret = i2c_dw_xfer_init(dev);
    const char *stage = "prepare transfer";
    if (!ret && !i2c_dw_wait_complete(dev)) {
        stage = "wait for transfer completion";
        ret = -ETIMEDOUT;
    }
    regmap_write(dev->map, DW_IC_INTR_MASK, 0);
    if (!(dev->flags & ACCESS_POLLING))
        synchronize_irq(dev->irq);
    int transfer_error = ret ?: dev->msg_err;
    if (!transfer_error && (dev->cmd_err & DW_IC_ERR_TX_ABRT)) {
        stage = "transfer aborted";
        transfer_error = i2c_dw_handle_tx_abort(dev);
    } else if (!ret && dev->msg_err) {
        stage = "process transfer";
    }
    if (transfer_error)
        i2c_dw_report_failure(dev, stage, msgs[0].addr, transfer_error, start, true);
    int stopped = i2c_dw_disable(dev);
    if (stopped && !transfer_error)
        i2c_dw_report_failure(dev, "stop controller", msgs[0].addr, stopped, start, true);
    dev->status = STATUS_IDLE;
    dev->msgs = NULL;
    dev->flags = flags;
    if (ret == -ETIMEDOUT)
        i2c_dw_init_master(dev);
    if (ret)
        return ret;
    if (dev->cmd_err & DW_IC_ERR_TX_ABRT)
        return i2c_dw_handle_tx_abort(dev);
    return dev->msg_err ?: stopped ?: num;
}

static int i2c_dw_xfer(struct i2c_adapter *adap, struct i2c_msg *msgs, int num)
{
    struct dw_i2c_dev *dev = i2c_get_adapdata(adap);
    int ret = pm_runtime_resume_and_get(dev->dev);
    if (ret < 0) return ret;
    ret = __i2c_dw_xfer(adap, msgs, num);
    pm_runtime_mark_last_busy(dev->dev);
    pm_runtime_put_autosuspend(dev->dev);
    return ret;
}

static u32 i2c_dw_func(struct i2c_adapter *adap)
{
    struct dw_i2c_dev *dev = i2c_get_adapdata(adap);
    return dev->functionality;
}

static const struct i2c_algorithm i2c_dw_algo = {
    .xfer = i2c_dw_xfer, .functionality = i2c_dw_func,
};

static const struct i2c_adapter_quirks i2c_dw_quirks = { .flags = I2C_AQ_NO_ZERO_LEN };

int i2c_dw_probe_master(struct dw_i2c_dev *dev)
{
    struct i2c_adapter *adap = &dev->adapter;
    dev->init = i2c_dw_init_master;
    int ret = i2c_dw_set_timings_master(dev);
    if (ret)
        return ret;
    i2c_dw_set_fifo_size(dev);
    init_completion(&dev->cmd_complete);
    ret = i2c_dw_init_master(dev);
    if (ret)
        return ret;
    dev->functionality = I2C_FUNC_I2C | I2C_FUNC_10BIT_ADDR | I2C_FUNC_SMBUS_BYTE |
                         I2C_FUNC_SMBUS_BYTE_DATA | I2C_FUNC_SMBUS_WORD_DATA |
                         I2C_FUNC_SMBUS_BLOCK_DATA | I2C_FUNC_SMBUS_I2C_BLOCK;
    adap->owner = THIS_MODULE;
    adap->retries = 3;
    adap->algo = &i2c_dw_algo;
    adap->quirks = &i2c_dw_quirks;
    adap->dev.parent = dev->dev;
    strscpy(adap->name, "Synopsys DesignWare I2C adapter", sizeof(adap->name));
    device_set_node(&adap->dev, dev_fwnode(dev->dev));
    i2c_set_adapdata(adap, dev);

    if (!(dev->flags & ACCESS_POLLING)) {
        unsigned long flags = dev->flags & ACCESS_NO_IRQ_SUSPEND ?
                              IRQF_NO_SUSPEND : IRQF_SHARED | IRQF_COND_SUSPEND;
        ret = devm_request_irq(dev->dev, dev->irq, i2c_dw_isr, flags, dev_name(dev->dev), dev);
        if (ret)
            return ret;
    }
    pm_runtime_get_noresume(dev->dev);
    ret = i2c_add_numbered_adapter(adap);
    pm_runtime_put_noidle(dev->dev);
    return ret;
}
