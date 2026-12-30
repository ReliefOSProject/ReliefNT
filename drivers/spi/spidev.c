/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/acpi.h>
#include <linux/cdev.h>
#include <linux/device/class.h>
#include <linux/idr.h>
#include <linux/init.h>
#include <linux/moduleparam.h>
#include <linux/spi/spi.h>
#include <linux/uaccess.h>
#include <uapi/linux/spi/spidev.h>

#define SPIDEV_MAJOR 153
#define N_SPI_MINORS 32
#define SPI_MODE_MASK (SPI_MODE_USER_MASK & ~(SPI_CS_WORD | SPI_MOSI_IDLE_HIGH))
static unsigned int bufsiz = 4096;
module_param(bufsiz, uint, 0444);
MODULE_PARM_DESC(bufsiz, "Maximum bytes per direction in a message");

static DEFINE_IDA(spidev_minors);
static const struct class spidev_class = { .name = "spidev" };
struct spidev_data {
    struct device dev;
    struct cdev cdev;
    struct mutex buf_lock;
    struct spi_device *spi;
    unsigned int users;
    u8 *tx_buffer, *rx_buffer;
    u32 speed_hz;
};

static int spidev_open(struct inode *inode, struct file *file)
{
    struct spidev_data *data = container_of(inode->i_cdev, struct spidev_data, cdev);
    mutex_lock(&data->buf_lock);
    int ret = 0;
    if (!data->spi) ret = -ENXIO;
    else if (!data->users) {
        data->tx_buffer = kmalloc(bufsiz, GFP_KERNEL);
        data->rx_buffer = kmalloc(bufsiz, GFP_KERNEL);
        if (!data->tx_buffer || !data->rx_buffer) {
            kfree(data->tx_buffer);
            kfree(data->rx_buffer);
            data->tx_buffer = data->rx_buffer = NULL;
            ret = -ENOMEM;
        }
    }
    if (!ret) {
        ++data->users;
        file->private_data = data;
        nonseekable_open(inode, file);
    }
    mutex_unlock(&data->buf_lock);
    return ret;
}

static int spidev_release(struct inode *inode, struct file *file)
{
    (void)inode;
    struct spidev_data *data = file->private_data;
    mutex_lock(&data->buf_lock);
    if (!--data->users) {
        kfree(data->tx_buffer);
        kfree(data->rx_buffer);
        data->tx_buffer = data->rx_buffer = NULL;
        if (data->spi) data->speed_hz = data->spi->max_speed_hz;
    }
    mutex_unlock(&data->buf_lock);
    return 0;
}

static ssize_t spidev_transfer(struct spidev_data *data, void __user *buf, size_t count, bool read)
{
    if (count > bufsiz) return -EMSGSIZE;
    if (!data->spi) return -ESHUTDOWN;
    struct spi_transfer xfer = { .len = count, .speed_hz = data->speed_hz };
    if (read) xfer.rx_buf = data->rx_buffer;
    else {
        if (copy_from_user(data->tx_buffer, buf, count)) return -EFAULT;
        xfer.tx_buf = data->tx_buffer;
    }
    struct spi_message msg;
    spi_message_init_with_transfers(&msg, &xfer, 1);
    int ret = spi_sync(data->spi, &msg);
    if (ret) return ret;
    if (!read) return msg.actual_length;
    unsigned long missing = copy_to_user(buf, data->rx_buffer, msg.actual_length);
    if (missing && missing == msg.actual_length) return -EFAULT;
    return msg.actual_length - missing;
}

static ssize_t spidev_read(struct file *file, char __user *buf, size_t count, loff_t *off)
{
    (void)off;
    struct spidev_data *data = file->private_data;
    mutex_lock(&data->buf_lock);
    ssize_t ret = spidev_transfer(data, buf, count, true);
    mutex_unlock(&data->buf_lock);
    return ret;
}

static ssize_t spidev_write(struct file *file, const char __user *buf, size_t count, loff_t *off)
{
    (void)off;
    struct spidev_data *data = file->private_data;
    mutex_lock(&data->buf_lock);
    ssize_t ret = spidev_transfer(data, (void __user *)buf, count, false);
    mutex_unlock(&data->buf_lock);
    return ret;
}

/* Validate and stage the complete vector before the first clock edge. Each
 * direction owns a separate contiguous region for the duration of spi_sync. */
