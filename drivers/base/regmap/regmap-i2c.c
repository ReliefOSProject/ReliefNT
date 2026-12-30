/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/i2c.h>
#include <linux/export.h>
#include <linux/regmap.h>
#include "internal.h"

static int regmap_i2c_write(void *context, const void *data, size_t count)
{
    if (count > UINT16_MAX)
        return -EINVAL;
    int ret = i2c_master_send(context, data, count);
    return ret < 0 ? ret : (size_t)ret == count ? 0 : -EIO;
}

static int regmap_i2c_transfer(struct i2c_client *client, const void *reg, size_t reg_len,
                               void *val, size_t val_len, u16 flags)
{
    u16 ten = client->flags & I2C_M_TEN;
    if (reg_len > UINT16_MAX || val_len > UINT16_MAX)
        return -EINVAL;
    struct i2c_msg msgs[] = {
        { .addr = client->addr, .flags = ten, .len = reg_len, .buf = (u8 *)reg },
        { .addr = client->addr, .flags = ten | flags, .len = val_len, .buf = val },
    };
    int ret = i2c_transfer(client->adapter, msgs, ARRAY_SIZE(msgs));
    return ret < 0 ? ret : ret == 2 ? 0 : -EIO;
}

static int regmap_i2c_read(void *context, const void *reg, size_t reg_len, void *val, size_t len)
{
    return regmap_i2c_transfer(context, reg, reg_len, val, len, I2C_M_RD);
}

static int regmap_i2c_gather_write(void *context, const void *reg, size_t reg_len,
                                   const void *val, size_t len)
{
    struct i2c_client *client = context;
    if (!i2c_check_functionality(client->adapter, I2C_FUNC_NOSTART))
        return -ENOTSUPP;
    return regmap_i2c_transfer(client, reg, reg_len, (void *)val, len, I2C_M_NOSTART);
}

static const struct regmap_bus regmap_i2c = {
    .read = regmap_i2c_read,
    .write = regmap_i2c_write,
    .gather_write = regmap_i2c_gather_write,
    .reg_format_endian_default = REGMAP_ENDIAN_BIG,
    .val_format_endian_default = REGMAP_ENDIAN_BIG,
};

static int regmap_smbus_byte_read(void *context, unsigned int reg, unsigned int *val)
{
    if (reg > UINT8_MAX) return -EINVAL;
    int ret = i2c_smbus_read_byte_data(context, reg);
    if (ret < 0) return ret;
    *val = ret;
    return 0;
}

static int regmap_smbus_byte_write(void *context, unsigned int reg, unsigned int val)
{
    if (reg > UINT8_MAX || val > UINT8_MAX) return -EINVAL;
    return i2c_smbus_write_byte_data(context, reg, val);
}

static int regmap_smbus_word_read(void *context, unsigned int reg, unsigned int *val)
{
    if (reg > UINT8_MAX) return -EINVAL;
    int ret = i2c_smbus_read_word_data(context, reg);
    if (ret < 0) return ret;
    *val = ret;
    return 0;
}

static int regmap_smbus_word_write(void *context, unsigned int reg, unsigned int val)
{
    if (reg > UINT8_MAX || val > UINT16_MAX) return -EINVAL;
    return i2c_smbus_write_word_data(context, reg, val);
}

static int regmap_smbus_word_read_swapped(void *context, unsigned int reg, unsigned int *val)
{
    int ret = regmap_smbus_word_read(context, reg, val);
    if (!ret) *val = __builtin_bswap16(*val);
    return ret;
}

static int regmap_smbus_word_write_swapped(void *context, unsigned int reg, unsigned int val)
{
    if (val > UINT16_MAX) return -EINVAL;
    return regmap_smbus_word_write(context, reg, __builtin_bswap16(val));
}

static int regmap_i2c_smbus_i2c_write(void *context, const void *data, size_t count)
{
    const u8 *bytes = data;
    if (count < 2 || count > I2C_SMBUS_BLOCK_MAX + 1) return -EINVAL;
    return i2c_smbus_write_i2c_block_data(context, bytes[0], count - 1, bytes + 1);
}

static int regmap_i2c_smbus_i2c_read(void *context, const void *reg, size_t reg_len,
                                      void *val, size_t val_len)
{
    if (reg_len != 1 || val_len > I2C_SMBUS_BLOCK_MAX) return -EINVAL;
    int ret = i2c_smbus_read_i2c_block_data(context, *(const u8 *)reg, val_len, val);
    if (ret < 0) return ret;
    return (size_t)ret == val_len ? 0 : -EIO;
}

