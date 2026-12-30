/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/irqflags.h>
#include <linux/property.h>
#include "i2c-designware-core.h"

static int dw_read16(void *ctx, unsigned int reg, unsigned int *value)
{
    void __iomem *addr = ctx + reg;
    u32 lo = readw(addr);
    *value = lo | (u32)readw(addr + 2) << 16;
    return 0;
}

static int dw_write16(void *ctx, unsigned int reg, unsigned int value)
{
    void __iomem *addr = ctx + reg;
    writew(value, addr);
    writew(value >> 16, addr + 2);
    return 0;
}

int i2c_dw_init_regmap(struct dw_i2c_dev *dev)
{
    struct regmap_config cfg = {
        .val_bits = 32, .reg_bits = 32, .reg_stride = 4, .max_register = DW_IC_COMP_TYPE,
        .fast_io = true,
    };
    u32 id = readl(dev->base + DW_IC_COMP_TYPE);
    if (id == (DW_IC_COMP_TYPE_VALUE & 0xffff)) {
        cfg.reg_read = dw_read16;
        cfg.reg_write = dw_write16;
        dev->map = devm_regmap_init(dev->dev, NULL, dev->base, &cfg);
    } else {
        if (id == __builtin_bswap32(DW_IC_COMP_TYPE_VALUE))
            cfg.val_format_endian = REGMAP_ENDIAN_BIG;
        else if (id != DW_IC_COMP_TYPE_VALUE)
            return -ENODEV;
        dev->map = devm_regmap_init_mmio(dev->dev, dev->base, &cfg);
    }
    return PTR_ERR_OR_ZERO(dev->map);
}

static const u32 supported_speeds[] = {
    I2C_MAX_HIGH_SPEED_MODE_FREQ, I2C_MAX_FAST_MODE_PLUS_FREQ,
    I2C_MAX_FAST_MODE_FREQ, I2C_MAX_STANDARD_MODE_FREQ,
};

#ifdef CONFIG_ACPI
static u32 i2c_dw_acpi_params(struct device *dev, char *method, u16 *hcnt, u16 *lcnt)
{
    struct acpi_buffer result = { ACPI_ALLOCATE_BUFFER, NULL };
    u32 hold = 0;
    if (ACPI_FAILURE(acpi_evaluate_object_typed(ACPI_HANDLE(dev), method, NULL, &result,
                                               ACPI_TYPE_PACKAGE)))
        return 0;
    union acpi_object *pkg = result.pointer;
    union acpi_object *v = pkg->package.elements;
    if (pkg->package.count == 3 && v[0].type == ACPI_TYPE_INTEGER &&
        v[1].type == ACPI_TYPE_INTEGER && v[2].type == ACPI_TYPE_INTEGER &&
        v[0].integer.value <= UINT16_MAX && v[1].integer.value <= UINT16_MAX) {
        *hcnt = v[0].integer.value;
        *lcnt = v[1].integer.value;
        hold = v[2].integer.value;
    }
    ACPI_FREE(pkg);
    return hold;
}

static void i2c_dw_acpi_configure(struct dw_i2c_dev *dev)
{
    u32 ss = i2c_dw_acpi_params(dev->dev, "SSCN", &dev->ss_hcnt, &dev->ss_lcnt);
    u32 fs = i2c_dw_acpi_params(dev->dev, "FMCN", &dev->fs_hcnt, &dev->fs_lcnt);
    u32 fp = i2c_dw_acpi_params(dev->dev, "FPCN", &dev->fp_hcnt, &dev->fp_lcnt);
    u32 hs = i2c_dw_acpi_params(dev->dev, "HSCN", &dev->hs_hcnt, &dev->hs_lcnt);
    switch (dev->timings.bus_freq_hz) {
    case I2C_MAX_STANDARD_MODE_FREQ: dev->sda_hold_time = ss; break;
    case I2C_MAX_FAST_MODE_PLUS_FREQ: dev->sda_hold_time = fp; break;
    case I2C_MAX_HIGH_SPEED_MODE_FREQ: dev->sda_hold_time = hs; break;
    default: dev->sda_hold_time = fs; break;
    }
}
#endif