static int spidev_message(struct spidev_data *data, unsigned int cmd, void __user *arg)
{
    if (_IOC_NR(cmd) || _IOC_DIR(cmd) != _IOC_WRITE) return -ENOTTY;
    size_t size = _IOC_SIZE(cmd);
    if (size % sizeof(struct spi_ioc_transfer)) return -EINVAL;
    if (!size) return 0;
    unsigned int n = size / sizeof(struct spi_ioc_transfer);
    struct spi_ioc_transfer *io = kmalloc(size, GFP_KERNEL);
    if (!io) return -ENOMEM;
    int ret = -EFAULT;
    struct spi_transfer *xfers = NULL;
    if (copy_from_user(io, arg, size)) goto out;
    xfers = kcalloc(n, sizeof(*xfers), GFP_KERNEL);
    if (!xfers) { ret = -ENOMEM; goto out; }
    size_t tx = 0, rx = 0;
    unsigned int total = 0;
    for (unsigned int i = 0; i < n; ++i) {
        struct spi_ioc_transfer *u = &io[i];
        struct spi_transfer *t = &xfers[i];
        ret = -EMSGSIZE;
        if (u->len > __INT_MAX__ - total) goto out;
        total += u->len;
        size_t padded = (u->len + sizeof(u64) - 1) & ~(sizeof(u64) - 1);
        if (u->rx_buf) {
            if (padded > bufsiz - rx) goto out;
            t->rx_buf = data->rx_buffer + rx;
            rx += padded;
        }
        if (u->tx_buf) {
            if (padded > bufsiz - tx) goto out;
            if (copy_from_user(data->tx_buffer + tx, (const void __user *)u->tx_buf, u->len)) {
                ret = -EFAULT;
                goto out;
            }
            t->tx_buf = data->tx_buffer + tx;
            tx += padded;
        }
        t->len = u->len;
        t->bits_per_word = u->bits_per_word;
        t->cs_change = !!u->cs_change;
        t->tx_nbits = u->tx_nbits;
        t->rx_nbits = u->rx_nbits;
        t->speed_hz = u->speed_hz ? u->speed_hz : data->speed_hz;
        t->delay = (struct spi_delay){ u->delay_usecs, SPI_DELAY_UNIT_USECS };
        t->word_delay = (struct spi_delay){ u->word_delay_usecs, SPI_DELAY_UNIT_USECS };
    }
    ret = spi_sync_transfer(data->spi, xfers, n);
    if (ret) goto out;
    for (unsigned int i = 0; i < n; ++i)
        if (io[i].rx_buf && copy_to_user((void __user *)io[i].rx_buf, xfers[i].rx_buf, io[i].len)) {
            ret = -EFAULT;
            goto out;
        }
    ret = total;
out:
    kfree(xfers);
    kfree(io);
    return ret;
}

static long spidev_config(struct spidev_data *data, unsigned int cmd, void __user *arg)
{
    struct spi_device *spi = data->spi;
    u32 mode = spi->mode, value;
    u8 bits = spi->bits_per_word;
    bool gpio = spi->controller->use_gpio_descriptors && spi_get_csgpiod(spi, 0);
    switch (cmd) {
    case SPI_IOC_RD_MODE:
    case SPI_IOC_RD_MODE32:
        value = mode & SPI_MODE_MASK;
        if (gpio) value &= ~SPI_CS_HIGH;
        return copy_to_user(arg, &value, _IOC_SIZE(cmd)) ? -EFAULT : 0;
    case SPI_IOC_RD_LSB_FIRST:
        return put_user(!!(mode & SPI_LSB_FIRST), (u8 __user *)arg);
    case SPI_IOC_RD_BITS_PER_WORD:
        return put_user(bits, (u8 __user *)arg);
    case SPI_IOC_RD_MAX_SPEED_HZ:
        return put_user(data->speed_hz, (u32 __user *)arg);
    case SPI_IOC_WR_MODE:
    case SPI_IOC_WR_MODE32:
        value = 0;
        if (copy_from_user(&value, arg, _IOC_SIZE(cmd))) return -EFAULT;
        if (value & ~SPI_MODE_MASK) return -EINVAL;
        if (gpio) value |= SPI_CS_HIGH;
        spi->mode = (mode & ~SPI_MODE_MASK) | value;
        break;
    case SPI_IOC_WR_LSB_FIRST: {
        u8 lsb;
        if (get_user(lsb, (u8 __user *)arg)) return -EFAULT;
        spi->mode = lsb ? mode | SPI_LSB_FIRST : mode & ~SPI_LSB_FIRST;
        break;
    }
    case SPI_IOC_WR_BITS_PER_WORD: {
        u8 bpw;
        if (get_user(bpw, (u8 __user *)arg)) return -EFAULT;
        spi->bits_per_word = bpw;
        break;
    }
    case SPI_IOC_WR_MAX_SPEED_HZ: {
        if (get_user(value, (u32 __user *)arg)) return -EFAULT;
        if (!value) return -EINVAL;
        u32 old = spi->max_speed_hz;
        spi->max_speed_hz = value;
        int ret = spi_setup(spi);
        if (!ret) data->speed_hz = value;
        spi->max_speed_hz = old;
        return ret;
    }
    default:
        return spidev_message(data, cmd, arg);
    }
    int ret = spi_setup(spi);
    if (ret) {
        spi->mode = mode;
        spi->bits_per_word = bits;
    }
    return ret;
}

