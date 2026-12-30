/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/slab.h>
#include <linux/export.h>
#include "internal.h"

int regcache_store(struct regmap *map, unsigned int reg, unsigned int value)
{
    if (map->config.cache_type == REGCACHE_NONE || regmap_volatile(map, reg))
        return 0;
    return xa_err(xa_store(&map->cache, reg, xa_mk_value(value),
                           map->config.can_sleep ? GFP_KERNEL : GFP_ATOMIC));
}

int regcache_init(struct regmap *map)
{
    struct regmap_config *cfg = &map->config;
    unsigned int n = cfg->num_reg_defaults ?: cfg->num_reg_defaults_raw;
    int err = 0;
    xa_init(&map->cache);
    if (!cfg->cache_type)
        return 0;
    if (cfg->cache_type > REGCACHE_MAPLE || (cfg->num_reg_defaults && !cfg->reg_defaults))
        return -EINVAL;
    if (!n)
        return 0;
    map->defaults = kcalloc(n, sizeof(*map->defaults), GFP_KERNEL);
    if (!map->defaults)
        return -ENOMEM;
    for (unsigned int i = 0; i < n; i++) {
        unsigned int reg, val;
        if (cfg->num_reg_defaults) {
            reg = cfg->reg_defaults[i].reg;
            val = cfg->reg_defaults[i].def;
            if (reg % cfg->reg_stride)
                return -EINVAL;
        } else {
            if (i > UINT32_MAX / cfg->reg_stride)
                return -EINVAL;
            reg = i * cfg->reg_stride;
            if (regmap_volatile(map, reg) || !regmap_readable(map, reg))
                continue;
            if (cfg->reg_defaults_raw)
                val = regmap_parse_val(map, (const u8 *)cfg->reg_defaults_raw + (size_t)i * map->val_bytes);
            else {
                map->cache_bypass = true;
                err = regmap_read(map, reg, &val);
                map->cache_bypass = false;
                if (err)
                    return err;
            }
        }
        map->defaults[map->num_defaults++] = (struct reg_default){ reg, val };
        err = regcache_store(map, reg, val);
        if (err)
            return err;
    }
    cfg->reg_defaults = map->defaults;
    cfg->num_reg_defaults = map->num_defaults;
    cfg->reg_defaults_raw = NULL;
    return 0;
}

void regcache_exit(struct regmap *map)
{
    xa_destroy(&map->cache);
    kfree(map->defaults);
}

void regcache_cache_only(struct regmap *map, bool enable)
{
    unsigned long flags = regmap_lock_map(map);
    map->cache_only = enable;
    regmap_unlock_map(map, flags);
}
EXPORT_SYMBOL_GPL(regcache_cache_only);

void regcache_cache_bypass(struct regmap *map, bool enable)
{
    unsigned long flags = regmap_lock_map(map);
    map->cache_bypass = enable;
    regmap_unlock_map(map, flags);
}
EXPORT_SYMBOL_GPL(regcache_cache_bypass);

void regcache_mark_dirty(struct regmap *map)
{
    unsigned long flags = regmap_lock_map(map);
    map->cache_dirty = true;
    map->no_sync_defaults = true;
    regmap_unlock_map(map, flags);
}
EXPORT_SYMBOL_GPL(regcache_mark_dirty);

static bool is_default(struct regmap *map, unsigned int reg, unsigned int val)
{
    if (map->no_sync_defaults)
        for (unsigned int i = 0; i < map->num_defaults; i++)
            if (map->defaults[i].reg == reg)
                return map->defaults[i].def == val;
    return false;
}

static int sync_cache(struct regmap *map, unsigned int min, unsigned int max, bool all)
{
    unsigned long idx, flags;
    void *entry;
    int err = 0;
    if (!map->config.cache_type)
        return -EINVAL;
    flags = regmap_lock_map(map);
    if (map->cache_dirty) {
        xa_for_each_range(&map->cache, idx, entry, min, max) {
            unsigned int val = xa_to_value(entry);
            if (!regmap_writeable(map, idx) || regmap_volatile(map, idx) || is_default(map, idx, val))
                continue;
            err = regmap_hw_write_value(map, idx, val);
            if (err)
                break;
        }
        if (all && !err)
            map->cache_dirty = false;
    }
    map->no_sync_defaults = false;
    regmap_unlock_map(map, flags);
    return err;
}

int regcache_sync_region(struct regmap *map, unsigned int min, unsigned int max)
{
    return sync_cache(map, min, max, false);
}
EXPORT_SYMBOL_GPL(regcache_sync_region);

int regcache_sync(struct regmap *map)
{
    return sync_cache(map, 0, UINT32_MAX, true);
}
EXPORT_SYMBOL_GPL(regcache_sync);

int regcache_drop_region(struct regmap *map, unsigned int min, unsigned int max)
{
    unsigned long idx, flags;
    void *entry;
    if (!map->config.cache_type)
        return -EINVAL;
    flags = regmap_lock_map(map);
    xa_for_each_range(&map->cache, idx, entry, min, max)
        xa_erase(&map->cache, idx);
    regmap_unlock_map(map, flags);
    return 0;
}
EXPORT_SYMBOL_GPL(regcache_drop_region);
