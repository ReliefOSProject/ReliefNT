/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/export.h>
#include <linux/jiffies.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include "i2c-core.h"

/** @brief Continue an SMBus packet error code over an address or payload. */
u8 i2c_smbus_pec(u8 crc, u8 *p, size_t count)
{
    while (count--) {
        crc ^= *p++;
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc << 1) ^ ((crc & 0x80) ? 7 : 0);
    }
    return crc;
}
EXPORT_SYMBOL(i2c_smbus_pec);

static u8 i2c_smbus_msg_pec(u8 crc, struct i2c_msg *msg)
{
    u8 address = i2c_8bit_addr_from_msg(msg);
    crc = i2c_smbus_pec(crc, &address, 1);
    return i2c_smbus_pec(crc, msg->buf, msg->len);
}

/* Called with the adapter segment locked. Process calls always return data
 * after a repeated START, even though the caller supplied a write request. */
static s32 i2c_smbus_xfer_emulated(struct i2c_adapter *adap, u16 addr, unsigned short flags,
                                    char rw, u8 cmd, int op, union i2c_smbus_data *data)
{
    u8 tx[I2C_SMBUS_BLOCK_MAX + 3] = { cmd };
    u8 rx[I2C_SMBUS_BLOCK_MAX + 2] = { 0 };
    bool read = rw == I2C_SMBUS_READ;
    bool pec = (flags & I2C_CLIENT_PEC) && op != I2C_SMBUS_QUICK && op != I2C_SMBUS_I2C_BLOCK_DATA;
    struct i2c_msg msgs[] = {
        { .addr = addr, .flags = flags, .buf = tx, .len = 1 },
        { .addr = addr, .flags = flags | I2C_M_RD, .buf = rx },
    };
    int first = 0, last = read ? 1 : 0;
    switch (op) {
    case I2C_SMBUS_QUICK:
        first = last;
        msgs[first].len = 0;
        break;
    case I2C_SMBUS_BYTE:
        if (read) {
            first = 1;
            msgs[1].len = 1;
        }
        break;
    case I2C_SMBUS_BYTE_DATA:
        if (read) msgs[1].len = 1;
        else tx[msgs[0].len++] = data->byte;
        break;
    case I2C_SMBUS_WORD_DATA:
    case I2C_SMBUS_PROC_CALL:
        if (!read || op == I2C_SMBUS_PROC_CALL) {
            put_unaligned_le16(data->word, tx + 1);
            msgs[0].len = 3;
        }
        if (read || op == I2C_SMBUS_PROC_CALL) {
            last = 1;
            msgs[1].len = 2;
        }
        break;
    case I2C_SMBUS_BLOCK_DATA:
    case I2C_SMBUS_BLOCK_PROC_CALL:
        if (!read || op == I2C_SMBUS_BLOCK_PROC_CALL) {
            if (data->block[0] > I2C_SMBUS_BLOCK_MAX) return -EINVAL;
            msgs[0].len = data->block[0] + 2;
            memcpy(tx + 1, data->block, data->block[0] + 1);
        }
        if (read || op == I2C_SMBUS_BLOCK_PROC_CALL) {
            last = 1;
            msgs[1].flags |= I2C_M_RECV_LEN;
            msgs[1].len = 1;
        }
        break;
    case I2C_SMBUS_I2C_BLOCK_DATA:
        if (data->block[0] > I2C_SMBUS_BLOCK_MAX) return -EINVAL;
        if (read) msgs[1].len = data->block[0];
        else {
            msgs[0].len = data->block[0] + 1;
            memcpy(tx + 1, data->block + 1, data->block[0]);
        }
        break;
    default:
        return -EOPNOTSUPP;
    }

    u8 crc = 0;
    if (pec) {
        if (!first) crc = i2c_smbus_msg_pec(0, &msgs[0]);
        if (!last) tx[msgs[0].len++] = crc;
        else ++msgs[1].len;
    }
    int count = last - first + 1;
    int ret = __i2c_transfer(adap, msgs + first, count);
    if (ret < 0) return ret;
    if (ret != count) return -EIO;
    if (!last || op == I2C_SMBUS_QUICK) return 0;
    if (msgs[1].len > sizeof(rx)) return -EPROTO;
    if (pec) {
        if (!msgs[1].len) return -EPROTO;
        --msgs[1].len;
        if (rx[msgs[1].len] != i2c_smbus_msg_pec(crc, &msgs[1])) return -EBADMSG;
    }
    switch (op) {
    case I2C_SMBUS_BYTE:
    case I2C_SMBUS_BYTE_DATA:
        data->byte = rx[0];
        break;
    case I2C_SMBUS_WORD_DATA:
    case I2C_SMBUS_PROC_CALL:
        data->word = get_unaligned_le16(rx);
        break;
    case I2C_SMBUS_I2C_BLOCK_DATA:
        memcpy(data->block + 1, rx, data->block[0]);
        break;
    default:
        if (!rx[0] || rx[0] > I2C_SMBUS_BLOCK_MAX || msgs[1].len != rx[0] + 1)
            return -EPROTO;
        memcpy(data->block, rx, rx[0] + 1);
        break;
    }
    return 0;
}