static long spidev_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    if (_IOC_TYPE(cmd) != SPI_IOC_MAGIC) return -ENOTTY;
    struct spidev_data *data = file->private_data;
    mutex_lock(&data->buf_lock);
    long ret = data->spi ? spidev_config(data, cmd, (void __user *)arg) : -ESHUTDOWN;
    mutex_unlock(&data->buf_lock);
    return ret;
}

static const struct file_operations spidev_fops = {
    .owner = THIS_MODULE, .open = spidev_open, .release = spidev_release,
    .read = spidev_read, .write = spidev_write, .unlocked_ioctl = spidev_ioctl,
};

static void spidev_free(struct device *dev)
{
    kfree(container_of(dev, struct spidev_data, dev));
}

static int spidev_probe(struct spi_device *spi)
{
    int id = ida_alloc_max(&spidev_minors, N_SPI_MINORS - 1, GFP_KERNEL);
    if (id < 0) return id == -ENOSPC ? -ENODEV : id;
    struct spidev_data *data = kzalloc(sizeof(*data), GFP_KERNEL);
    if (!data) {
        ida_free(&spidev_minors, id);
        return -ENOMEM;
    }
    mutex_init(&data->buf_lock);
    data->spi = spi;
    data->speed_hz = spi->max_speed_hz;
    device_initialize(&data->dev);
    data->dev.parent = &spi->dev;
    data->dev.class = &spidev_class;
    data->dev.release = spidev_free;
    data->dev.devt = MKDEV(SPIDEV_MAJOR, id);
    int ret = dev_set_name(&data->dev, "spidev%d.%u", spi->controller->bus_num,
                           spi_get_chipselect(spi, 0));
    if (!ret) {
        cdev_init(&data->cdev, &spidev_fops);
        data->cdev.owner = THIS_MODULE;
        ret = cdev_device_add(&data->cdev, &data->dev);
    }
    if (ret) {
        ida_free(&spidev_minors, id);
        put_device(&data->dev);
    } else spi_set_drvdata(spi, data);
    return ret;
}

static void spidev_remove(struct spi_device *spi)
{
    struct spidev_data *data = spi_get_drvdata(spi);
    mutex_lock(&data->buf_lock);
    data->spi = NULL;
    mutex_unlock(&data->buf_lock);
    cdev_device_del(&data->cdev, &data->dev);
    ida_free(&spidev_minors, MINOR(data->dev.devt));
    put_device(&data->dev);
}

/* Binding is restricted to the device IDs in the v6.12 spidev table. */
static const struct spi_device_id spidev_spi_ids[] = {
    { .name = "bh2228fv" }, { .name = "dh2228fv" }, { .name = "jg10309-01" }, { .name = "ltc2488" },
    { .name = "sx1301" }, { .name = "bk4" }, { .name = "dhcom-board" }, { .name = "m53cpld" },
    { .name = "spi-petra" }, { .name = "spi-authenta" }, { .name = "em3581" }, { .name = "si3210" }, {},
};
MODULE_DEVICE_TABLE(spi, spidev_spi_ids);
static const struct acpi_device_id spidev_acpi_ids[] = {
    { .id = "SPT0001" }, { .id = "SPT0002" }, { .id = "SPT0003" }, {},
};
MODULE_DEVICE_TABLE(acpi, spidev_acpi_ids);
static struct spi_driver spidev_spi_driver = {
    .driver = { .name = "spidev", .acpi_match_table = spidev_acpi_ids },
    .id_table = spidev_spi_ids, .probe = spidev_probe, .remove = spidev_remove,
};

static int __init spidev_init(void)
{
    int rc = register_chrdev_region(MKDEV(SPIDEV_MAJOR, 0), N_SPI_MINORS, "spi");
    if (rc) return rc;
    rc = class_register(&spidev_class);
    if (!rc) {
        rc = spi_register_driver(&spidev_spi_driver);
        if (!rc) return 0;
        class_unregister(&spidev_class);
    }
    unregister_chrdev_region(MKDEV(SPIDEV_MAJOR, 0), N_SPI_MINORS);
    return rc;
}

static void __exit spidev_exit(void)
{
    spi_unregister_driver(&spidev_spi_driver);
    class_unregister(&spidev_class);
    unregister_chrdev_region(MKDEV(SPIDEV_MAJOR, 0), N_SPI_MINORS);
    ida_destroy(&spidev_minors);
}
module_init(spidev_init);
module_exit(spidev_exit);
MODULE_LICENSE("Apache-2.0");
MODULE_DESCRIPTION("SPI userspace device interface");
