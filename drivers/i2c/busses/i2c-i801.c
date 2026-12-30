/* SPDX-License-Identifier: Apache-2.0 */
/* Intel ICH/PCH SMBus host controller. The host status register is W1C. */
#include <linux/acpi.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/moduleparam.h>
#include <linux/pci.h>
#include <linux/pm_runtime.h>
#include <linux/property.h>
#include <linux/unaligned.h>

#define SMBBAR 4
#define SMBHSTCFG 0x40
#define SMBHSTCFG_HST_EN BIT(0)
#define SMBHSTCFG_SMB_SMI_EN BIT(1)
#define SMBHSTCFG_I2C_EN BIT(2)
#define SMBHSTCFG_SPD_WD BIT(4)

#define SMBHSTSTS 0x00
#define SMBHSTCNT 0x02
#define SMBHSTCMD 0x03
#define SMBHSTADD 0x04
#define SMBHSTDAT0 0x05
#define SMBHSTDAT1 0x06
#define SMBBLKDAT 0x07
#define SMBAUXSTS 0x0c
#define SMBAUXCTL 0x0d
#define SMBSLVSTS 0x10
#define SMBSLVCMD 0x11
#define SMBNTFDADD 0x14

#define SMBHSTSTS_HOST_BUSY BIT(0)
#define SMBHSTSTS_INTR BIT(1)
#define SMBHSTSTS_DEV_ERR BIT(2)
#define SMBHSTSTS_BUS_ERR BIT(3)
#define SMBHSTSTS_FAILED BIT(4)
#define SMBHSTSTS_INUSE_STS BIT(6)
#define SMBHSTSTS_BYTE_DONE BIT(7)
#define STATUS_ERROR_FLAGS (SMBHSTSTS_FAILED | SMBHSTSTS_BUS_ERR | SMBHSTSTS_DEV_ERR)
#define STATUS_FLAGS (SMBHSTSTS_BYTE_DONE | STATUS_ERROR_FLAGS | SMBHSTSTS_INTR)
#define SMBHSTCNT_INTREN BIT(0)
#define SMBHSTCNT_KILL BIT(1)
#define SMBHSTCNT_LAST_BYTE BIT(5)
#define SMBHSTCNT_START BIT(6)
#define SMBAUXCTL_CRC BIT(0)
#define SMBAUXCTL_E32B BIT(1)
#define SMBAUXSTS_CRCE BIT(0)
#define SMBSLVSTS_HST_NTFY_STS BIT(0)
#define SMBSLVCMD_HST_NTFY_INTREN BIT(0)
#define SMBSLVCMD_SMBALERT_DISABLE BIT(2)

#define I801_QUICK 0x00
#define I801_BYTE 0x04
#define I801_BYTE_DATA 0x08
#define I801_WORD_DATA 0x0c
#define I801_PROC_CALL 0x10
#define I801_BLOCK_DATA 0x14
#define I801_I2C_BLOCK_DATA 0x18
#define I801_BLOCK_PROC_CALL 0x1c

#define FEATURE_SMBUS_PEC BIT(0)
#define FEATURE_BLOCK_BUFFER BIT(1)
#define FEATURE_BLOCK_PROC BIT(2)
#define FEATURE_I2C_BLOCK_READ BIT(3)
#define FEATURE_IRQ BIT(4)
#define FEATURE_HOST_NOTIFY BIT(5)
#define FEATURE_IDF BIT(15)
#define FEATURES_ICH4 (FEATURE_SMBUS_PEC | FEATURE_BLOCK_BUFFER | FEATURE_HOST_NOTIFY)
#define FEATURES_ICH5 (FEATURES_ICH4 | FEATURE_BLOCK_PROC | FEATURE_I2C_BLOCK_READ | FEATURE_IRQ)

static unsigned int disable_features;
module_param(disable_features, uint, 0644);

