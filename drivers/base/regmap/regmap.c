/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/property.h>
#include <linux/export.h>
#include "internal.h"

struct regmap_field {
    struct regmap *regmap;
    unsigned int reg, shift, mask, id_size, id_offset;
};

unsigned long regmap_lock_map(struct regmap *map)
{
    unsigned long flags = 0;
    const struct regmap_config *cfg = &map->config;
    if (cfg->disable_locking)
        return 0;
    if (cfg->lock)
        cfg->lock(cfg->lock_arg);
    else if (cfg->use_raw_spinlock)
        raw_spin_lock_irqsave(&map->raw_spinlock, flags);
    else if (cfg->fast_io)
        spin_lock_irqsave(&map->spinlock, flags);
    else
        mutex_lock(&map->mutex);
    return flags;
}

void regmap_unlock_map(struct regmap *map, unsigned long flags)
{
    const struct regmap_config *cfg = &map->config;
    if (cfg->disable_locking)
        return;
    if (cfg->unlock)
        cfg->unlock(cfg->lock_arg);
    else if (cfg->use_raw_spinlock)
        raw_spin_unlock_irqrestore(&map->raw_spinlock, flags);
    else if (cfg->fast_io)
        spin_unlock_irqrestore(&map->spinlock, flags);
    else
        mutex_unlock(&map->mutex);
}

bool regmap_reg_in_ranges(unsigned int reg, const struct regmap_range *ranges, unsigned int n)
{
    for (unsigned int i = 0; i < n; i++)
        if (regmap_reg_in_range(reg, ranges + i))
            return true;
    return false;
}
EXPORT_SYMBOL_GPL(regmap_reg_in_ranges);

bool regmap_check_range_table(struct regmap *map, unsigned int reg,
                              const struct regmap_access_table *table)
{
    (void)map;
    if (!table)
        return true;
    return !regmap_reg_in_ranges(reg, table->no_ranges, table->n_no_ranges) &&
           (!table->n_yes_ranges ||
            regmap_reg_in_ranges(reg, table->yes_ranges, table->n_yes_ranges));
}
EXPORT_SYMBOL_GPL(regmap_check_range_table);

static bool reg_valid(struct regmap *map, unsigned int reg)
{
    const struct regmap_config *cfg = &map->config;
    return (!cfg->max_register && !cfg->max_register_is_0) || reg <= cfg->max_register;
}

bool regmap_writeable(struct regmap *map, unsigned int reg)
{
    const struct regmap_config *cfg = &map->config;
    return reg_valid(map, reg) && (cfg->writeable_reg ? cfg->writeable_reg(map->dev, reg)
                               : regmap_check_range_table(map, reg, cfg->wr_table));
}

bool regmap_readable(struct regmap *map, unsigned int reg)
{
    const struct regmap_config *cfg = &map->config;
    return (cfg->read || cfg->reg_read) && reg_valid(map, reg) &&
           (cfg->readable_reg ? cfg->readable_reg(map->dev, reg)
                              : regmap_check_range_table(map, reg, cfg->rd_table));
}

bool regmap_volatile(struct regmap *map, unsigned int reg)
{
    const struct regmap_config *cfg = &map->config;
    if (!regmap_readable(map, reg))
        return false;
    if (cfg->volatile_reg)
        return cfg->volatile_reg(map->dev, reg);
    if (cfg->volatile_table)
        return regmap_check_range_table(map, reg, cfg->volatile_table);
    return cfg->cache_type == REGCACHE_NONE;
}

static bool noinc_allowed(struct regmap *map, unsigned int reg, bool write)
{
    const struct regmap_config *cfg = &map->config;
    if (!regmap_volatile(map, reg))
        return false;
    if (write)
        return cfg->writeable_noinc_reg ? cfg->writeable_noinc_reg(map->dev, reg)
                                      : regmap_check_range_table(map, reg, cfg->wr_noinc_table);
    return cfg->readable_noinc_reg ? cfg->readable_noinc_reg(map->dev, reg)
                                  : regmap_check_range_table(map, reg, cfg->rd_noinc_table);
}

static void regmap_free(struct regmap *map)
{
    regcache_exit(map);
    if (map->bus && map->bus->free_context)
        map->bus->free_context(map->bus_context);
    if (map->bus && map->bus->free_on_exit)
        kfree(map->bus);
    kfree(map->config.name);
    kfree(map);
}