int i2c_dw_fw_parse_and_configure(struct dw_i2c_dev *dev)
{
    struct i2c_timings *t = &dev->timings;
    i2c_parse_fw_timings(dev->dev, t, false);
    u32 speed = i2c_acpi_find_bus_speed(dev->dev);
    for (size_t i = 0; i < ARRAY_SIZE(supported_speeds); i++) {
        if (speed < supported_speeds[i])
            continue;
        if (!t->bus_freq_hz || supported_speeds[i] < t->bus_freq_hz)
            t->bus_freq_hz = supported_speeds[i];
        break;
    }
    if (!t->bus_freq_hz)
        t->bus_freq_hz = I2C_MAX_STANDARD_MODE_FREQ;
#ifdef CONFIG_ACPI
    if (ACPI_HANDLE(dev->dev))
        i2c_dw_acpi_configure(dev);
#endif
    for (size_t i = 0; i < ARRAY_SIZE(supported_speeds); i++)
        if (supported_speeds[i] == t->bus_freq_hz)
            return 0;
    return -EINVAL;
}

void i2c_dw_set_fifo_size(struct dw_i2c_dev *dev)
{
    u32 param;
    regmap_read(dev->map, DW_IC_COMP_PARAM_1, &param);
    unsigned int tx = ((param >> 16) & 0xff) + 1;
    unsigned int rx = ((param >> 8) & 0xff) + 1;
    if (!dev->tx_fifo_depth || dev->tx_fifo_depth > tx)
        dev->tx_fifo_depth = tx;
    if (!dev->rx_fifo_depth || dev->rx_fifo_depth > rx)
        dev->rx_fifo_depth = rx;
}

static unsigned int scl_count(struct dw_i2c_dev *dev, u32 khz, u32 reg, u32 ns, u32 fall, u32 extra)
{
    u32 val;
    if (!khz) {
        regmap_read(dev->map, reg, &val);
        return val;
    }
    u64 ticks = ((u64)khz * (ns + (u64)fall) + 500000) / 1000000;
    return ticks > extra && ticks - extra <= UINT16_MAX ? ticks - extra : 0;
}

static void configure_scl(struct dw_i2c_dev *dev, u32 reg, u32 high, u32 low, u16 *hc, u16 *lc)
{
    if (*hc && *lc)
        return;
    u32 khz = dev->get_clk_rate_khz(dev);
    *hc = scl_count(dev, khz, reg, high, dev->timings.sda_fall_ns ?: 300, 3);
    *lc = scl_count(dev, khz, reg + 4, low, dev->timings.scl_fall_ns ?: 300, 1);
}

int i2c_dw_set_timings_master(struct dw_i2c_dev *dev)
{
    struct i2c_timings *t = &dev->timings;
    u32 param, cfg, version;
    regmap_read(dev->map, DW_IC_COMP_PARAM_1, &param);
    regmap_read(dev->map, DW_IC_CON, &cfg);
    regmap_read(dev->map, DW_IC_COMP_VERSION, &version);
    dev->master_cfg = DW_IC_CON_MASTER | DW_IC_CON_RESTART_EN | DW_IC_CON_SLAVE_DISABLE |
                      (cfg & DW_IC_CON_BUS_CLEAR_CTRL);
    configure_scl(dev, DW_IC_SS_SCL_HCNT, 4000, 4700, &dev->ss_hcnt, &dev->ss_lcnt);
    if (t->bus_freq_hz == I2C_MAX_FAST_MODE_PLUS_FREQ) {
        configure_scl(dev, DW_IC_FS_SCL_HCNT, 260, 500, &dev->fp_hcnt, &dev->fp_lcnt);
        dev->fs_hcnt = dev->fp_hcnt;
        dev->fs_lcnt = dev->fp_lcnt;
    } else {
        configure_scl(dev, DW_IC_FS_SCL_HCNT, 600, 1300, &dev->fs_hcnt, &dev->fs_lcnt);
    }
    if (t->bus_freq_hz == I2C_MAX_HIGH_SPEED_MODE_FREQ && (param & GENMASK(3, 2)) != GENMASK(3, 2))
        t->bus_freq_hz = I2C_MAX_FAST_MODE_FREQ;
    if (t->bus_freq_hz == I2C_MAX_HIGH_SPEED_MODE_FREQ) {
        configure_scl(dev, DW_IC_HS_SCL_HCNT, 160, 320, &dev->hs_hcnt, &dev->hs_lcnt);
        dev->master_cfg |= DW_IC_CON_SPEED_HIGH;
    } else if (t->bus_freq_hz == I2C_MAX_STANDARD_MODE_FREQ) {
        dev->master_cfg |= DW_IC_CON_SPEED_STD;
    } else {
        dev->master_cfg |= DW_IC_CON_SPEED_FAST;
    }
    if (version >= DW_IC_SDA_HOLD_MIN_VERS) {
        if (!dev->sda_hold_time && t->sda_hold_ns)
            dev->sda_hold_time = ((u64)t->sda_hold_ns * dev->get_clk_rate_khz(dev) + 500000) / 1000000;
        if (!dev->sda_hold_time)
            regmap_read(dev->map, DW_IC_SDA_HOLD, &dev->sda_hold_time);
        if (!(dev->sda_hold_time & DW_IC_SDA_HOLD_RX_MASK))
            dev->sda_hold_time |= BIT(16);
    } else {
        dev->sda_hold_time = 0;
    }
    return 0;
}

