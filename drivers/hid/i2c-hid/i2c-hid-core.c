/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/delay.h>
#include <linux/hid.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/jiffies.h>
#include <linux/slab.h>
#include <linux/sprintf.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>
#include "i2c-hid.h"

enum i2c_hid_opcode {
    I2C_HID_RESET = 1,
    I2C_HID_GET_REPORT = 2,
    I2C_HID_SET_REPORT = 3,
    I2C_HID_SET_POWER = 8,
};
#define I2C_HID_STARTED 0
#define I2C_HID_RESET_PENDING 1
#define I2C_HID_PWR_ON 0
#define I2C_HID_PWR_SLEEP 1
#define I2C_HID_RECOVERY_ATTEMPTS 5
#define I2C_HID_RECOVERY_DELAY_MS 100

struct i2c_hid_desc {
    __le16 wHIDDescLength, bcdVersion;
    __le16 wReportDescLength, wReportDescRegister;
    __le16 wInputRegister, wMaxInputLength;
    __le16 wOutputRegister, wMaxOutputLength;
    __le16 wCommandRegister, wDataRegister;
    __le16 wVendorID, wProductID, wVersionID;
    __le32 reserved;
} __attribute__((packed));
_Static_assert(sizeof(struct i2c_hid_desc) == 30, "HID over I2C descriptor");

struct i2c_hid {
    struct i2c_client *client;
    struct hid_device *hid;
    struct i2c_hid_desc hdesc;
    u16 wHIDDescRegister;
    unsigned int bufsize;
    u8 *inbuf;
    unsigned long flags;
    struct completion wait;
    struct mutex reset_lock;
    /* Serialize input delivery and recovery. RESET ACK reads never take reset_lock. */
    struct mutex input_lock;
    struct delayed_work recovery_work;
    unsigned int recovery_attempts;
    bool ready, recovering;
    struct i2chid_ops *ops;
};

static int i2c_hid_xfer(struct i2c_hid *ihid, const u8 *out, size_t out_len, u8 *in, size_t in_len)
{
    struct i2c_client *client = ihid->client;
    struct i2c_msg msgs[2];
    u16 flags = client->flags & I2C_M_TEN;
    int n = 0;
    if (out_len > UINT16_MAX || in_len > UINT16_MAX)
        return -EINVAL;
    if (out_len)
        msgs[n++] = (struct i2c_msg){
            .addr = client->addr, .flags = flags, .len = out_len, .buf = (u8 *)out,
        };
    if (in_len)
        msgs[n++] = (struct i2c_msg){
            .addr = client->addr, .flags = flags | I2C_M_RD, .len = in_len, .buf = in,
        };
    int ret = i2c_transfer(client->adapter, msgs, n);
    return ret < 0 ? ret : ret == n ? 0 : -EIO;
}

static int i2c_hid_read_register(struct i2c_hid *ihid, u16 reg, void *data, size_t len)
{
    u8 addr[2];
    put_unaligned_le16(reg, addr);
    return i2c_hid_xfer(ihid, addr, sizeof(addr), data, len);
}

static int i2c_hid_fetch_hid_descriptor(struct i2c_hid *ihid)
{
    struct i2c_hid_desc *desc = &ihid->hdesc;
    int ret = i2c_hid_read_register(ihid, ihid->wHIDDescRegister, desc, sizeof(*desc));
    if (ret)
        return ret;
    if (le16_to_cpu(desc->wHIDDescLength) != sizeof(*desc) || le16_to_cpu(desc->bcdVersion) != 0x100)
        return -EPROTO;
    unsigned int size = le16_to_cpu(desc->wMaxInputLength);
    if (size < 3 || size > HID_MAX_BUFFER_SIZE + 2)
        return -EINVAL;
    ihid->bufsize = size;
    return 0;
}

static unsigned int i2c_hid_encode(struct i2c_hid *ihid, u8 *buf, u8 cmd, u8 type, u8 id)
{
    unsigned int n = 4;
    put_unaligned_le16(le16_to_cpu(ihid->hdesc.wCommandRegister), buf);
    buf[2] = (type << 4) | (id < 15 ? id : 15);
    buf[3] = cmd;
    if (id >= 15)
        buf[n++] = id;
    if (cmd == I2C_HID_GET_REPORT || cmd == I2C_HID_SET_REPORT) {
        put_unaligned_le16(le16_to_cpu(ihid->hdesc.wDataRegister), buf + n);
        n += 2;
    }
    return n;
}