static void regmap_release(struct device *dev, void *res)
{
    (void)dev;
    struct regmap *map = *(struct regmap **)res;
    map->dev = NULL;
    if (map->managed)
        regmap_free(map);
}

static int match_map(struct device *dev, void *res, void *data)
{
    (void)dev;
    return *(struct regmap **)res == data;
}

static int match_name(struct device *dev, void *res, void *data)
{
    (void)dev;
    struct regmap *map = *(struct regmap **)res;
    return !data || (map->config.name && !strcmp(map->config.name, data));
}

struct regmap *dev_get_regmap(struct device *dev, const char *name)
{
    struct regmap **res = devres_find(dev, regmap_release, match_name, (void *)name);
    return res ? *res : NULL;
}
EXPORT_SYMBOL_GPL(dev_get_regmap);

enum regmap_endian regmap_get_val_endian(struct device *dev, const struct regmap_bus *bus,
                                         const struct regmap_config *cfg)
{
    if (cfg->val_format_endian)
        return cfg->val_format_endian;
    if (dev) {
        if (device_property_read_bool(dev, "big-endian"))
            return REGMAP_ENDIAN_BIG;
        if (device_property_read_bool(dev, "little-endian"))
            return REGMAP_ENDIAN_LITTLE;
        if (device_property_read_bool(dev, "native-endian"))
            return REGMAP_ENDIAN_NATIVE;
    }
    return bus && bus->val_format_endian_default ? bus->val_format_endian_default
                                                 : REGMAP_ENDIAN_BIG;
}
EXPORT_SYMBOL_GPL(regmap_get_val_endian);

static bool big_endian(enum regmap_endian order)
{
    return order == REGMAP_ENDIAN_BIG ||
           (order == REGMAP_ENDIAN_NATIVE && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__);
}

static struct regmap *regmap_alloc(struct device *dev, const struct regmap_bus *bus, void *ctx,
                                   const struct regmap_config *cfg, bool managed)
{
    struct regmap **res = NULL;
    struct regmap *map;
    struct regmap_config *c;
    int err = -ENOMEM;
    if (!cfg || (managed && !dev) || cfg->reg_bits < 0 || cfg->reg_bits > 32 ||
        cfg->val_bits <= 0 || cfg->val_bits > 32 || cfg->pad_bits < 0 ||
        cfg->reg_bits + cfg->pad_bits % 8 > 32 || cfg->pad_bits / 8 > 8 ||
        cfg->reg_stride < 0 || cfg->reg_shift <= -32 || cfg->reg_shift >= 32 ||
        !!cfg->lock != !!cfg->unlock)
        return ERR_PTR(-EINVAL);
    if (dev) {
        res = devres_alloc(regmap_release, sizeof(*res), GFP_KERNEL);
        if (!res)
            return ERR_PTR(-ENOMEM);
    }
    map = kzalloc(sizeof(*map), GFP_KERNEL);
    if (!map)
        goto free_res;
    map->dev = dev;
    map->bus = bus;
    map->bus_context = ctx;
    map->managed = managed;
    map->reg_bytes = (cfg->reg_bits + cfg->pad_bits % 8 + 7) / 8;
    map->pad_bytes = cfg->pad_bits / 8;
    map->val_bytes = (cfg->val_bits + 7) / 8;
    c = &map->config;
    *c = *cfg;
    c->reg_stride = cfg->reg_stride ?: 1;
    if (cfg->name && !(c->name = kstrdup(cfg->name, GFP_KERNEL)))
        goto free_map;
    if (bus) {
        c->fast_io |= bus->fast_io;
        if (!c->read_flag_mask && !c->write_flag_mask && !c->zero_flag_mask)
            c->read_flag_mask = bus->read_flag_mask;
        if (!c->reg_format_endian)
            c->reg_format_endian = bus->reg_format_endian_default;
        c->read = c->read ?: bus->read;
        c->write = c->write ?: bus->write;
        c->reg_read = c->reg_read ?: bus->reg_read;
        c->reg_write = c->reg_write ?: bus->reg_write;
        c->reg_update_bits = c->reg_update_bits ?: bus->reg_update_bits;
        if (bus->max_raw_read && (!c->max_raw_read || c->max_raw_read > bus->max_raw_read))
            c->max_raw_read = bus->max_raw_read;
        if (bus->max_raw_write && (!c->max_raw_write || c->max_raw_write > bus->max_raw_write))
            c->max_raw_write = bus->max_raw_write;
    }
    if (!c->read && !c->write && !c->reg_read && !c->reg_write) {
        err = -EINVAL;
        goto free_name;
    }
    map->reg_big_endian = !c->reg_format_endian || big_endian(c->reg_format_endian);
    map->val_big_endian = big_endian(regmap_get_val_endian(dev, bus, cfg));
    if (!c->disable_locking && !c->lock) {
        if (c->use_raw_spinlock)
            raw_spin_lock_init(&map->raw_spinlock);
        else if (c->fast_io)
            spin_lock_init(&map->spinlock);
        else
            mutex_init(&map->mutex);
        c->can_sleep = !c->use_raw_spinlock && !c->fast_io;
    }
    err = regcache_init(map);
    if (err) {
        regcache_exit(map);
        goto free_name;
    }
    if (res) {
        *res = map;
        devres_add(dev, res);
    }
    return map;
free_name:
    kfree(c->name);
free_map:
    kfree(map);
free_res:
    if (res)
        devres_free(res);
    return ERR_PTR(err);
}