struct i801_priv {
    struct i2c_adapter adapter;
    unsigned long smba;
    u8 original_hstcfg, original_hstcnt, original_slvcmd;
    struct pci_dev *pci_dev;
    unsigned int features;
    struct completion done;
    u8 status, cmd;
    bool is_read;
    int count, len;
    u8 *data;
    bool acpi_reserved;
    struct mutex acpi_lock;
};

static inline u8 i801_read(struct i801_priv *priv, int reg)
{
    return inb(priv->smba + reg);
}

static inline void i801_write(struct i801_priv *priv, int reg, u8 value)
{
    outb(value, priv->smba + reg);
}

static void i801_aux(struct i801_priv *priv, u8 mask, bool enable)
{
    u8 ctl = i801_read(priv, SMBAUXCTL);
    i801_write(priv, SMBAUXCTL, enable ? ctl | mask : ctl & ~mask);
}

static bool i801_pec_error(struct i801_priv *priv)
{
    if (!(priv->features & FEATURE_SMBUS_PEC) || !(i801_read(priv, SMBAUXSTS) & SMBAUXSTS_CRCE))
        return false;
    i801_write(priv, SMBAUXSTS, SMBAUXSTS_CRCE);
    return true;
}

static int i801_check_pre(struct i801_priv *priv)
{
    u8 status = i801_read(priv, SMBHSTSTS);
    if (status & SMBHSTSTS_HOST_BUSY) return -EBUSY;
    if (status & STATUS_FLAGS) {
        i801_write(priv, SMBHSTSTS, status & STATUS_FLAGS);
        if (i801_read(priv, SMBHSTSTS) & STATUS_FLAGS) return -EBUSY;
    }
    i801_pec_error(priv);
    return 0;
}

static int i801_check_post(struct i801_priv *priv, int status)
{
    if (status == -ETIMEDOUT) {
        i801_write(priv, SMBHSTCNT, SMBHSTCNT_KILL);
        udelay(1000);
        i801_write(priv, SMBHSTCNT, 0);
        return status;
    }
    if (status < 0) return status;
    if (status & SMBHSTSTS_BUS_ERR) return -EAGAIN;
    if (status & SMBHSTSTS_DEV_ERR) return i801_pec_error(priv) ? -EBADMSG : -ENXIO;
    return status & SMBHSTSTS_FAILED ? -EIO : 0;
}

static int i801_wait(struct i801_priv *priv, bool byte)
{
    u64 end = ktime_get_ns() + (u64)priv->adapter.timeout * (NSEC_PER_SEC / HZ);
    do {
        u8 status = i801_read(priv, SMBHSTSTS);
        if (status & STATUS_ERROR_FLAGS) return status & STATUS_ERROR_FLAGS;
        if (byte && (status & SMBHSTSTS_BYTE_DONE)) return 0;
        if (!byte && !(status & SMBHSTSTS_HOST_BUSY) && (status & SMBHSTSTS_INTR)) return 0;
        if (irqs_disabled()) udelay(50);
        else usleep_range(250, 500);
    } while (ktime_get_ns() <= end);
    return -ETIMEDOUT;
}

static bool i801_irq_enabled(struct i801_priv *priv)
{
    return (priv->features & FEATURE_IRQ) && !irqs_disabled();
}

static int i801_get_block_len(struct i801_priv *priv)
{
    int count = i801_read(priv, SMBHSTDAT0);
    return count && count <= I2C_SMBUS_BLOCK_MAX ? count : -EPROTO;
}

/* A read supplies its own count on the first byte interrupt for SMBus
 * blocks. For I2C blocks the caller provides the count in advance. */
static void i801_byte_done(struct i801_priv *priv)
{
    if (!priv->data) return;
    if (priv->is_read) {
        if (!priv->len) priv->len = i801_get_block_len(priv);
        if (priv->count < priv->len)
            priv->data[priv->count++] = i801_read(priv, SMBBLKDAT);
        else
            (void)i801_read(priv, SMBBLKDAT);
        if (priv->count + 1 >= priv->len)
            i801_write(priv, SMBHSTCNT, priv->cmd | SMBHSTCNT_LAST_BYTE);
    } else if (++priv->count < priv->len) {
        i801_write(priv, SMBBLKDAT, priv->data[priv->count]);
    }
}

