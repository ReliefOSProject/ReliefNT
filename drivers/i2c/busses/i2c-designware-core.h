/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __I2C_DESIGNWARE_CORE_H
#define __I2C_DESIGNWARE_CORE_H
#include <linux/clk.h>
#include <linux/pm_runtime.h>
#include <linux/i2c.h>
#include <linux/regmap.h>

/* Synopsys DW_apb_i2c register block. */
#define DW_IC_CON               0x00
#define DW_IC_TAR               0x04
#define DW_IC_DATA_CMD          0x10
#define DW_IC_SS_SCL_HCNT       0x14
#define DW_IC_SS_SCL_LCNT       0x18
#define DW_IC_FS_SCL_HCNT       0x1c
#define DW_IC_FS_SCL_LCNT       0x20
#define DW_IC_HS_SCL_HCNT       0x24
#define DW_IC_HS_SCL_LCNT       0x28
#define DW_IC_INTR_STAT         0x2c
#define DW_IC_INTR_MASK         0x30
#define DW_IC_RAW_INTR_STAT     0x34
#define DW_IC_RX_TL             0x38
#define DW_IC_TX_TL             0x3c
#define DW_IC_CLR_INTR          0x40
#define DW_IC_CLR_RX_UNDER      0x44
#define DW_IC_CLR_RX_OVER       0x48
#define DW_IC_CLR_TX_OVER       0x4c
#define DW_IC_CLR_TX_ABRT       0x54
#define DW_IC_CLR_STOP_DET      0x60
#define DW_IC_ENABLE            0x6c
#define DW_IC_STATUS            0x70
#define DW_IC_TXFLR             0x74
#define DW_IC_RXFLR             0x78
#define DW_IC_SDA_HOLD          0x7c
#define DW_IC_TX_ABRT_SOURCE    0x80
#define DW_IC_DMA_CR            0x88
#define DW_IC_ENABLE_STATUS     0x9c
#define DW_IC_COMP_PARAM_1      0xf4
#define DW_IC_COMP_VERSION      0xf8
#define DW_IC_COMP_TYPE         0xfc
#define DW_IC_COMP_TYPE_VALUE   0x44570140
#define DW_IC_SDA_HOLD_MIN_VERS 0x3131312a

#define DW_IC_CON_MASTER            BIT(0)
#define DW_IC_CON_SPEED_STD         (1U << 1)
#define DW_IC_CON_SPEED_FAST        (2U << 1)
#define DW_IC_CON_SPEED_HIGH        (3U << 1)
#define DW_IC_CON_10BITADDR_MASTER  BIT(4)
#define DW_IC_CON_RESTART_EN        BIT(5)
#define DW_IC_CON_SLAVE_DISABLE     BIT(6)
#define DW_IC_CON_BUS_CLEAR_CTRL    BIT(11)
#define DW_IC_TAR_10BITADDR_MASTER  BIT(12)
#define DW_IC_DATA_CMD_READ         BIT(8)
#define DW_IC_DATA_CMD_STOP         BIT(9)
#define DW_IC_DATA_CMD_RESTART      BIT(10)

#define DW_IC_INTR_RX_UNDER     BIT(0)
#define DW_IC_INTR_RX_OVER      BIT(1)
#define DW_IC_INTR_RX_FULL      BIT(2)
#define DW_IC_INTR_TX_OVER      BIT(3)
#define DW_IC_INTR_TX_EMPTY     BIT(4)
#define DW_IC_INTR_TX_ABRT      BIT(6)
#define DW_IC_INTR_STOP_DET     BIT(9)
#define DW_IC_INTR_MASTER_MASK  (DW_IC_INTR_TX_EMPTY | DW_IC_INTR_RX_FULL | \
                                 DW_IC_INTR_TX_ABRT | DW_IC_INTR_STOP_DET)
#define DW_IC_ENABLE_ENABLE     BIT(0)
#define DW_IC_ENABLE_ABORT      BIT(1)
#define DW_IC_STATUS_ACTIVITY   BIT(0)
#define DW_IC_STATUS_MASTER_ACTIVITY BIT(5)
#define DW_IC_SDA_HOLD_RX_MASK  GENMASK(23, 16)
#define DW_IC_ERR_TX_ABRT       BIT(0)
#define DW_IC_TX_ABRT_NOACK     GENMASK(4, 0)
#define DW_IC_TX_ABRT_GCALL_READ BIT(5)
#define DW_IC_TX_ARB_LOST       BIT(12)

#define STATUS_IDLE             0
#define STATUS_WRITE_IN_PROGRESS BIT(0)
#define STATUS_READ_IN_PROGRESS BIT(1)
#define STATUS_ACTIVE           BIT(2)
#define ACCESS_INTR_MASK        BIT(0)
#define ACCESS_NO_IRQ_SUSPEND   BIT(1)
#define ACCESS_POLLING          BIT(3)

struct dw_i2c_dev {
    struct device *dev;
    struct regmap *map;
    void __iomem *base;
    struct completion cmd_complete;
    struct clk *clk, *pclk;
    int (*init)(struct dw_i2c_dev *);
    bool shared_with_punit;
    u32 (*get_clk_rate_khz)(struct dw_i2c_dev *);
    int cmd_err, msg_err;
    struct i2c_msg *msgs;
    int msgs_num, msg_write_idx, msg_read_idx;
    u8 *tx_buf, *rx_buf;
    u32 tx_buf_len, rx_buf_len;
    unsigned int status, abort_source, sw_mask;
    unsigned long next_transfer_diagnostic;
    int irq;
    u32 flags;
    struct i2c_adapter adapter;
    u32 functionality, master_cfg;
    unsigned int tx_fifo_depth, rx_fifo_depth;
    int rx_outstanding;
    bool stop_seen;
    struct i2c_timings timings;
    u32 sda_hold_time;
    u16 ss_hcnt, ss_lcnt, fs_hcnt, fs_lcnt, fp_hcnt, fp_lcnt, hs_hcnt, hs_lcnt;
};

extern const struct dev_pm_ops i2c_dw_dev_pm_ops;
int i2c_dw_prepare_clk(struct dw_i2c_dev *dev, bool prepare);
int i2c_dw_init_regmap(struct dw_i2c_dev *dev);
int i2c_dw_fw_parse_and_configure(struct dw_i2c_dev *dev);
int i2c_dw_set_timings_master(struct dw_i2c_dev *dev);
void i2c_dw_set_fifo_size(struct dw_i2c_dev *dev);
int i2c_dw_disable(struct dw_i2c_dev *dev);
int i2c_dw_wait_bus_not_busy(struct dw_i2c_dev *dev);
int i2c_dw_handle_tx_abort(struct dw_i2c_dev *dev);
int i2c_dw_probe_master(struct dw_i2c_dev *dev);
#endif
