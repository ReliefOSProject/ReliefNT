/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/cdev.h>
#include <linux/compiler.h>
#include <linux/i2c.h>
#include <linux/i2c-dev.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/notifier.h>
#include <linux/sprintf.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#define I2C_MINORS (MINORMASK + 1)
#define I2C_DEV_MAX_LEN 8192

struct i2c_dev {
    struct i2c_adapter *adap;
    struct device dev;
    struct cdev cdev;
};

static ssize_t name_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    struct i2c_dev *entry = container_of(dev, struct i2c_dev, dev);
    return sysfs_emit(buf, "%s\n", entry->adap->name);
}
static DEVICE_ATTR_RO(name);
static struct attribute *i2c_dev_attrs[] = { &dev_attr_name.attr, NULL };
ATTRIBUTE_GROUPS(i2c_dev);

static const struct class i2c_dev_class = { .name = "i2c-dev", .dev_groups = i2c_dev_groups };

static int i2cdev_open(struct inode *inode, struct file *file)
{
    struct i2c_adapter *adap = i2c_get_adapter(iminor(inode));
    if (!adap) return -ENODEV;
    struct i2c_client *client = kzalloc(sizeof(*client), GFP_KERNEL);
    if (!client) {
        i2c_put_adapter(adap);
        return -ENOMEM;
    }
    /* The anonymous client belongs to this open file, never to the bus. */
    snprintf(client->name, sizeof(client->name), "i2c-dev %d", adap->nr);
    client->adapter = adap;
    file->private_data = client;
    return nonseekable_open(inode, file);
}

static int i2cdev_release(struct inode *inode, struct file *file)
{
    (void)inode;
    struct i2c_client *client = file->private_data;
    i2c_put_adapter(client->adapter);
    kfree(client);
    return 0;
}

static ssize_t i2cdev_read(struct file *file, char __user *buf, size_t count, loff_t *pos)
{
    (void)pos;
    if (count > I2C_DEV_MAX_LEN) count = I2C_DEV_MAX_LEN;
    char *tmp = kmalloc(count, GFP_KERNEL);
    if (!tmp) return -ENOMEM;
    int ret = i2c_master_recv(file->private_data, tmp, count);
    if (ret > 0 && copy_to_user(buf, tmp, ret)) ret = -EFAULT;
    kfree(tmp);
    return ret;
}

static ssize_t i2cdev_write(struct file *file, const char __user *buf, size_t count, loff_t *pos)
{
    (void)pos;
    if (count > I2C_DEV_MAX_LEN) count = I2C_DEV_MAX_LEN;
    char *tmp = memdup_user(buf, count);
    if (IS_ERR(tmp)) return PTR_ERR(tmp);
    int ret = i2c_master_send(file->private_data, tmp, count);
    kfree(tmp);
    return ret;
}

static int i2cdev_check(struct device *dev, void *data)
{
    struct i2c_client *client = i2c_verify_client(dev);
    return client && client->addr == *(unsigned int *)data && dev->driver ? -EBUSY : 0;
}

static int i2cdev_check_mux_children(struct device *dev, void *data)
{
    if (i2c_verify_adapter(dev))
        return device_for_each_child(dev, data, i2cdev_check_mux_children);
    return i2cdev_check(dev, data);
}

static int i2cdev_check_addr(struct i2c_adapter *adap, unsigned int addr)
{
    for (struct i2c_adapter *parent = i2c_parent_is_i2c_adapter(adap); parent;
         parent = i2c_parent_is_i2c_adapter(parent)) {
        int ret = device_for_each_child(&parent->dev, &addr, i2cdev_check);
        if (ret) return ret;
    }
    return device_for_each_child(&adap->dev, &addr, i2cdev_check_mux_children);
}