static irqreturn_t i801_isr(int irq, void *data)
{
    (void)irq;
    struct i801_priv *priv = data;
    u16 pending;
    if (pci_read_config_word(priv->pci_dev, PCI_STATUS, &pending) ||
        !(pending & PCI_STATUS_INTERRUPT) || pending == UINT16_MAX)
        return IRQ_NONE;
    irqreturn_t handled = IRQ_NONE;
    if ((priv->features & FEATURE_HOST_NOTIFY) &&
        (i801_read(priv, SMBSLVSTS) & SMBSLVSTS_HST_NTFY_STS)) {
        u8 addr = i801_read(priv, SMBNTFDADD) >> 1;
        i801_write(priv, SMBSLVSTS, SMBSLVSTS_HST_NTFY_STS);
        i2c_handle_smbus_host_notify(&priv->adapter, addr);
        handled = IRQ_HANDLED;
    }
    u8 status = i801_read(priv, SMBHSTSTS) & STATUS_FLAGS;
    if (!status || !(priv->cmd & SMBHSTCNT_INTREN)) return handled;
    if ((status & SMBHSTSTS_BYTE_DONE) && !(status & STATUS_ERROR_FLAGS))
        i801_byte_done(priv);
    i801_write(priv, SMBHSTSTS, status);
    if (status & (STATUS_ERROR_FLAGS | SMBHSTSTS_INTR)) {
        priv->status = status & STATUS_ERROR_FLAGS;
        complete(&priv->done);
    }
    return IRQ_HANDLED;
}

static int i801_transaction(struct i801_priv *priv, u8 cmd)
{
    bool irq = i801_irq_enabled(priv);
    if (irq) {
        reinit_completion(&priv->done);
        cmd |= SMBHSTCNT_INTREN;
    }
    priv->cmd = cmd;
    i801_write(priv, SMBHSTCNT, cmd | SMBHSTCNT_START);
    if (irq) {
        bool done = wait_for_completion_timeout(&priv->done, priv->adapter.timeout);
        priv->cmd = 0;
        if (!done) {
            i801_write(priv, SMBHSTCNT, 0);
            synchronize_irq(priv->pci_dev->irq);
            return -ETIMEDOUT;
        }
        return priv->status;
    }
    if (priv->data) {
        do {
            int ret = i801_wait(priv, true);
            if (ret) return ret;
            i801_byte_done(priv);
            i801_write(priv, SMBHSTSTS, SMBHSTSTS_BYTE_DONE);
        } while (priv->count < priv->len);
    }
    return i801_wait(priv, false);
}

static int i801_simple_transaction(struct i801_priv *priv, u8 addr, char rw, u8 cmd,
                                    int size, union i2c_smbus_data *data)
{
    u8 op;
    switch (size) {
    case I2C_SMBUS_QUICK: op = I801_QUICK; break;
    case I2C_SMBUS_BYTE: op = I801_BYTE; break;
    case I2C_SMBUS_BYTE_DATA: op = I801_BYTE_DATA; break;
    case I2C_SMBUS_WORD_DATA: op = I801_WORD_DATA; break;
    case I2C_SMBUS_PROC_CALL: op = I801_PROC_CALL; rw = I2C_SMBUS_WRITE; break;
    default: return -EOPNOTSUPP;
    }
    i801_write(priv, SMBHSTADD, (addr << 1) | rw);
    if (op != I801_QUICK && !(op == I801_BYTE && rw == I2C_SMBUS_READ))
        i801_write(priv, SMBHSTCMD, cmd);
    if (rw == I2C_SMBUS_WRITE) {
        if (op == I801_BYTE_DATA) i801_write(priv, SMBHSTDAT0, data->byte);
        if (op == I801_WORD_DATA || op == I801_PROC_CALL) {
            i801_write(priv, SMBHSTDAT0, data->word);
            i801_write(priv, SMBHSTDAT1, data->word >> 8);
        }
    }
    int ret = i801_transaction(priv, op);
    if (!ret && (rw == I2C_SMBUS_READ || op == I801_PROC_CALL)) {
        if (op == I801_BYTE || op == I801_BYTE_DATA)
            data->byte = i801_read(priv, SMBHSTDAT0);
        if (op == I801_WORD_DATA || op == I801_PROC_CALL)
            data->word = i801_read(priv, SMBHSTDAT0) | (i801_read(priv, SMBHSTDAT1) << 8);
    }
    return ret;
}