struct regmap *__regmap_init(struct device *dev, const struct regmap_bus *bus, void *ctx,
                             const struct regmap_config *cfg, struct lock_class_key *key,
                             const char *lock_name)
{
    (void)key;
    (void)lock_name;
    return regmap_alloc(dev, bus, ctx, cfg, false);
}
EXPORT_SYMBOL_GPL(__regmap_init);

struct regmap *__devm_regmap_init(struct device *dev, const struct regmap_bus *bus, void *ctx,
                                  const struct regmap_config *cfg, struct lock_class_key *key,
                                  const char *lock_name)
{
    (void)key;
    (void)lock_name;
    return regmap_alloc(dev, bus, ctx, cfg, true);
}
EXPORT_SYMBOL_GPL(__devm_regmap_init);

void regmap_exit(struct regmap *map)
{
    if (map->dev)
        devres_destroy(map->dev, regmap_release, match_map, map);
    regmap_free(map);
}
EXPORT_SYMBOL_GPL(regmap_exit);

struct device *regmap_get_device(struct regmap *map) { return map->dev; }
int regmap_get_val_bytes(struct regmap *map) { return map->val_bytes; }
int regmap_get_reg_stride(struct regmap *map) { return map->config.reg_stride; }
int regmap_get_max_register(struct regmap *map)
{
    return map->config.max_register || map->config.max_register_is_0
               ? (int)map->config.max_register : -EINVAL;
}
bool regmap_might_sleep(struct regmap *map) { return map->config.can_sleep; }
EXPORT_SYMBOL_GPL(regmap_get_device);
EXPORT_SYMBOL_GPL(regmap_get_val_bytes);
EXPORT_SYMBOL_GPL(regmap_get_reg_stride);
EXPORT_SYMBOL_GPL(regmap_get_max_register);
EXPORT_SYMBOL_GPL(regmap_might_sleep);

bool regmap_can_raw_write(struct regmap *map) { return !!map->config.write; }
size_t regmap_get_raw_read_max(struct regmap *map) { return map->config.max_raw_read; }
size_t regmap_get_raw_write_max(struct regmap *map) { return map->config.max_raw_write; }
EXPORT_SYMBOL_GPL(regmap_can_raw_write);
EXPORT_SYMBOL_GPL(regmap_get_raw_read_max);
EXPORT_SYMBOL_GPL(regmap_get_raw_write_max);

static unsigned int bus_addr(struct regmap *map, unsigned int reg)
{
    int shift = map->config.reg_shift;
    reg += map->config.reg_base;
    return shift > 0 ? reg >> shift : reg << -shift;
}

static void encode(u8 *dst, unsigned int bytes, unsigned int val, bool big)
{
    for (unsigned int i = 0; i < bytes; i++)
        dst[big ? bytes - 1 - i : i] = val >> (i * 8);
}

static unsigned int decode(const u8 *src, unsigned int bytes, bool big)
{
    unsigned int val = 0;
    for (unsigned int i = 0; i < bytes; i++)
        val |= (unsigned int)src[big ? bytes - 1 - i : i] << (i * 8);
    return val;
}

unsigned int regmap_parse_val(struct regmap *map, const u8 *src)
{
    return decode(src, map->val_bytes, map->val_big_endian);
}

