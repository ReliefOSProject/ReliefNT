/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __LINUX_REGMAP_H
#define __LINUX_REGMAP_H
#include <linux/device.h>
#include <linux/err.h>
#include <linux/iopoll.h>
#include <linux/bits.h>
#include <linux/array_size.h>

struct regmap;
struct regmap_field;
struct lock_class_key;
struct spi_device;
struct i2c_client;
struct clk;
enum regcache_type { REGCACHE_NONE, REGCACHE_RBTREE, REGCACHE_FLAT, REGCACHE_MAPLE };
enum regmap_endian { REGMAP_ENDIAN_DEFAULT, REGMAP_ENDIAN_BIG, REGMAP_ENDIAN_LITTLE, REGMAP_ENDIAN_NATIVE };

struct reg_default { unsigned int reg, def; };
struct reg_sequence { unsigned int reg, def, delay_us; };
struct regmap_range { unsigned int range_min, range_max; };
#define regmap_reg_range(lo, hi) { .range_min = (lo), .range_max = (hi) }
struct regmap_access_table {
    const struct regmap_range *yes_ranges;
    unsigned int n_yes_ranges;
    const struct regmap_range *no_ranges;
    unsigned int n_no_ranges;
};
struct reg_field { unsigned int reg, lsb, msb, id_size, id_offset; };
#define REG_FIELD(r, l, h) { .reg = (r), .lsb = (l), .msb = (h) }
#define REG_FIELD_ID(r, l, h, n, off) \
    { .reg = (r), .lsb = (l), .msb = (h), .id_size = (n), .id_offset = (off) }

typedef void (*regmap_lock)(void *);
typedef void (*regmap_unlock)(void *);
typedef int (*regmap_hw_reg_read)(void *, unsigned int, unsigned int *);
typedef int (*regmap_hw_reg_write)(void *, unsigned int, unsigned int);
typedef int (*regmap_hw_reg_update_bits)(void *, unsigned int, unsigned int, unsigned int);
typedef int (*regmap_hw_write)(void *, const void *, size_t);
typedef int (*regmap_hw_gather_write)(void *, const void *, size_t, const void *, size_t);
typedef int (*regmap_hw_read)(void *, const void *, size_t, void *, size_t);
typedef void (*regmap_hw_free_context)(void *);

struct regmap_config {
    const char *name;
    int reg_bits, reg_stride, reg_shift;
    unsigned int reg_base;
    int pad_bits, val_bits;
    bool (*writeable_reg)(struct device *, unsigned int);
    bool (*readable_reg)(struct device *, unsigned int);
    bool (*volatile_reg)(struct device *, unsigned int);
    bool (*precious_reg)(struct device *, unsigned int);
    bool (*writeable_noinc_reg)(struct device *, unsigned int);
    bool (*readable_noinc_reg)(struct device *, unsigned int);
    regmap_hw_reg_read reg_read;
    regmap_hw_reg_write reg_write;
    regmap_hw_reg_update_bits reg_update_bits;
    regmap_hw_read read;
    regmap_hw_write write;
    size_t max_raw_read, max_raw_write;
    bool can_sleep, fast_io, io_port, disable_locking;
    regmap_lock lock;
    regmap_unlock unlock;
    void *lock_arg;
    unsigned int max_register;
    bool max_register_is_0;
    const struct regmap_access_table *wr_table, *rd_table, *volatile_table, *precious_table;
    const struct regmap_access_table *wr_noinc_table, *rd_noinc_table;
    const struct reg_default *reg_defaults;
    unsigned int num_reg_defaults;
    enum regcache_type cache_type;
    const void *reg_defaults_raw;
    unsigned int num_reg_defaults_raw;
    unsigned long read_flag_mask, write_flag_mask;
    bool zero_flag_mask, use_single_read, use_single_write, use_relaxed_mmio, can_multi_write;
    enum regmap_endian reg_format_endian, val_format_endian;
    bool use_raw_spinlock;
};
struct regmap_bus {
    bool fast_io, free_on_exit;
    regmap_hw_write write;
    regmap_hw_gather_write gather_write;
    regmap_hw_reg_write reg_write;
    regmap_hw_reg_update_bits reg_update_bits;
    regmap_hw_read read;
    regmap_hw_reg_read reg_read;
    regmap_hw_free_context free_context;
    u8 read_flag_mask;
    enum regmap_endian reg_format_endian_default, val_format_endian_default;
    size_t max_raw_read, max_raw_write;
};