static int i801_block_transaction_by_block(struct i801_priv *priv, bool read, bool process,
                                            union i2c_smbus_data *data)
{
    if (process && !(priv->features & FEATURE_BLOCK_PROC)) return -EOPNOTSUPP;
    i801_aux(priv, SMBAUXCTL_E32B, true);
    if (!read || process) {
        i801_write(priv, SMBHSTDAT0, data->block[0]);
        (void)i801_read(priv, SMBHSTCNT);
        for (int i = 1; i <= data->block[0]; ++i)
            i801_write(priv, SMBBLKDAT, data->block[i]);
    }
    int ret = i801_transaction(priv, process ? I801_BLOCK_PROC_CALL : I801_BLOCK_DATA);
    if (!ret && (read || process)) {
        int len = i801_get_block_len(priv);
        if (len < 0) ret = len;
        else {
            data->block[0] = len;
            (void)i801_read(priv, SMBHSTCNT);
            for (int i = 1; i <= len; ++i) data->block[i] = i801_read(priv, SMBBLKDAT);
        }
    }
    i801_aux(priv, SMBAUXCTL_E32B, false);
    return ret;
}

static int i801_block_transaction_byte_by_byte(struct i801_priv *priv, bool read, bool i2c,
                                                union i2c_smbus_data *data)
{
    priv->is_read = read;
    priv->count = 0;
    priv->len = read && !i2c ? 0 : data->block[0];
    priv->data = data->block + 1;
    u8 op = i2c && read ? I801_I2C_BLOCK_DATA : I801_BLOCK_DATA;
    if (!read) {
        i801_write(priv, SMBHSTDAT0, priv->len);
        i801_write(priv, SMBBLKDAT, priv->data[0]);
    } else if (priv->len == 1) op |= SMBHSTCNT_LAST_BYTE;
    int ret = i801_transaction(priv, op);
    priv->data = NULL;
    if (!ret && read) {
        if (priv->len <= 0 || priv->count != priv->len) return -EPROTO;
        data->block[0] = priv->len;
    }
    return ret;
}

static int i801_block_transaction(struct i801_priv *priv, u8 addr, char rw, u8 cmd,
                                   int size, union i2c_smbus_data *data)
{
    bool read = rw == I2C_SMBUS_READ;
    bool i2c = size == I2C_SMBUS_I2C_BLOCK_DATA;
    bool process = size == I2C_SMBUS_BLOCK_PROC_CALL;
    if ((!read || i2c || process) && (!data->block[0] || data->block[0] > I2C_SMBUS_BLOCK_MAX))
        return -EPROTO;
    if (i2c && read && !(priv->features & FEATURE_I2C_BLOCK_READ)) return -EOPNOTSUPP;
    bool set_read = read && !process && (!i2c || (priv->original_hstcfg & SMBHSTCFG_SPD_WD));
    i801_write(priv, SMBHSTADD, (addr << 1) | set_read);
    i801_write(priv, i2c && read ? SMBHSTDAT1 : SMBHSTCMD, cmd);
    if (!i2c && (priv->features & FEATURE_BLOCK_BUFFER))
        return i801_block_transaction_by_block(priv, read, process, data);
    if (process) return -EOPNOTSUPP;
    u8 cfg = 0;
    if (i2c && !read) {
        if (pci_read_config_byte(priv->pci_dev, SMBHSTCFG, &cfg) ||
            pci_write_config_byte(priv->pci_dev, SMBHSTCFG, cfg | SMBHSTCFG_I2C_EN)) return -EIO;
    }
    int ret = i801_block_transaction_byte_by_byte(priv, read, i2c, data);
    if (i2c && !read) pci_write_config_byte(priv->pci_dev, SMBHSTCFG, cfg);
    return ret;
}