static int i2cdev_ioctl_rdwr(struct i2c_client *client, struct i2c_msg *msgs, unsigned int n)
{
    struct {
        u8 __user *ptr;
        u16 capacity;
    } *user = kcalloc(n, sizeof(*user), GFP_KERNEL);
    if (!user) return -ENOMEM;
    int ret = 0;
    unsigned int ready = 0;
    for (unsigned int i = 0; i < n; ++i) {
        struct i2c_msg *m = msgs + i;
        if (m->len > I2C_DEV_MAX_LEN) { ret = -EINVAL; break; }
        user[i].ptr = m->buf;
        user[i].capacity = m->len;
        m->buf = memdup_user(user[i].ptr, m->len);
        if (IS_ERR(m->buf)) { ret = PTR_ERR(m->buf); break; }
        ready++;
        m->flags |= I2C_M_DMA_SAFE;
        if (m->flags & I2C_M_RECV_LEN) {
            if (!(m->flags & I2C_M_RD) || !m->len || !m->buf[0] ||
                m->len < m->buf[0] + I2C_SMBUS_BLOCK_MAX) {
                ret = -EINVAL;
                break;
            }
            m->len = m->buf[0];
        }
    }
    if (!ret) ret = i2c_transfer(client->adapter, msgs, n);
    while (ready) {
        unsigned int i = --ready;
        if (ret >= 0 && (msgs[i].flags & I2C_M_RD)) {
            if (msgs[i].len > user[i].capacity) ret = -EPROTO;
            else if (copy_to_user(user[i].ptr, msgs[i].buf, msgs[i].len)) ret = -EFAULT;
        }
        kfree(msgs[i].buf);
    }
    kfree(user);
    return ret;
}

static int i2cdev_ioctl_smbus(struct i2c_client *client, const struct i2c_smbus_ioctl_data *arg)
{
    u32 op = arg->size;
    u8 rw = arg->read_write;
    if (op > I2C_SMBUS_I2C_BLOCK_DATA || rw > I2C_SMBUS_READ) return -EINVAL;
    if (op == I2C_SMBUS_QUICK || (op == I2C_SMBUS_BYTE && rw == I2C_SMBUS_WRITE))
        return i2c_smbus_xfer(client->adapter, client->addr, client->flags, rw,
                              arg->command, op, NULL);
    if (!arg->data) return -EINVAL;
    union i2c_smbus_data data = { 0 };
    size_t len = op <= I2C_SMBUS_BYTE_DATA ? sizeof(data.byte) :
                 op <= I2C_SMBUS_PROC_CALL ? sizeof(data.word) : sizeof(data.block);
    bool process = op == I2C_SMBUS_PROC_CALL || op == I2C_SMBUS_BLOCK_PROC_CALL;
    if ((process || rw == I2C_SMBUS_WRITE || op == I2C_SMBUS_I2C_BLOCK_DATA) &&
        copy_from_user(&data, arg->data, len)) return -EFAULT;
    if (op == I2C_SMBUS_I2C_BLOCK_BROKEN) {
        op = I2C_SMBUS_I2C_BLOCK_DATA;
        if (rw == I2C_SMBUS_READ) data.block[0] = I2C_SMBUS_BLOCK_MAX;
    }
    int ret = i2c_smbus_xfer(client->adapter, client->addr, client->flags, rw,
                             arg->command, op, &data);
    if (!ret && (rw == I2C_SMBUS_READ || process) && copy_to_user(arg->data, &data, len)) ret = -EFAULT;
    return ret;
}

static long i2cdev_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    struct i2c_client *client = file->private_data;
    struct i2c_adapter *adap = client->adapter;
    void __user *ptr = (void __user *)arg;
    switch (cmd) {
    case I2C_SLAVE:
    case I2C_SLAVE_FORCE:
        if (arg > ((client->flags & I2C_CLIENT_TEN) ? 0x3ffUL : 0x7fUL)) return -EINVAL;
        if (cmd == I2C_SLAVE && i2cdev_check_addr(adap, arg)) return -EBUSY;
        client->addr = arg;
        return 0;
    case I2C_TENBIT:
    case I2C_PEC: {
        u16 mask = cmd == I2C_TENBIT ? I2C_CLIENT_TEN : I2C_CLIENT_PEC;
        if (arg) client->flags |= mask;
        else client->flags &= ~mask;
        return 0;
    }
    case I2C_FUNCS:
        return put_user((unsigned long)i2c_get_functionality(adap), (unsigned long __user *)ptr);
    case I2C_RETRIES:
    case I2C_TIMEOUT:
        if (arg > INT32_MAX) return -EINVAL;
        if (cmd == I2C_RETRIES) WRITE_ONCE(adap->retries, (int)arg);
        else WRITE_ONCE(adap->timeout, (int)msecs_to_jiffies(arg * 10));
        return 0;
    case I2C_RDWR: {
        struct i2c_rdwr_ioctl_data req;
        if (copy_from_user(&req, ptr, sizeof(req))) return -EFAULT;
        if (!req.msgs || !req.nmsgs || req.nmsgs > I2C_RDWR_IOCTL_MAX_MSGS) return -EINVAL;
        struct i2c_msg *msgs = memdup_user(req.msgs, req.nmsgs * sizeof(*msgs));
        if (IS_ERR(msgs)) return PTR_ERR(msgs);
        int ret = i2cdev_ioctl_rdwr(client, msgs, req.nmsgs);
        kfree(msgs);
        return ret;
    }
    case I2C_SMBUS: {
        struct i2c_smbus_ioctl_data req;
        if (copy_from_user(&req, ptr, sizeof(req))) return -EFAULT;
        return i2cdev_ioctl_smbus(client, &req);
    }
    default:
        return -ENOTTY;
    }
}