static int i2c_hid_set_power(struct i2c_hid *ihid, int state)
{
    u8 cmd[4];
    size_t n = i2c_hid_encode(ihid, cmd, I2C_HID_SET_POWER, 0, state);
    int ret = i2c_hid_xfer(ihid, cmd, n, NULL, 0);
    if (!ret && state == I2C_HID_PWR_ON)
        msleep(60);
    return ret;
}

static int i2c_hid_hwreset(struct i2c_hid *ihid)
{
    struct device *dev = &ihid->client->dev;
    u8 cmd[4];
    int ret = i2c_hid_set_power(ihid, I2C_HID_PWR_ON);
    if (ret)
        return dev_err_probe(dev, ret, "SET_POWER before RESET failed\n");
    reinit_completion(&ihid->wait);
    set_bit(I2C_HID_RESET_PENDING, &ihid->flags);
    unsigned int n = i2c_hid_encode(ihid, cmd, I2C_HID_RESET, 0, 0);
    ret = i2c_hid_xfer(ihid, cmd, n, NULL, 0);
    if (ret)
        dev_err_probe(dev, ret, "RESET command transfer failed\n");
    else if (!wait_for_completion_timeout(&ihid->wait, msecs_to_jiffies(1000)))
        ret = dev_err_probe(dev, -ETIMEDOUT, "no RESET completion IRQ within 1000 ms\n");
    if (ret) {
        clear_bit(I2C_HID_RESET_PENDING, &ihid->flags);
        i2c_hid_set_power(ihid, I2C_HID_PWR_SLEEP);
        return ret;
    }
    ret = i2c_hid_set_power(ihid, I2C_HID_PWR_ON);
    return ret ? dev_err_probe(dev, ret, "SET_POWER after RESET failed\n") : 0;
}

static void i2c_hid_recover(struct work_struct *work)
{
    struct i2c_hid *ihid = container_of(to_delayed_work(work), struct i2c_hid, recovery_work);

    mutex_lock(&ihid->input_lock);
    if (!ihid->ready)
        goto out;

    int ret = hid_reset_resume(ihid->hid);
    if (ret && ++ihid->recovery_attempts < I2C_HID_RECOVERY_ATTEMPTS) {
        unsigned int delay = I2C_HID_RECOVERY_DELAY_MS << (ihid->recovery_attempts - 1);
        schedule_delayed_work(&ihid->recovery_work, msecs_to_jiffies(delay));
    } else {
        if (ret)
            dev_warn(&ihid->client->dev, "reset recovery failed after %u attempts: %d\n",
                     ihid->recovery_attempts, ret);
        ihid->recovering = false;
    }
out:
    mutex_unlock(&ihid->input_lock);
}

static void i2c_hid_start_recovery(struct i2c_hid *ihid, unsigned int delay)
{
    if (!ihid->ready || ihid->recovering)
        return;
    ihid->recovering = true;
    ihid->recovery_attempts = 0;
    schedule_delayed_work(&ihid->recovery_work, msecs_to_jiffies(delay));
}

static int i2c_hid_get_input(struct i2c_hid *ihid)
{
    int ret = i2c_hid_xfer(ihid, NULL, 0, ihid->inbuf, ihid->bufsize);
    if (ret) {
        if (test_bit(I2C_HID_STARTED, &ihid->flags) &&
            !test_bit(I2C_HID_RESET_PENDING, &ihid->flags))
            i2c_hid_start_recovery(ihid, I2C_HID_RECOVERY_DELAY_MS);
        return ret;
    }
    unsigned int n = get_unaligned_le16(ihid->inbuf);
    if (!n) {
        if (test_and_clear_bit(I2C_HID_RESET_PENDING, &ihid->flags))
            complete(&ihid->wait);
        else
            i2c_hid_start_recovery(ihid, 0);
        return 0;
    }
    if (n < 3 || n > ihid->bufsize)
        return -EPROTO;
    if (!ihid->recovering && test_bit(I2C_HID_STARTED, &ihid->flags))
        return hid_input_report(ihid->hid, HID_INPUT_REPORT, ihid->inbuf + 2, n - 2, 1);
    return 0;
}

static irqreturn_t i2c_hid_irq(int irq, void *data)
{
    (void)irq;
    struct i2c_hid *ihid = data;
    mutex_lock(&ihid->input_lock);
    i2c_hid_get_input(ihid);
    mutex_unlock(&ihid->input_lock);
    return IRQ_HANDLED;
}