static s32 i801_access(struct i2c_adapter *adap, u16 addr, unsigned short flags, char rw,
                       u8 cmd, int size, union i2c_smbus_data *data)
{
    struct i801_priv *priv = i2c_get_adapdata(adap);
    struct device *dev = &priv->pci_dev->dev;
    mutex_lock(&priv->acpi_lock);
    int ret = -EBUSY;
    if (priv->acpi_reserved) goto out;
    ret = pm_runtime_resume_and_get(dev);
    if (ret) goto out;
    ret = i801_check_pre(priv);
    if (!ret) {
        bool pec = (priv->features & FEATURE_SMBUS_PEC) && (flags & I2C_CLIENT_PEC) &&
                   size != I2C_SMBUS_QUICK && size != I2C_SMBUS_I2C_BLOCK_DATA;
        if (priv->features & FEATURE_SMBUS_PEC) i801_aux(priv, SMBAUXCTL_CRC, pec);
        if (size == I2C_SMBUS_BLOCK_DATA || size == I2C_SMBUS_BLOCK_PROC_CALL ||
            size == I2C_SMBUS_I2C_BLOCK_DATA)
            ret = i801_block_transaction(priv, addr, rw, cmd, size, data);
        else
            ret = i801_simple_transaction(priv, addr, rw, cmd, size, data);
        ret = i801_check_post(priv, ret);
        if (pec) i801_aux(priv, SMBAUXCTL_CRC, false);
    }
    i801_write(priv, SMBHSTSTS, STATUS_FLAGS | SMBHSTSTS_INUSE_STS);
    pm_runtime_mark_last_busy(dev);
    pm_runtime_put_autosuspend(dev);
out:
    mutex_unlock(&priv->acpi_lock);
    return ret;
}

static u32 i801_func(struct i2c_adapter *adap)
{
    struct i801_priv *priv = i2c_get_adapdata(adap);
    u32 caps = I2C_FUNC_SMBUS_QUICK | I2C_FUNC_SMBUS_BYTE | I2C_FUNC_SMBUS_BYTE_DATA |
               I2C_FUNC_SMBUS_WORD_DATA | I2C_FUNC_SMBUS_PROC_CALL | I2C_FUNC_SMBUS_BLOCK_DATA |
               I2C_FUNC_SMBUS_WRITE_I2C_BLOCK;
    if (priv->features & FEATURE_I2C_BLOCK_READ) caps |= I2C_FUNC_SMBUS_READ_I2C_BLOCK;
    if (priv->features & FEATURE_BLOCK_PROC) caps |= I2C_FUNC_SMBUS_BLOCK_PROC_CALL;
    if (priv->features & FEATURE_SMBUS_PEC) caps |= I2C_FUNC_SMBUS_PEC;
    if (priv->features & FEATURE_HOST_NOTIFY) caps |= I2C_FUNC_SMBUS_HOST_NOTIFY;
    return caps;
}

static const struct i2c_algorithm smbus_algorithm = {
    .smbus_xfer = i801_access, .functionality = i801_func,
};