static inline bool regmap_reg_in_range(unsigned int reg, const struct regmap_range *range)
{
    return reg >= range->range_min && reg <= range->range_max;
}
bool regmap_reg_in_ranges(unsigned int reg, const struct regmap_range *ranges, unsigned int n);
bool regmap_check_range_table(struct regmap *map, unsigned int reg,
                              const struct regmap_access_table *table);
bool regmap_can_raw_write(struct regmap *map);
size_t regmap_get_raw_read_max(struct regmap *map);
size_t regmap_get_raw_write_max(struct regmap *map);
/** Create a register map. The bus context is released on regmap_exit() after success. */
struct regmap *__regmap_init(struct device *dev, const struct regmap_bus *bus, void *bus_context,
                             const struct regmap_config *config, struct lock_class_key *key,
                             const char *lock_name);
struct regmap *__devm_regmap_init(struct device *dev, const struct regmap_bus *bus, void *bus_context,
                                  const struct regmap_config *config, struct lock_class_key *key,
                                  const char *lock_name);
#define regmap_init(dev, bus, ctx, cfg) __regmap_init(dev, bus, ctx, cfg, NULL, NULL)
#define devm_regmap_init(dev, bus, ctx, cfg) __devm_regmap_init(dev, bus, ctx, cfg, NULL, NULL)
struct regmap *__regmap_init_mmio_clk(struct device *dev, const char *clk_id, void __iomem *regs,
                                      const struct regmap_config *config, struct lock_class_key *key,
                                      const char *lock_name);
struct regmap *__devm_regmap_init_mmio_clk(struct device *dev, const char *clk_id, void __iomem *regs,
                                           const struct regmap_config *config, struct lock_class_key *key,
                                           const char *lock_name);
#define regmap_init_mmio_clk(dev, clk, base, cfg) __regmap_init_mmio_clk(dev, clk, base, cfg, NULL, NULL)
#define devm_regmap_init_mmio_clk(dev, clk, base, cfg) \
    __devm_regmap_init_mmio_clk(dev, clk, base, cfg, NULL, NULL)
#define regmap_init_mmio(dev, base, cfg) regmap_init_mmio_clk(dev, NULL, base, cfg)
#define devm_regmap_init_mmio(dev, base, cfg) devm_regmap_init_mmio_clk(dev, NULL, base, cfg)
struct regmap *__regmap_init_spi(struct spi_device *spi, const struct regmap_config *config,
                                 struct lock_class_key *key, const char *lock_name);
struct regmap *__devm_regmap_init_spi(struct spi_device *spi, const struct regmap_config *config,
                                      struct lock_class_key *key, const char *lock_name);
#define regmap_init_spi(spi, cfg) __regmap_init_spi(spi, cfg, NULL, NULL)
#define devm_regmap_init_spi(spi, cfg) __devm_regmap_init_spi(spi, cfg, NULL, NULL)
struct regmap *__regmap_init_i2c(struct i2c_client *client, const struct regmap_config *config,
                                 struct lock_class_key *key, const char *lock_name);
struct regmap *__devm_regmap_init_i2c(struct i2c_client *client, const struct regmap_config *config,
                                      struct lock_class_key *key, const char *lock_name);
#define regmap_init_i2c(client, cfg) __regmap_init_i2c(client, cfg, NULL, NULL)
#define devm_regmap_init_i2c(client, cfg) __devm_regmap_init_i2c(client, cfg, NULL, NULL)

void regmap_exit(struct regmap *map);
struct regmap *dev_get_regmap(struct device *dev, const char *name);
struct device *regmap_get_device(struct regmap *map);
int regmap_get_val_bytes(struct regmap *map);
int regmap_get_max_register(struct regmap *map);
int regmap_get_reg_stride(struct regmap *map);
bool regmap_might_sleep(struct regmap *map);
int regmap_read(struct regmap *map, unsigned int reg, unsigned int *val);
int regmap_write(struct regmap *map, unsigned int reg, unsigned int val);
int regmap_bulk_read(struct regmap *map, unsigned int reg, void *val, size_t count);
int regmap_bulk_write(struct regmap *map, unsigned int reg, const void *val, size_t count);
int regmap_raw_read(struct regmap *map, unsigned int reg, void *val, size_t len);
int regmap_raw_write(struct regmap *map, unsigned int reg, const void *val, size_t len);
int regmap_noinc_read(struct regmap *map, unsigned int reg, void *val, size_t len);
int regmap_noinc_write(struct regmap *map, unsigned int reg, const void *val, size_t len);
int regmap_multi_reg_write(struct regmap *map, const struct reg_sequence *regs, int count);
int regmap_update_bits_base(struct regmap *map, unsigned int reg, unsigned int mask,
                            unsigned int val, bool *change, bool async, bool force);