static int bus_raw_io(struct regmap *map, unsigned int reg, void *buf, size_t len, bool write)
{
    u8 frame[16] = {0};
    const struct regmap_config *cfg = &map->config;
    size_t header = map->reg_bytes + map->pad_bytes;
    unsigned long mask = write ? cfg->write_flag_mask : cfg->read_flag_mask;
    int err;
    encode(frame, map->reg_bytes, bus_addr(map, reg) << (cfg->pad_bits % 8), map->reg_big_endian);
    for (unsigned int i = 0; i < map->reg_bytes; i++)
        frame[i] |= mask >> (8 * i);
    if (!write)
        return cfg->read ? cfg->read(map->bus_context, frame, header, buf, len) : -EIO;
    if (!cfg->write)
        return -EIO;
    if (map->bus && map->bus->gather_write) {
        err = map->bus->gather_write(map->bus_context, frame, header, buf, len);
        if (err != -ENOTSUPP && err != -EOPNOTSUPP)
            return err;
    }
    if (len > SIZE_MAX - header)
        return -EINVAL;
    u8 *data = frame;
    if (len + header > sizeof(frame)) {
        data = kmalloc(header + len, cfg->can_sleep ? GFP_KERNEL : GFP_ATOMIC);
        if (!data)
            return -ENOMEM;
        memcpy(data, frame, header);
    }
    memcpy(data + header, buf, len);
    err = cfg->write(map->bus_context, data, header + len);
    if (data != frame)
        kfree(data);
    return err;
}

int regmap_hw_write_value(struct regmap *map, unsigned int reg, unsigned int val)
{
    u8 data[4];
    if (map->config.reg_write)
        return map->config.reg_write(map->bus_context, bus_addr(map, reg), val);
    encode(data, map->val_bytes, val, map->val_big_endian);
    return bus_raw_io(map, reg, data, map->val_bytes, true);
}

static int write_value(struct regmap *map, unsigned int reg, unsigned int val)
{
    int err;
    if (!regmap_writeable(map, reg))
        return -EIO;
    if (!map->cache_bypass && map->cache_only) {
        map->cache_dirty = true;
        return regcache_store(map, reg, val);
    }
    err = regmap_hw_write_value(map, reg, val);
    if (!err && !map->cache_bypass)
        err = regcache_store(map, reg, val);
    return err;
}

static int read_value(struct regmap *map, unsigned int reg, unsigned int *val)
{
    void *entry;
    int err;
    if (!map->cache_bypass && map->config.cache_type != REGCACHE_NONE &&
        !regmap_volatile(map, reg) && (entry = xa_load(&map->cache, reg))) {
        *val = xa_to_value(entry);
        return 0;
    }
    if (map->cache_only)
        return -EBUSY;
    if (!regmap_readable(map, reg))
        return -EIO;
    if (map->config.reg_read) {
        err = map->config.reg_read(map->bus_context, bus_addr(map, reg), val);
    } else {
        u8 data[4];
        err = bus_raw_io(map, reg, data, map->val_bytes, false);
        if (!err)
            *val = regmap_parse_val(map, data);
    }
    if (!err && !map->cache_bypass)
        err = regcache_store(map, reg, *val);
    return err;
}

int regmap_read(struct regmap *map, unsigned int reg, unsigned int *val)
{
    if (!val || reg % map->config.reg_stride)
        return -EINVAL;
    unsigned long flags = regmap_lock_map(map);
    int err = read_value(map, reg, val);
    regmap_unlock_map(map, flags);
    return err;
}
EXPORT_SYMBOL_GPL(regmap_read);

int regmap_write(struct regmap *map, unsigned int reg, unsigned int val)
{
    if (reg % map->config.reg_stride)
        return -EINVAL;
    unsigned long flags = regmap_lock_map(map);
    int err = write_value(map, reg, val);
    regmap_unlock_map(map, flags);
    return err;
}
EXPORT_SYMBOL_GPL(regmap_write);

int regmap_update_bits_base(struct regmap *map, unsigned int reg, unsigned int mask,
                            unsigned int val, bool *change, bool async, bool force)
{
    (void)async; /* No asynchronous bus hook, complete the write inline. */
    unsigned int old, next;
    bool changed = false;
    int err;
    if (reg % map->config.reg_stride)
        return -EINVAL;
    unsigned long flags = regmap_lock_map(map);
    if (map->config.reg_update_bits && regmap_volatile(map, reg) && !map->cache_only &&
        regmap_writeable(map, reg)) {
        err = map->config.reg_update_bits(map->bus_context, bus_addr(map, reg), mask, val);
        changed = !err;
    } else {
        err = read_value(map, reg, &old);
        if (!err) {
            next = (old & ~mask) | (val & mask);
            if (force || next != old) {
                err = write_value(map, reg, next);
                changed = !err;
            }
        }
    }
    if (change)
        *change = changed;
    regmap_unlock_map(map, flags);
    return err;
}
EXPORT_SYMBOL_GPL(regmap_update_bits_base);