static void i801_enable_host_notify(struct i801_priv *priv)
{
    if (!(priv->features & FEATURE_HOST_NOTIFY)) return;
    i801_write(priv, SMBSLVCMD, priv->original_slvcmd | SMBSLVCMD_HST_NTFY_INTREN |
                                  SMBSLVCMD_SMBALERT_DISABLE);
    i801_write(priv, SMBSLVSTS, SMBSLVSTS_HST_NTFY_STS);
}

static void i801_restore_regs(struct i801_priv *priv)
{
    if (priv->features & FEATURE_HOST_NOTIFY)
        i801_write(priv, SMBSLVCMD, priv->original_slvcmd);
    i801_write(priv, SMBHSTCNT, priv->original_hstcnt);
    pci_write_config_byte(priv->pci_dev, SMBHSTCFG, priv->original_hstcfg);
}

static int i801_setup_hstcfg(struct i801_priv *priv)
{
    u8 cfg = priv->original_hstcfg | SMBHSTCFG_HST_EN;
    cfg &= ~SMBHSTCFG_I2C_EN;
    return pci_write_config_byte(priv->pci_dev, SMBHSTCFG, cfg) ? -EIO : 0;
}

#ifdef CONFIG_ACPI
static acpi_status i801_acpi_io_handler(u32 function, acpi_physical_address addr, u32 bits,
                                         u64 *value, void *context, void *region)
{
    (void)region;
    struct i801_priv *priv = context;
    struct pci_dev *pdev = priv->pci_dev;
    mutex_lock(&priv->acpi_lock);
    if (!priv->acpi_reserved && addr >= priv->smba && addr <= pci_resource_end(pdev, SMBBAR)) {
        priv->acpi_reserved = true;
        pm_runtime_get_sync(&pdev->dev);
        dev_warn(&pdev->dev, "Firmware accessed SMBus ports, disabling driver transfers\\n");
    }
    acpi_status status;
    if ((function & ACPI_IO_MASK) == ACPI_READ) {
        u32 port_value;
        status = acpi_os_read_port(addr, &port_value, bits);
        if (ACPI_SUCCESS(status)) *value = port_value;
    } else {
        status = acpi_os_write_port(addr, *value, bits);
    }
    mutex_unlock(&priv->acpi_lock);
    return status;
}

static void i801_acpi_remove(void *context)
{
    struct i801_priv *priv = context;
    acpi_handle handle = ACPI_HANDLE(&priv->pci_dev->dev);
    acpi_remove_address_space_handler(handle, ACPI_ADR_SPACE_SYSTEM_IO, i801_acpi_io_handler);
    if (priv->acpi_reserved) pm_runtime_put_noidle(&priv->pci_dev->dev);
}

static int i801_acpi_probe(struct i801_priv *priv)
{
    struct device *dev = &priv->pci_dev->dev;
    acpi_handle handle = ACPI_HANDLE(dev);
    if (!handle) return 0;
    acpi_status status = acpi_install_address_space_handler(handle, ACPI_ADR_SPACE_SYSTEM_IO,
                                                            i801_acpi_io_handler, NULL, priv);
    if (ACPI_FAILURE(status)) return -EBUSY;
    return devm_add_action_or_reset(dev, i801_acpi_remove, priv);
}
#endif

static int i801_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    struct device *dev = &pdev->dev;
    struct i801_priv *priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
    if (!priv) return -ENOMEM;
    priv->pci_dev = pdev;
    priv->features = id->driver_data & ~disable_features;
    if (!(priv->features & FEATURE_BLOCK_BUFFER)) priv->features &= ~FEATURE_BLOCK_PROC;
    mutex_init(&priv->acpi_lock);
    pci_set_drvdata(pdev, priv);

    int ret = pcim_enable_device(pdev);
    if (ret) return ret;
    if (!(pci_resource_flags(pdev, SMBBAR) & IORESOURCE_IO) ||
        !pci_resource_start(pdev, SMBBAR) || pci_resource_len(pdev, SMBBAR) < 8)
        return -ENODEV;
    ret = pcim_request_region(pdev, SMBBAR, "i801_smbus");
    if (ret) return dev_err_probe(dev, ret, "SMBus I/O ports unavailable\n");
    priv->smba = pci_resource_start(pdev, SMBBAR);