static int i2c_hid_get_report(struct i2c_hid *ihid, u8 type, u8 id, u8 *buf, size_t len)
{
    if (type == HID_OUTPUT_REPORT || !len)
        return -EINVAL;
    u8 command[7];
    size_t n = i2c_hid_encode(ihid, command, I2C_HID_GET_REPORT, type + 1, id);
    size_t count = len - !id;
    u8 *response = kmalloc(count + 2, GFP_KERNEL);
    if (!response)
        return -ENOMEM;
    int ret = i2c_hid_xfer(ihid, command, n, response, count + 2);
    if (!ret) {
        unsigned int size = get_unaligned_le16(response);
        if (size < 2 || size > count + 2) {
            ret = -EPROTO;
        } else {
            if (!id)
                *buf++ = 0;
            memcpy(buf, response + 2, size - 2);
            ret = size - 2 + !id;
        }
    }
    kfree(response);
    return ret;
}

static int i2c_hid_set_or_send_report(struct i2c_hid *ihid, u8 type, const u8 *buf, size_t len,
                                       bool command)
{
    if (!len || type == HID_INPUT_REPORT)
        return -EINVAL;
    u8 id = buf[0];
    if (!command && !ihid->hdesc.wMaxOutputLength)
        return -ENOSYS;
    size_t size = len - !id;
    u8 *out = kmalloc(size + 9, GFP_KERNEL);
    if (!out)
        return -ENOMEM;
    size_t n;
    if (command)
        n = i2c_hid_encode(ihid, out, I2C_HID_SET_REPORT, type + 1, id);
    else {
        put_unaligned_le16(le16_to_cpu(ihid->hdesc.wOutputRegister), out);
        n = 2;
    }
    put_unaligned_le16(size + 2, out + n);
    memcpy(out + n + 2, buf + !id, size);
    int ret = i2c_hid_xfer(ihid, out, n + size + 2, NULL, 0);
    kfree(out);
    return ret ?: (int)len;
}

static int i2c_hid_raw_request(struct hid_device *hid, unsigned char id, u8 *buf, size_t len,
                                unsigned char type, int req)
{
    struct i2c_hid *ihid = i2c_get_clientdata(hid->driver_data);
    int ret;
    mutex_lock(&ihid->reset_lock);
    if (req == HID_REQ_GET_REPORT)
        ret = i2c_hid_get_report(ihid, type, id, buf, len);
    else if (req == HID_REQ_SET_REPORT && len && id == buf[0])
        ret = i2c_hid_set_or_send_report(ihid, type, buf, len, true);
    else
        ret = -EINVAL;
    mutex_unlock(&ihid->reset_lock);
    return ret;
}

static int i2c_hid_output_report(struct hid_device *hid, u8 *buf, size_t len)
{
    struct i2c_hid *ihid = i2c_get_clientdata(hid->driver_data);
    mutex_lock(&ihid->reset_lock);
    int ret = i2c_hid_set_or_send_report(ihid, HID_OUTPUT_REPORT, buf, len, false);
    mutex_unlock(&ihid->reset_lock);
    return ret;
}

static int i2c_hid_parse(struct hid_device *hid)
{
    struct i2c_hid *ihid = i2c_get_clientdata(hid->driver_data);
    unsigned int size = le16_to_cpu(ihid->hdesc.wReportDescLength);
    if (!size || size > HID_MAX_DESCRIPTOR_SIZE)
        return -EINVAL;
    u8 *desc = kmalloc(size, GFP_KERNEL);
    if (!desc)
        return -ENOMEM;
    mutex_lock(&ihid->reset_lock);
    int ret = i2c_hid_hwreset(ihid);
    if (!ret) {
        ret = i2c_hid_read_register(ihid, le16_to_cpu(ihid->hdesc.wReportDescRegister), desc, size);
        if (ret)
            dev_err_probe(&ihid->client->dev, ret, "report descriptor transfer failed\n");
    }
    mutex_unlock(&ihid->reset_lock);
    if (!ret)
        ret = hid_parse_report(hid, desc, size);
    kfree(desc);
    return ret;
}

static int i2c_hid_open(struct hid_device *hid)
{
    struct i2c_hid *ihid = i2c_get_clientdata(hid->driver_data);
    set_bit(I2C_HID_STARTED, &ihid->flags);
    return 0;
}

static void i2c_hid_close(struct hid_device *hid)
{
    struct i2c_hid *ihid = i2c_get_clientdata(hid->driver_data);
    clear_bit(I2C_HID_STARTED, &ihid->flags);
}

static const struct hid_ll_driver i2c_hid_ll_driver = {
    .parse = i2c_hid_parse,
    .open = i2c_hid_open,
    .close = i2c_hid_close,
    .raw_request = i2c_hid_raw_request,
    .output_report = i2c_hid_output_report,
};

