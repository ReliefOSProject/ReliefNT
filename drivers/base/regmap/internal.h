/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __REGMAP_INTERNAL_H
#define __REGMAP_INTERNAL_H
#include <linux/regmap.h>
#include <linux/mutex.h>
#include <linux/xarray.h>

struct regmap {
    struct device *dev;
    const struct regmap_bus *bus;
    void *bus_context;
    struct regmap_config config;
    unsigned int reg_bytes, val_bytes, pad_bytes;
    bool reg_big_endian, val_big_endian, managed;
    union {
        struct mutex mutex;
        spinlock_t spinlock;
        raw_spinlock_t raw_spinlock;
    };
    struct xarray cache;
    bool cache_dirty, cache_only, cache_bypass, no_sync_defaults;
    struct reg_default *defaults;
    unsigned int num_defaults;
};

enum regmap_endian regmap_get_val_endian(struct device *dev, const struct regmap_bus *bus,
                                         const struct regmap_config *cfg);
unsigned int regmap_parse_val(struct regmap *map, const u8 *src);
unsigned long regmap_lock_map(struct regmap *map);
void regmap_unlock_map(struct regmap *map, unsigned long flags);
bool regmap_writeable(struct regmap *map, unsigned int reg);
bool regmap_readable(struct regmap *map, unsigned int reg);
bool regmap_volatile(struct regmap *map, unsigned int reg);
int regmap_hw_write_value(struct regmap *map, unsigned int reg, unsigned int val);
int regcache_init(struct regmap *map);
int regcache_store(struct regmap *map, unsigned int reg, unsigned int value);
void regcache_exit(struct regmap *map);
#endif
