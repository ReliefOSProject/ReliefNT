/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/export.h>
#include <linux/regmap.h>
#include <linux/spi/spi.h>

static int regmap_spi_write(void *context, const void *data, size_t count)
{
    if (count > ~0U) return -EMSGSIZE;
    return spi_write(context, data, count);
}

static int regmap_spi_gather_write(void *context, const void *reg, size_t reg_len,
                                   const void *val, size_t val_len)
{
    if (reg_len > ~0U || val_len > ~0U) return -EMSGSIZE;
    struct spi_transfer xfers[] = {
        { .tx_buf = reg, .len = reg_len },
        { .tx_buf = val, .len = val_len },
    };
    return spi_sync_transfer(context, xfers, 2);
}

static int regmap_spi_read(void *context, const void *reg, size_t reg_len, void *val, size_t len)
{
    if (reg_len > ~0U || len > ~0U) return -EMSGSIZE;
    return spi_write_then_read(context, reg, reg_len, val, len);
}

static const struct regmap_bus regmap_spi = {
    .read = regmap_spi_read, .write = regmap_spi_write, .gather_write = regmap_spi_gather_write,
    .read_flag_mask = 0x80,
    .reg_format_endian_default = REGMAP_ENDIAN_BIG, .val_format_endian_default = REGMAP_ENDIAN_BIG,
};

static struct regmap *init_spi_map(struct spi_device *spi, const struct regmap_config *config,
                                   struct lock_class_key *key, const char *name, bool managed)
{
    if (!spi || !config) return ERR_PTR(-EINVAL);
    struct regmap_config cfg = *config;
    size_t limit = spi_max_transfer_size(spi), total = spi_max_message_size(spi);
    size_t header = (cfg.reg_bits + cfg.pad_bits) / 8;
    if (total <= header) return ERR_PTR(-EINVAL);
    if (limit != SIZE_MAX) {
        if (limit > total - header) limit = total - header;
        if (!limit) return ERR_PTR(-EINVAL);
        if (!cfg.max_raw_read || cfg.max_raw_read > limit) cfg.max_raw_read = limit;
        if (!cfg.max_raw_write || cfg.max_raw_write > limit) cfg.max_raw_write = limit;
    }
    return (managed ? __devm_regmap_init : __regmap_init)(&spi->dev, &regmap_spi, spi, &cfg, key, name);
}

struct regmap *__regmap_init_spi(struct spi_device *spi, const struct regmap_config *cfg,
                                 struct lock_class_key *key, const char *name)
{
    return init_spi_map(spi, cfg, key, name, false);
}
EXPORT_SYMBOL_GPL(__regmap_init_spi);

struct regmap *__devm_regmap_init_spi(struct spi_device *spi, const struct regmap_config *cfg,
                                      struct lock_class_key *key, const char *name)
{
    return init_spi_map(spi, cfg, key, name, true);
}
EXPORT_SYMBOL_GPL(__devm_regmap_init_spi);