int i2c_hid_core_probe(struct i2c_client *client, struct i2chid_ops *ops,
                       u16 hid_descriptor_address, u32 quirks)
{
    struct device *dev = &client->dev;
    if (client->irq <= 0)
        return dev_err_probe(dev, -EINVAL, "missing HID interrupt\n");
    if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
        return -EOPNOTSUPP;
    struct i2c_hid *ihid = devm_kzalloc(dev, sizeof(*ihid), GFP_KERNEL);
    if (!ihid)
        return -ENOMEM;
    ihid->ops = ops;
    ihid->client = client;
    ihid->wHIDDescRegister = hid_descriptor_address;
    mutex_init(&ihid->reset_lock);
    mutex_init(&ihid->input_lock);
    init_completion(&ihid->wait);
    INIT_DELAYED_WORK(&ihid->recovery_work, i2c_hid_recover);
    i2c_set_clientdata(client, ihid);
    int ret = ops->power_up ? ops->power_up(ops) : 0;
    if (ret)
        return ret;
    ret = i2c_hid_fetch_hid_descriptor(ihid);
    if (ret) {
        dev_err_probe(dev, ret, "HID descriptor read or validation failed\n");
        goto power_down;
    }
    ihid->inbuf = devm_kmalloc(dev, ihid->bufsize, GFP_KERNEL);
    if (!ihid->inbuf) {
        ret = -ENOMEM;
        goto power_down;
    }
    struct hid_device *hid = hid_allocate_device();
    if (IS_ERR(hid)) {
        ret = PTR_ERR(hid);
        goto power_down;
    }
    ihid->hid = hid;
    hid->driver_data = client;
    hid->ll_driver = &i2c_hid_ll_driver;
    hid->dev.parent = dev;
    hid->bus = BUS_I2C;
    hid->vendor = le16_to_cpu(ihid->hdesc.wVendorID);
    hid->product = le16_to_cpu(ihid->hdesc.wProductID);
    hid->version = le16_to_cpu(ihid->hdesc.wVersionID);
    hid->quirks = quirks;
    snprintf(hid->name, sizeof(hid->name), "%s %04X:%04X", client->name, hid->vendor, hid->product);
    strscpy(hid->phys, dev_name(dev), sizeof(hid->phys));
    unsigned long flags = IRQF_ONESHOT;
    if (!irq_get_trigger_type(client->irq))
        flags |= IRQF_TRIGGER_LOW;
    ret = devm_request_threaded_irq(dev, client->irq, NULL, i2c_hid_irq, flags, dev_name(dev), ihid);
    if (ret)
        goto destroy;
    ret = hid_add_device(hid);
    if (!ret) {
        mutex_lock(&ihid->input_lock);
        ihid->ready = true;
        mutex_unlock(&ihid->input_lock);
        return 0;
    }
    devm_free_irq(dev, client->irq, ihid);
destroy:
    hid_destroy_device(hid);
power_down:
    if (ops->power_down)
        ops->power_down(ops);
    return ret;
}
EXPORT_SYMBOL_GPL(i2c_hid_core_probe);

/* Quiesce recovery after the IRQ has been stopped and before destroying HID. */
static void i2c_hid_cancel_recovery(struct i2c_hid *ihid)
{
    mutex_lock(&ihid->input_lock);
    ihid->ready = false;
    ihid->recovering = false;
    mutex_unlock(&ihid->input_lock);
    cancel_delayed_work_sync(&ihid->recovery_work);
}

void i2c_hid_core_remove(struct i2c_client *client)
{
    struct i2c_hid *ihid = i2c_get_clientdata(client);
    devm_free_irq(&client->dev, client->irq, ihid);
    i2c_hid_cancel_recovery(ihid);
    hid_destroy_device(ihid->hid);
    if (ihid->ops->power_down)
        ihid->ops->power_down(ihid->ops);
}
EXPORT_SYMBOL_GPL(i2c_hid_core_remove);

void i2c_hid_core_shutdown(struct i2c_client *client)
{
    struct i2c_hid *ihid = i2c_get_clientdata(client);
    disable_irq(client->irq);
    i2c_hid_cancel_recovery(ihid);
    mutex_lock(&ihid->reset_lock);
    i2c_hid_set_power(ihid, I2C_HID_PWR_SLEEP);
    mutex_unlock(&ihid->reset_lock);
    if (ihid->ops->shutdown_tail)
        ihid->ops->shutdown_tail(ihid->ops);
}
EXPORT_SYMBOL_GPL(i2c_hid_core_shutdown);