static inline int regmap_update_bits(struct regmap *map, unsigned int reg, unsigned int mask,
                                     unsigned int val)
{
    return regmap_update_bits_base(map, reg, mask, val, NULL, false, false);
}
static inline int regmap_update_bits_check(struct regmap *map, unsigned int reg, unsigned int mask,
                                           unsigned int val, bool *change)
{
    return regmap_update_bits_base(map, reg, mask, val, change, false, false);
}
static inline int regmap_write_bits(struct regmap *map, unsigned int reg, unsigned int mask,
                                    unsigned int val)
{
    return regmap_update_bits_base(map, reg, mask, val, NULL, false, true);
}
static inline int regmap_set_bits(struct regmap *map, unsigned int reg, unsigned int bits)
{
    return regmap_update_bits(map, reg, bits, bits);
}
static inline int regmap_clear_bits(struct regmap *map, unsigned int reg, unsigned int bits)
{
    return regmap_update_bits(map, reg, bits, 0);
}
int regmap_test_bits(struct regmap *map, unsigned int reg, unsigned int bits);
void regcache_cache_only(struct regmap *map, bool enable);
void regcache_cache_bypass(struct regmap *map, bool enable);
void regcache_mark_dirty(struct regmap *map);
int regcache_sync(struct regmap *map);
int regcache_sync_region(struct regmap *map, unsigned int min, unsigned int max);
int regcache_drop_region(struct regmap *map, unsigned int min, unsigned int max);
struct regmap_field *regmap_field_alloc(struct regmap *map, struct reg_field field);
struct regmap_field *devm_regmap_field_alloc(struct device *dev, struct regmap *map,
                                             struct reg_field field);
void regmap_field_free(struct regmap_field *field);
void devm_regmap_field_free(struct device *dev, struct regmap_field *field);
int regmap_fields_read(struct regmap_field *field, unsigned int id, unsigned int *val);
int regmap_fields_update_bits_base(struct regmap_field *field, unsigned int id,
                                   unsigned int mask, unsigned int val,
                                   bool *change, bool async, bool force);
static inline int regmap_fields_write(struct regmap_field *field, unsigned int id, unsigned int val)
{
    return regmap_fields_update_bits_base(field, id, ~0U, val, NULL, false, false);
}
static inline int regmap_fields_update_bits(struct regmap_field *field, unsigned int id,
                                            unsigned int mask, unsigned int val)
{
    return regmap_fields_update_bits_base(field, id, mask, val, NULL, false, false);
}
int regmap_field_read(struct regmap_field *field, unsigned int *val);
int regmap_field_update_bits_base(struct regmap_field *field, unsigned int mask, unsigned int val,
                                  bool *change, bool async, bool force);
static inline int regmap_field_write(struct regmap_field *field, unsigned int val)
{
    return regmap_field_update_bits_base(field, ~0U, val, NULL, false, false);
}
static inline int regmap_field_update_bits(struct regmap_field *field, unsigned int mask, unsigned int val)
{
    return regmap_field_update_bits_base(field, mask, val, NULL, false, false);
}
#define __regmap_poll(op, map, addr, val, cond, delay_us, timeout_us) ({ \
    int __regerr; \
    int __pollerr = op(regmap_read, __regerr, __regerr || (cond), delay_us, timeout_us, \
                       false, map, addr, &(val)); \
    __regerr ? __regerr : __pollerr; \
})
#define regmap_read_poll_timeout(map, addr, val, cond, delay_us, timeout_us) \
    __regmap_poll(read_poll_timeout, map, addr, val, cond, delay_us, timeout_us)
#define regmap_read_poll_timeout_atomic(map, addr, val, cond, delay_us, timeout_us) \
    __regmap_poll(read_poll_timeout_atomic, map, addr, val, cond, delay_us, timeout_us)
#endif