static const struct file_operations i2cdev_fops = {
    .owner = THIS_MODULE, .open = i2cdev_open, .release = i2cdev_release,
    .read = i2cdev_read, .write = i2cdev_write, .unlocked_ioctl = i2cdev_ioctl,
};

static void i2cdev_release_device(struct device *dev)
{
    kfree(container_of(dev, struct i2c_dev, dev));
}

static int i2cdev_attach_adapter(struct device *dev, void *data)
{
    (void)data;
    struct i2c_adapter *adap = i2c_verify_adapter(dev);
    if (!adap || (unsigned int)adap->nr >= I2C_MINORS) return 0;
    struct i2c_dev *entry = kzalloc(sizeof(*entry), GFP_KERNEL);
    if (!entry) return -ENOMEM;
    entry->adap = adap;
    device_initialize(&entry->dev);
    entry->dev.parent = dev;
    entry->dev.class = &i2c_dev_class;
    entry->dev.devt = MKDEV(I2C_MAJOR, adap->nr);
    entry->dev.release = i2cdev_release_device;
    int ret = dev_set_name(&entry->dev, "i2c-%d", adap->nr);
    if (!ret) {
        cdev_init(&entry->cdev, &i2cdev_fops);
        entry->cdev.owner = THIS_MODULE;
        ret = cdev_device_add(&entry->cdev, &entry->dev);
    }
    if (ret) put_device(&entry->dev);
    return ret;
}

static int i2cdev_detach_adapter(struct device *dev, void *data)
{
    (void)data;
    struct i2c_adapter *adap = i2c_verify_adapter(dev);
    if (!adap) return 0;
    struct device *node = class_find_device_by_devt(&i2c_dev_class, MKDEV(I2C_MAJOR, adap->nr));
    if (!node) return 0;
    if (node->parent == dev) {
        struct i2c_dev *entry = container_of(node, struct i2c_dev, dev);
        cdev_device_del(&entry->cdev, node);
        put_device(node);
    }
    put_device(node);
    return 0;
}

static int i2cdev_notifier_call(struct notifier_block *nb, unsigned long event, void *data)
{
    (void)nb;
    if (event == BUS_NOTIFY_ADD_DEVICE) return notifier_from_errno(i2cdev_attach_adapter(data, NULL));
    if (event == BUS_NOTIFY_DEL_DEVICE) return notifier_from_errno(i2cdev_detach_adapter(data, NULL));
    return NOTIFY_DONE;
}

static struct notifier_block i2cdev_notifier = { .notifier_call = i2cdev_notifier_call };

static int __init i2c_dev_init(void)
{
    int ret = register_chrdev_region(MKDEV(I2C_MAJOR, 0), I2C_MINORS, "i2c");
    if (ret) return ret;
    ret = class_register(&i2c_dev_class);
    if (ret) goto release_region;
    ret = bus_register_notifier(&i2c_bus_type, &i2cdev_notifier);
    if (ret) goto release_class;
    i2c_for_each_dev(NULL, i2cdev_attach_adapter);
    return 0;
release_class:
    class_unregister(&i2c_dev_class);
release_region:
    unregister_chrdev_region(MKDEV(I2C_MAJOR, 0), I2C_MINORS);
    return ret;
}

static void __exit i2c_dev_exit(void)
{
    bus_unregister_notifier(&i2c_bus_type, &i2cdev_notifier);
    i2c_for_each_dev(NULL, i2cdev_detach_adapter);
    class_unregister(&i2c_dev_class);
    unregister_chrdev_region(MKDEV(I2C_MAJOR, 0), I2C_MINORS);
}
module_init(i2c_dev_init);
module_exit(i2c_dev_exit);
MODULE_DESCRIPTION("I2C character device interface");
MODULE_LICENSE("Apache-2.0");