int i2c_dw_disable(struct dw_i2c_dev *dev)
{
    u32 val;
    regmap_write(dev->map, DW_IC_INTR_MASK, 0);
    regmap_read(dev->map, DW_IC_STATUS, &val);
    if (val & DW_IC_STATUS_MASTER_ACTIVITY) {
        regmap_write(dev->map, DW_IC_ENABLE, DW_IC_ENABLE_ENABLE | DW_IC_ENABLE_ABORT);
        regmap_read_poll_timeout_atomic(dev->map, DW_IC_ENABLE, val,
                                        !(val & DW_IC_ENABLE_ABORT), 10, 2000);
    }
    regmap_write(dev->map, DW_IC_ENABLE, 0);
    int ret = regmap_read_poll_timeout_atomic(dev->map, DW_IC_ENABLE_STATUS, val,
                                              !(val & DW_IC_ENABLE_ENABLE), 10, 2500);
    regmap_read(dev->map, DW_IC_CLR_INTR, &val);
    return ret;
}

int i2c_dw_wait_bus_not_busy(struct dw_i2c_dev *dev)
{
    u32 val;
    if (irqs_disabled())
        return regmap_read_poll_timeout_atomic(dev->map, DW_IC_STATUS, val,
                                                !(val & DW_IC_STATUS_ACTIVITY), 10, 20000);
    return regmap_read_poll_timeout(dev->map, DW_IC_STATUS, val,
                                    !(val & DW_IC_STATUS_ACTIVITY), 1100, 20000);
}

int i2c_dw_handle_tx_abort(struct dw_i2c_dev *dev)
{
    if (dev->abort_source & DW_IC_TX_ABRT_NOACK)
        return -EREMOTEIO;
    if (dev->abort_source & DW_IC_TX_ARB_LOST)
        return -EAGAIN;
    if (dev->abort_source & DW_IC_TX_ABRT_GCALL_READ)
        return -EINVAL;
    return -EIO;
}

int i2c_dw_prepare_clk(struct dw_i2c_dev *dev, bool prepare)
{
    if (!prepare) {
        clk_disable_unprepare(dev->clk);
        clk_disable_unprepare(dev->pclk);
        return 0;
    }
    int ret = clk_prepare_enable(dev->pclk);
    if (ret) return ret;
    ret = clk_prepare_enable(dev->clk);
    if (ret) clk_disable_unprepare(dev->pclk);
    return ret;
}
EXPORT_SYMBOL_GPL(i2c_dw_prepare_clk);

static int i2c_dw_runtime_suspend(struct device *device)
{
    struct dw_i2c_dev *dev = dev_get_drvdata(device);
    if (dev->shared_with_punit) return 0;
    int ret = i2c_dw_disable(dev);
    if (ret) return ret;
    return i2c_dw_prepare_clk(dev, false);
}

static int i2c_dw_runtime_resume(struct device *device)
{
    struct dw_i2c_dev *dev = dev_get_drvdata(device);
    if (!dev->shared_with_punit) {
        int ret = i2c_dw_prepare_clk(dev, true);
        if (ret) return ret;
    }
    int ret = dev->init(dev);
    if (ret && !dev->shared_with_punit) i2c_dw_prepare_clk(dev, false);
    return ret;
}

static int i2c_dw_suspend(struct device *device)
{
    struct dw_i2c_dev *dev = dev_get_drvdata(device);
    i2c_mark_adapter_suspended(&dev->adapter);
    int ret = i2c_dw_runtime_suspend(device);
    if (ret) i2c_mark_adapter_resumed(&dev->adapter);
    return ret;
}

static int i2c_dw_resume(struct device *device)
{
    struct dw_i2c_dev *dev = dev_get_drvdata(device);
    int ret = i2c_dw_runtime_resume(device);
    if (!ret) i2c_mark_adapter_resumed(&dev->adapter);
    return ret;
}

const struct dev_pm_ops i2c_dw_dev_pm_ops = {
    LATE_SYSTEM_SLEEP_PM_OPS(i2c_dw_suspend, i2c_dw_resume)
    RUNTIME_PM_OPS(i2c_dw_runtime_suspend, i2c_dw_runtime_resume, NULL)
};
EXPORT_SYMBOL_GPL(i2c_dw_dev_pm_ops);