#ifdef CONFIG_ACPI
    ret = i801_acpi_probe(priv);
    if (ret) return dev_err_probe(dev, ret, "SMBus firmware resource conflict\\n");
#endif
    if (pci_read_config_byte(pdev, SMBHSTCFG, &priv->original_hstcfg)) return -EIO;
    ret = i801_setup_hstcfg(priv);
    if (ret) return ret;
    priv->original_hstcnt = i801_read(priv, SMBHSTCNT) & ~SMBHSTCNT_KILL;
    if (pci_resource_len(pdev, SMBBAR) <= SMBNTFDADD) priv->features &= ~FEATURE_HOST_NOTIFY;
    if (pci_resource_len(pdev, SMBBAR) <= SMBAUXCTL)
        priv->features &= ~(FEATURE_SMBUS_PEC | FEATURE_BLOCK_BUFFER | FEATURE_BLOCK_PROC);
    if (priv->features & (FEATURE_SMBUS_PEC | FEATURE_BLOCK_BUFFER))
        i801_aux(priv, SMBAUXCTL_E32B | SMBAUXCTL_CRC, false);
    if (!pdev->irq || (priv->original_hstcfg & SMBHSTCFG_SMB_SMI_EN))
        priv->features &= ~FEATURE_IRQ;
    if (priv->features & FEATURE_IRQ) {
        init_completion(&priv->done);
        ret = devm_request_irq(dev, pdev->irq, i801_isr, IRQF_SHARED, "i801_smbus", priv);
        if (ret) priv->features &= ~FEATURE_IRQ;
    }
    if (!(priv->features & FEATURE_IRQ)) priv->features &= ~FEATURE_HOST_NOTIFY;
    if (priv->features & FEATURE_HOST_NOTIFY) {
        priv->original_slvcmd = i801_read(priv, SMBSLVCMD);
        i801_enable_host_notify(priv);
    }

    struct i2c_adapter *adap = &priv->adapter;
    adap->owner = THIS_MODULE;
    adap->algo = &smbus_algorithm;
    adap->dev.parent = dev;
    device_set_node(&adap->dev, dev_fwnode(dev));
    adap->class = I2C_CLASS_HWMON;
    adap->retries = 3;
    adap->timeout = HZ / 5;
    snprintf(adap->name, sizeof(adap->name), "SMBus %s adapter at %04lx",
             priv->features & FEATURE_IDF ? "I801 IDF" : "I801", priv->smba);
    i2c_set_adapdata(adap, priv);
    ret = i2c_add_adapter(adap);
    if (ret) {
        i801_restore_regs(priv);
        return ret;
    }
    pm_runtime_set_autosuspend_delay(dev, 1000);
    pm_runtime_use_autosuspend(dev);
    pm_runtime_put_autosuspend(dev);
    pm_runtime_allow(dev);
    dev_info(dev, "SMBus using %s\n", priv->features & FEATURE_IRQ ? "PCI interrupt" : "polling");
    return 0;
}

static void i801_remove(struct pci_dev *pdev)
{
    struct i801_priv *priv = pci_get_drvdata(pdev);
    pm_runtime_get_noresume(&pdev->dev);
    if (priv->features & FEATURE_HOST_NOTIFY) {
        i801_write(priv, SMBSLVCMD, priv->original_slvcmd & ~SMBSLVCMD_HST_NTFY_INTREN);
        synchronize_irq(pdev->irq);
    }
    i2c_del_adapter(&priv->adapter);
    i801_restore_regs(priv);
}

static void i801_shutdown(struct pci_dev *pdev)
{
    i801_restore_regs(pci_get_drvdata(pdev));
}

static int i801_suspend(struct device *dev)
{
    i801_restore_regs(dev_get_drvdata(dev));
    return 0;
}