int regmap_test_bits(struct regmap *map, unsigned int reg, unsigned int bits)
{
    unsigned int val;
    int err = regmap_read(map, reg, &val);
    return err ?: ((val & bits) == bits);
}
EXPORT_SYMBOL_GPL(regmap_test_bits);

/* Bulk transfers use CPU values. Raw transfers pass the on-wire bytes unchanged. */
static int transfer(struct regmap *map, unsigned int reg, u8 *data, size_t count,
                    bool write, bool raw, bool noinc)
{
    const struct regmap_config *c = &map->config;
    const size_t width = map->val_bytes, stride = c->reg_stride;
    const bool native_be = __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__;
    bool single = write ? c->use_single_write || !c->write : c->use_single_read || !c->read;
    size_t max = write ? c->max_raw_write : c->max_raw_read;
    int err = 0;
    if (!data || !count || reg % stride || count > SIZE_MAX / width ||
        (!noinc && count - 1 > (UINT32_MAX - reg) / stride) ||
        (max && max < width))
        return -EINVAL;
    unsigned long flags = regmap_lock_map(map);
    if (noinc && !noinc_allowed(map, reg, write)) {
        err = -EINVAL;
        goto out;
    }
    for (size_t i = 0; i < (noinc ? 1 : count); i++) {
        unsigned int r = reg + i * stride;
        if (!(write ? regmap_writeable(map, r) : regmap_readable(map, r))) {
            err = -EIO;
            goto out;
        }
        if (!write && c->cache_type && !map->cache_bypass && !regmap_volatile(map, r))
            single = true;
    }
    while (count) {
        size_t n = single || map->cache_only ? 1 : count;
        if (max && n > max / width)
            n = max / width;
        if (single || map->cache_only) {
            unsigned int val;
            bool be = raw ? map->val_big_endian : native_be;
            if (write) {
                err = write_value(map, reg, decode(data, width, be));
            } else {
                err = read_value(map, reg, &val);
                if (!err)
                    encode(data, width, val, be);
            }
        } else {
            u8 *wire = data;
            if (write && !raw && width > 1 && native_be != map->val_big_endian) {
                wire = kmalloc(n * width, c->can_sleep ? GFP_KERNEL : GFP_ATOMIC);
                if (!wire) {
                    err = -ENOMEM;
                    break;
                }
                for (size_t i = 0; i < n; i++)
                    encode(wire + width * i, width, decode(data + width * i, width, native_be),
                           map->val_big_endian);
            }
            err = bus_raw_io(map, reg, wire, n * width, write);
            if (!err && write && c->cache_type && !map->cache_bypass) {
                for (size_t i = 0; i < n && !err; i++)
                    err = regcache_store(map, noinc ? reg : reg + i * stride,
                                         regmap_parse_val(map, wire + width * i));
            }
            if (wire != data)
                kfree(wire);
            if (!err && !write && !raw && width > 1 && native_be != map->val_big_endian)
                for (size_t i = 0; i < n; i++)
                    encode(data + i * width, width, regmap_parse_val(map, data + i * width), native_be);
        }
        if (err)
            break;
        count -= n;
        if (!noinc)
            reg += stride * n;
        data += width * n;
    }
out:
    regmap_unlock_map(map, flags);
    return err;
}

int regmap_bulk_read(struct regmap *map, unsigned int reg, void *val, size_t count)
{
    return transfer(map, reg, val, count, false, false, false);
}
EXPORT_SYMBOL_GPL(regmap_bulk_read);

int regmap_bulk_write(struct regmap *map, unsigned int reg, const void *val, size_t count)
{
    return transfer(map, reg, (u8 *)val, count, true, false, false);
}
EXPORT_SYMBOL_GPL(regmap_bulk_write);

static int raw_transfer(struct regmap *map, unsigned int reg, void *val, size_t len,
                        bool write, bool noinc)
{
    if (len % map->val_bytes)
        return -EINVAL;
    return transfer(map, reg, val, len / map->val_bytes, write, true, noinc);
}

int regmap_raw_read(struct regmap *map, unsigned int reg, void *val, size_t len)
{
    return raw_transfer(map, reg, val, len, false, false);
}
EXPORT_SYMBOL_GPL(regmap_raw_read);