s32 __i2c_smbus_xfer(struct i2c_adapter *adap, u16 addr, unsigned short flags, char rw,
                     u8 cmd, int op, union i2c_smbus_data *data)
{
    int ret = __i2c_check_suspended(adap);
    if (ret) return ret;
    if (rw != I2C_SMBUS_READ && rw != I2C_SMBUS_WRITE) return -EINVAL;
    if (!data && op != I2C_SMBUS_QUICK && !(op == I2C_SMBUS_BYTE && rw == I2C_SMBUS_WRITE))
        return -EINVAL;
    flags &= I2C_CLIENT_PEC | I2C_CLIENT_TEN | I2C_CLIENT_SCCB;
    const struct i2c_algorithm *algo = adap->algo;
    __typeof__(*algo->smbus_xfer) *xfer = algo->smbus_xfer;
    if (i2c_in_atomic_xfer_mode()) {
        if (algo->smbus_xfer_atomic) xfer = algo->smbus_xfer_atomic;
        else if (algo->xfer_atomic) xfer = NULL;
    }
    if (xfer) {
        unsigned long deadline = jiffies + adap->timeout;
        for (int tries = 0; ; ++tries) {
            ret = xfer(adap, addr, flags, rw, cmd, op, data);
            if (ret != -EAGAIN || tries >= adap->retries || time_after(jiffies, deadline)) break;
        }
        if (ret != -EOPNOTSUPP || !algo->xfer) return ret;
    }
    return i2c_smbus_xfer_emulated(adap, addr, flags, rw, cmd, op, data);
}
EXPORT_SYMBOL(__i2c_smbus_xfer);

s32 i2c_smbus_xfer(struct i2c_adapter *adap, u16 addr, unsigned short flags, char rw,
                   u8 cmd, int op, union i2c_smbus_data *data)
{
    int ret = __i2c_lock_bus_helper(adap);
    if (ret) return ret;
    ret = __i2c_smbus_xfer(adap, addr, flags, rw, cmd, op, data);
    i2c_unlock_bus(adap, I2C_LOCK_SEGMENT);
    return ret;
}
EXPORT_SYMBOL(i2c_smbus_xfer);

static int smbus_client_xfer(const struct i2c_client *client, char rw, u8 cmd, int op,
                              union i2c_smbus_data *data)
{
    return i2c_smbus_xfer(client->adapter, client->addr, client->flags, rw, cmd, op, data);
}

s32 i2c_smbus_read_byte(const struct i2c_client *client)
{
    union i2c_smbus_data data;
    int ret = smbus_client_xfer(client, I2C_SMBUS_READ, 0, I2C_SMBUS_BYTE, &data);
    return ret < 0 ? ret : data.byte;
}
EXPORT_SYMBOL(i2c_smbus_read_byte);

s32 i2c_smbus_write_byte(const struct i2c_client *client, u8 value)
{
    return smbus_client_xfer(client, I2C_SMBUS_WRITE, value, I2C_SMBUS_BYTE, NULL);
}
EXPORT_SYMBOL(i2c_smbus_write_byte);

s32 i2c_smbus_read_byte_data(const struct i2c_client *client, u8 cmd)
{
    union i2c_smbus_data data;
    int ret = smbus_client_xfer(client, I2C_SMBUS_READ, cmd, I2C_SMBUS_BYTE_DATA, &data);
    return ret < 0 ? ret : data.byte;
}
EXPORT_SYMBOL(i2c_smbus_read_byte_data);

s32 i2c_smbus_write_byte_data(const struct i2c_client *client, u8 cmd, u8 value)
{
    union i2c_smbus_data data = { .byte = value };
    return smbus_client_xfer(client, I2C_SMBUS_WRITE, cmd, I2C_SMBUS_BYTE_DATA, &data);
}
EXPORT_SYMBOL(i2c_smbus_write_byte_data);

