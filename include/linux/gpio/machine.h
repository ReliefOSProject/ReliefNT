/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __LINUX_GPIO_MACHINE_H
#define __LINUX_GPIO_MACHINE_H
#include <linux/bits.h>
#include <linux/list.h>
#include <linux/types.h>

/** @brief Native board lookup flags, also used in software node references. */
enum gpio_lookup_flags {
    GPIO_ACTIVE_HIGH = 0, GPIO_ACTIVE_LOW = BIT(0),
    GPIO_OPEN_DRAIN = BIT(1), GPIO_OPEN_SOURCE = BIT(2),
    GPIO_PERSISTENT = 0, GPIO_TRANSITORY = BIT(3),
    GPIO_PULL_UP = BIT(4), GPIO_PULL_DOWN = BIT(5), GPIO_PULL_DISABLE = BIT(6),
    GPIO_LOOKUP_FLAGS_DEFAULT = GPIO_ACTIVE_HIGH | GPIO_PERSISTENT,
};

struct gpiod_lookup {
    const char *key;
    u16 chip_hwnum;
    const char *con_id;
    unsigned int idx;
    unsigned long flags;
};

struct gpiod_lookup_table {
    struct list_head list;
    const char *dev_id;
    struct gpiod_lookup table[];
};

#define GPIO_LOOKUP_IDX(chip, pin, name, index, attrs) \
    ((struct gpiod_lookup){ .key = (chip), .chip_hwnum = (pin), \
                           .con_id = (name), .idx = (index), .flags = (attrs) })
#define GPIO_LOOKUP(chip, pin, name, attrs) GPIO_LOOKUP_IDX(chip, pin, name, 0, attrs)
#define GPIO_LOOKUP_SINGLE(var, device_id, chip, pin, name, attrs) \
    static struct gpiod_lookup_table var = { .dev_id = (device_id), \
        .table = { GPIO_LOOKUP(chip, pin, name, attrs), { 0 } } }

void gpiod_add_lookup_table(struct gpiod_lookup_table *table);
void gpiod_add_lookup_tables(struct gpiod_lookup_table **tables, size_t n);
void gpiod_remove_lookup_table(struct gpiod_lookup_table *table);
#endif