static int regmap_i2c_smbus_i2c_read_reg16(void *context, const void *reg, size_t reg_len,
                                            void *val, size_t val_len)
{
    if (reg_len != 2) return -EINVAL;
    const u8 *address = reg;
    int ret = i2c_smbus_write_byte_data(context, address[0], address[1]);
    if (ret) return ret;
    u8 *buf = val;
    for (size_t i = 0; i < val_len; ++i) {
        ret = i2c_smbus_read_byte(context);
        if (ret < 0) return ret;
        buf[i] = ret;
    }
    return 0;
}

static const struct regmap_bus regmap_smbus_byte = {
    .reg_read = regmap_smbus_byte_read, .reg_write = regmap_smbus_byte_write,
};
static const struct regmap_bus regmap_smbus_word = {
    .reg_read = regmap_smbus_word_read, .reg_write = regmap_smbus_word_write,
};
static const struct regmap_bus regmap_smbus_word_swapped = {
    .reg_read = regmap_smbus_word_read_swapped, .reg_write = regmap_smbus_word_write_swapped,
};
static const struct regmap_bus regmap_i2c_smbus_i2c_block = {
    .write = regmap_i2c_smbus_i2c_write, .read = regmap_i2c_smbus_i2c_read,
    .max_raw_read = I2C_SMBUS_BLOCK_MAX - 1, .max_raw_write = I2C_SMBUS_BLOCK_MAX - 1,
};
static const struct regmap_bus regmap_i2c_smbus_i2c_block_reg16 = {
    .write = regmap_i2c_smbus_i2c_write, .read = regmap_i2c_smbus_i2c_read_reg16,
    .max_raw_read = I2C_SMBUS_BLOCK_MAX - 2, .max_raw_write = I2C_SMBUS_BLOCK_MAX - 2,
};

static const struct regmap_bus *regmap_get_i2c_bus(struct i2c_client *client,
                                                   const struct regmap_config *cfg)
{
    struct i2c_adapter *adap = client->adapter;
    if (i2c_check_functionality(adap, I2C_FUNC_I2C)) return &regmap_i2c;
    if (cfg->val_bits == 8 && i2c_check_functionality(adap, I2C_FUNC_SMBUS_I2C_BLOCK)) {
        if (cfg->reg_bits == 8) return &regmap_i2c_smbus_i2c_block;
        if (cfg->reg_bits == 16) return &regmap_i2c_smbus_i2c_block_reg16;
    }
    if (cfg->reg_bits != 8) return NULL;
    if (cfg->val_bits == 16 && i2c_check_functionality(adap, I2C_FUNC_SMBUS_WORD_DATA)) {
        switch (regmap_get_val_endian(&client->dev, NULL, cfg)) {
        case REGMAP_ENDIAN_LITTLE: return &regmap_smbus_word;
        case REGMAP_ENDIAN_BIG: return &regmap_smbus_word_swapped;
        default: return NULL;
        }
    }
    if (cfg->val_bits == 8 && i2c_check_functionality(adap, I2C_FUNC_SMBUS_BYTE_DATA))
        return &regmap_smbus_byte;
    return NULL;
}

static struct regmap *i2c_init_map(struct i2c_client *client, const struct regmap_config *config,
                                   struct lock_class_key *key, const char *name, bool managed)
{
    if (!client || !config)
        return ERR_PTR(-EINVAL);
    const struct regmap_bus *bus = regmap_get_i2c_bus(client, config);
    if (!bus) return ERR_PTR(-ENOTSUPP);
    struct regmap_config cfg = *config;
    const struct i2c_adapter_quirks *q = client->adapter->quirks;
    unsigned int header = (cfg.reg_bits + cfg.pad_bits + 7U) / 8;
    unsigned int rd = q && q->max_read_len ? q->max_read_len : UINT16_MAX;
    unsigned int wr = q && q->max_write_len ? q->max_write_len : UINT16_MAX;
    if (wr <= header)
        return ERR_PTR(-EINVAL);
    if (q && q->max_comb_2nd_msg_len && rd > q->max_comb_2nd_msg_len)
        rd = q->max_comb_2nd_msg_len;
    if (!cfg.max_raw_read || cfg.max_raw_read > rd)
        cfg.max_raw_read = rd;
    if (!cfg.max_raw_write || cfg.max_raw_write > wr - header)
        cfg.max_raw_write = wr - header;
    return (managed ? __devm_regmap_init : __regmap_init)(&client->dev, bus,
                                                          client, &cfg, key, name);
}

struct regmap *__regmap_init_i2c(struct i2c_client *client, const struct regmap_config *cfg,
                                 struct lock_class_key *key, const char *name)
{
    return i2c_init_map(client, cfg, key, name, false);
}
EXPORT_SYMBOL_GPL(__regmap_init_i2c);

struct regmap *__devm_regmap_init_i2c(struct i2c_client *client, const struct regmap_config *cfg,
                                      struct lock_class_key *key, const char *name)
{
    return i2c_init_map(client, cfg, key, name, true);
}
EXPORT_SYMBOL_GPL(__devm_regmap_init_i2c);