s32 i2c_smbus_read_word_data(const struct i2c_client *client, u8 cmd)
{
    union i2c_smbus_data data;
    int ret = smbus_client_xfer(client, I2C_SMBUS_READ, cmd, I2C_SMBUS_WORD_DATA, &data);
    return ret < 0 ? ret : data.word;
}
EXPORT_SYMBOL(i2c_smbus_read_word_data);

s32 i2c_smbus_write_word_data(const struct i2c_client *client, u8 cmd, u16 value)
{
    union i2c_smbus_data data = { .word = value };
    return smbus_client_xfer(client, I2C_SMBUS_WRITE, cmd, I2C_SMBUS_WORD_DATA, &data);
}
EXPORT_SYMBOL(i2c_smbus_write_word_data);

static int smbus_read_block(const struct i2c_client *client, u8 cmd, int op, u8 count, u8 *buf)
{
    union i2c_smbus_data data = { .block = { count } };
    int ret = smbus_client_xfer(client, I2C_SMBUS_READ, cmd, op, &data);
    if (ret < 0) return ret;
    if (data.block[0] > count) return -EPROTO;
    memcpy(buf, &data.block[1], data.block[0]);
    return data.block[0];
}

static int smbus_write_block(const struct i2c_client *client, u8 cmd, int op, u8 count, const u8 *buf)
{
    if (count > I2C_SMBUS_BLOCK_MAX) count = I2C_SMBUS_BLOCK_MAX;
    union i2c_smbus_data data = { .block = { count } };
    memcpy(data.block + 1, buf, count);
    return smbus_client_xfer(client, I2C_SMBUS_WRITE, cmd, op, &data);
}

s32 i2c_smbus_read_block_data(const struct i2c_client *client, u8 cmd, u8 *buf)
{
    return smbus_read_block(client, cmd, I2C_SMBUS_BLOCK_DATA, I2C_SMBUS_BLOCK_MAX, buf);
}
EXPORT_SYMBOL(i2c_smbus_read_block_data);

s32 i2c_smbus_write_block_data(const struct i2c_client *client, u8 cmd, u8 count, const u8 *buf)
{
    return smbus_write_block(client, cmd, I2C_SMBUS_BLOCK_DATA, count, buf);
}
EXPORT_SYMBOL(i2c_smbus_write_block_data);

s32 i2c_smbus_read_i2c_block_data(const struct i2c_client *client, u8 cmd, u8 count, u8 *buf)
{
    if (count > I2C_SMBUS_BLOCK_MAX) count = I2C_SMBUS_BLOCK_MAX;
    return smbus_read_block(client, cmd, I2C_SMBUS_I2C_BLOCK_DATA, count, buf);
}
EXPORT_SYMBOL(i2c_smbus_read_i2c_block_data);

s32 i2c_smbus_write_i2c_block_data(const struct i2c_client *client, u8 cmd, u8 count, const u8 *buf)
{
    return smbus_write_block(client, cmd, I2C_SMBUS_I2C_BLOCK_DATA, count, buf);
}
EXPORT_SYMBOL(i2c_smbus_write_i2c_block_data);

s32 i2c_smbus_read_i2c_block_data_or_emulated(const struct i2c_client *client, u8 cmd,
                                              u8 count, u8 *buf)
{
    if (count > I2C_SMBUS_BLOCK_MAX) count = I2C_SMBUS_BLOCK_MAX;
    u32 caps = i2c_get_functionality(client->adapter);
    if (caps & I2C_FUNC_SMBUS_READ_I2C_BLOCK)
        return i2c_smbus_read_i2c_block_data(client, cmd, count, buf);
    if (!(caps & I2C_FUNC_SMBUS_READ_BYTE_DATA)) return -EOPNOTSUPP;
    int pos = 0;
    if (caps & I2C_FUNC_SMBUS_READ_WORD_DATA) {
        while (pos + 1 < count) {
            int value = i2c_smbus_read_word_data(client, cmd + pos);
            if (value < 0) return value;
            put_unaligned_le16(value, buf + pos);
            pos += 2;
        }
    }
    while (pos < count) {
        int value = i2c_smbus_read_byte_data(client, cmd + pos);
        if (value < 0) return value;
        buf[pos++] = value;
    }
    return count;
}
EXPORT_SYMBOL(i2c_smbus_read_i2c_block_data_or_emulated);