static int i801_resume(struct device *dev)
{
    struct i801_priv *priv = dev_get_drvdata(dev);
    int ret = i801_setup_hstcfg(priv);
    if (!ret) i801_enable_host_notify(priv);
    return ret;
}

static DEFINE_SIMPLE_DEV_PM_OPS(i801_pm_ops, i801_suspend, i801_resume);

#define I801_ID(id, caps) { PCI_DEVICE(PCI_VENDOR_ID_INTEL, id), .driver_data = (caps) }
#define ICH5_ID(id) I801_ID(id, FEATURES_ICH5)
static const struct pci_device_id i801_ids[] = {
    I801_ID(0x2413, 0), I801_ID(0x2423, 0), I801_ID(0x2443, 0),
    I801_ID(0x2483, FEATURE_HOST_NOTIFY), I801_ID(0x24c3, FEATURES_ICH4),
    I801_ID(0x1d70, FEATURES_ICH5 | FEATURE_IDF), I801_ID(0x1d71, FEATURES_ICH5 | FEATURE_IDF),
    I801_ID(0x1d72, FEATURES_ICH5 | FEATURE_IDF), I801_ID(0x8d7d, FEATURES_ICH5 | FEATURE_IDF),
    I801_ID(0x8d7e, FEATURES_ICH5 | FEATURE_IDF), I801_ID(0x8d7f, FEATURES_ICH5 | FEATURE_IDF),
    ICH5_ID(0x02a3), ICH5_ID(0x06a3), ICH5_ID(0x0f12), ICH5_ID(0x18df),
    ICH5_ID(0x19df), ICH5_ID(0x1bc9), ICH5_ID(0x1c22), ICH5_ID(0x1d22),
    ICH5_ID(0x1e22), ICH5_ID(0x1f3c), ICH5_ID(0x2292), ICH5_ID(0x2330),
    ICH5_ID(0x23b0), ICH5_ID(0x24d3), ICH5_ID(0x25a4), ICH5_ID(0x266a),
    ICH5_ID(0x269b), ICH5_ID(0x27da), ICH5_ID(0x283e), ICH5_ID(0x2930),
    ICH5_ID(0x31d4), ICH5_ID(0x34a3), ICH5_ID(0x38a3), ICH5_ID(0x3a30),
    ICH5_ID(0x3a60), ICH5_ID(0x3b30), ICH5_ID(0x43a3), ICH5_ID(0x4b23),
    ICH5_ID(0x4da3), ICH5_ID(0x5032), ICH5_ID(0x51a3), ICH5_ID(0x54a3),
    ICH5_ID(0x5796), ICH5_ID(0x5ad4), ICH5_ID(0x7722), ICH5_ID(0x7a23),
    ICH5_ID(0x7aa3), ICH5_ID(0x7e22), ICH5_ID(0x7f23), ICH5_ID(0x8c22),
    ICH5_ID(0x8ca2), ICH5_ID(0x8d22), ICH5_ID(0x9c22), ICH5_ID(0x9ca2),
    ICH5_ID(0x9d23), ICH5_ID(0x9da3), ICH5_ID(0xa0a3), ICH5_ID(0xa123),
    ICH5_ID(0xa1a3), ICH5_ID(0xa223), ICH5_ID(0xa2a3), ICH5_ID(0xa323),
    ICH5_ID(0xa3a3), ICH5_ID(0xae22), { }
};
MODULE_DEVICE_TABLE(pci, i801_ids);

static struct pci_driver i801_driver = {
    .name = "i801_smbus", .id_table = i801_ids, .probe = i801_probe, .remove = i801_remove,
    .shutdown = i801_shutdown, .driver = { .pm = pm_sleep_ptr(&i801_pm_ops) },
};
module_pci_driver(i801_driver);
MODULE_DESCRIPTION("Intel ICH and PCH SMBus host controller");
MODULE_LICENSE("Apache-2.0");