int regmap_raw_write(struct regmap *map, unsigned int reg, const void *val, size_t len)
{
    return raw_transfer(map, reg, (void *)val, len, true, false);
}
EXPORT_SYMBOL_GPL(regmap_raw_write);

int regmap_noinc_read(struct regmap *map, unsigned int reg, void *val, size_t len)
{
    return raw_transfer(map, reg, val, len, false, true);
}
EXPORT_SYMBOL_GPL(regmap_noinc_read);

int regmap_noinc_write(struct regmap *map, unsigned int reg, const void *val, size_t len)
{
    return raw_transfer(map, reg, (void *)val, len, true, true);
}
EXPORT_SYMBOL_GPL(regmap_noinc_write);

int regmap_multi_reg_write(struct regmap *map, const struct reg_sequence *regs, int count)
{
    int err = 0;
    unsigned long flags = regmap_lock_map(map);
    for (int i = 0; i < count; i++) {
        if (regs[i].reg % map->config.reg_stride) {
            err = -EINVAL;
            break;
        }
        err = write_value(map, regs[i].reg, regs[i].def);
        if (err)
            break;
        if (regs[i].delay_us)
            udelay(regs[i].delay_us);
    }
    regmap_unlock_map(map, flags);
    return err;
}
EXPORT_SYMBOL_GPL(regmap_multi_reg_write);

struct regmap_field *regmap_field_alloc(struct regmap *map, struct reg_field field)
{
    if (field.msb >= 32 || field.lsb > field.msb)
        return ERR_PTR(-EINVAL);
    struct regmap_field *f = kmalloc(sizeof(*f), GFP_KERNEL);
    if (!f)
        return ERR_PTR(-ENOMEM);
    *f = (struct regmap_field) {
        .regmap = map, .reg = field.reg, .shift = field.lsb,
        .mask = GENMASK(field.msb, field.lsb), .id_size = field.id_size,
        .id_offset = field.id_offset,
    };
    return f;
}
EXPORT_SYMBOL_GPL(regmap_field_alloc);

void regmap_field_free(struct regmap_field *f)
{
    kfree(f);
}
EXPORT_SYMBOL_GPL(regmap_field_free);

static void field_release(void *data)
{
    regmap_field_free(data);
}

struct regmap_field *devm_regmap_field_alloc(struct device *dev, struct regmap *map,
                                             struct reg_field field)
{
    struct regmap_field *f = regmap_field_alloc(map, field);
    if (IS_ERR(f))
        return f;
    int err = devm_add_action_or_reset(dev, field_release, f);
    return err ? ERR_PTR(err) : f;
}
EXPORT_SYMBOL_GPL(devm_regmap_field_alloc);

void devm_regmap_field_free(struct device *dev, struct regmap_field *f)
{
    devm_release_action(dev, field_release, f);
}
EXPORT_SYMBOL_GPL(devm_regmap_field_free);

static int field_read(struct regmap_field *f, unsigned int reg, unsigned int *val)
{
    unsigned int tmp;
    int err = regmap_read(f->regmap, reg, &tmp);
    if (!err)
        *val = (tmp & f->mask) >> f->shift;
    return err;
}

int regmap_field_read(struct regmap_field *f, unsigned int *val)
{
    return field_read(f, f->reg, val);
}
EXPORT_SYMBOL_GPL(regmap_field_read);

int regmap_fields_read(struct regmap_field *f, unsigned int id, unsigned int *val)
{
    return id >= f->id_size ? -EINVAL : field_read(f, f->reg + id * f->id_offset, val);
}
EXPORT_SYMBOL_GPL(regmap_fields_read);

int regmap_field_update_bits_base(struct regmap_field *f, unsigned int mask, unsigned int val,
                                  bool *change, bool async, bool force)
{
    return regmap_update_bits_base(f->regmap, f->reg, (mask << f->shift) & f->mask,
                                   val << f->shift, change, async, force);
}
EXPORT_SYMBOL_GPL(regmap_field_update_bits_base);

int regmap_fields_update_bits_base(struct regmap_field *f, unsigned int id, unsigned int mask,
                                   unsigned int val, bool *change, bool async, bool force)
{
    if (id >= f->id_size)
        return -EINVAL;
    return regmap_update_bits_base(f->regmap, f->reg + id * f->id_offset,
                                   (mask << f->shift) & f->mask, val << f->shift,
                                   change, async, force);
}
EXPORT_SYMBOL_GPL(regmap_fields_update_bits_base);
