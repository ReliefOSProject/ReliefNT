/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/container_of.h>
#include <linux/errno.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <reliefnt/export.h>
#include <reliefnt/input.h>
#include <reliefnt/storage.h>

/* A registration owns its data until device release. The interrupt path has
 * no allocation or reference to driver strings after disconnect. */
struct input_allocation {
    struct input_dev input;
    struct input_absinfo axes[ABS_CNT];
    struct input_value values[64];
};

/* One row per observation, one column per active slot plus dummy columns
 * for new contacts. Reused between interrupt frames. */
struct mt_match {
    int64_t row, column, slack;
    int contact, previous, index;
    bool visited;
};

static void input_device_release(struct device *device)
{
    struct input_dev *dev = container_of(device, struct input_dev, dev);
    struct input_allocation *allocation = container_of(dev, struct input_allocation, input);
    input_mt_destroy_slots(dev);
    if (dev->vals != allocation->values) kfree(dev->vals);
    kfree(allocation);
}

/** @brief Allocate tracking state before registration. Report processing never sleeps. */
int input_mt_init_slots(struct input_dev *dev, unsigned int count, unsigned int flags)
{
    if (!count) return 0;
    if (!dev || !dev->absinfo || count > 1024) return -EINVAL;
    if (dev->mt) return (unsigned)dev->mt->num_slots == count ? 0 : -EINVAL;
    if (device_is_registered(&dev->dev)) return -EBUSY;
    struct input_mt *mt = kzalloc(sizeof(*mt) + count * sizeof(*mt->slots), GFP_KERNEL);
    if (!mt) return -ENOMEM;
    if (flags & INPUT_MT_TRACK) {
        mt->red = kcalloc(2 * count + 1, sizeof(struct mt_match), GFP_KERNEL);
        if (!mt->red) {
            kfree(mt);
            return -ENOMEM;
        }
    }
    input_mt_configure(dev, mt, count, flags);
    return 0;
}
EXPORT_SYMBOL(input_mt_init_slots);

void input_mt_destroy_slots(struct input_dev *dev)
{
    if (!dev->mt) return;
    kfree(dev->mt->red);
    kfree(dev->mt);
    dev->mt = NULL;
}
EXPORT_SYMBOL(input_mt_destroy_slots);

/* Clamp only extreme out-of-range coordinates. The bound leaves room for
 * the accumulated potentials of all 1024 contacts without signed overflow. */
#define MT_MATCH_LIMIT (1LL << 50)
static int64_t mt_distance(const struct input_mt_slot *slot, const struct input_mt_pos *pos)
{
    int64_t dx = (int64_t)input_mt_get_value(slot, ABS_MT_POSITION_X) - pos->x;
    int64_t dy = (int64_t)input_mt_get_value(slot, ABS_MT_POSITION_Y) - pos->y;
    uint64_t cost = (uint64_t)(dx * dx) + (uint64_t)(dy * dy);
    return cost < MT_MATCH_LIMIT ? (int64_t)cost : MT_MATCH_LIMIT - 1;
}

/** @brief Assign anonymous contacts by minimum squared displacement.
 * Drivers serialize frames. The rectangular Hungarian assignment uses only
 * probe-time workspace and never modifies the reported slot state.
 */
int input_mt_assign_slots(struct input_dev *dev, int *slots, const struct input_mt_pos *pos,
                          int num_pos, int dmax)
{
    struct input_mt *mt = dev->mt;
    if (!mt || !mt->red) return -ENXIO;
    if (num_pos > mt->num_slots) return -EINVAL;
    if (num_pos < 1) return 0;
    if (!pos || !slots) return -EINVAL;
    int64_t fresh = (int64_t)dmax * dmax + 1;
    if (!dmax || fresh > MT_MATCH_LIMIT) fresh = MT_MATCH_LIMIT;
    struct mt_match *work = (void *)mt->red;
    __builtin_memset(work, 0, (mt->num_slots + num_pos + 1) * sizeof(*work));
    int active = 0;
    for (int i = 0; i < mt->num_slots; ++i)
        if (input_mt_is_active(&mt->slots[i])) work[++active].index = i;
    if (!active) {
        for (int i = 0; i < num_pos; ++i) slots[i] = i;
        return 0;
    }
    int columns = active + num_pos;
    for (int i = 1; i <= num_pos; ++i) {
        work[0].contact = i;
        for (int j = 0; j <= columns; ++j) {
            work[j].slack = INT64_MAX;
            work[j].visited = false;
        }
        int col = 0;
        do {
            work[col].visited = true;
            int row = work[col].contact, next = 0;
            int64_t delta = INT64_MAX;
            for (int j = 1; j <= columns; ++j) {
                if (work[j].visited) continue;
                int64_t cost = j > active ? fresh :
                    mt_distance(&mt->slots[work[j].index], &pos[row - 1]);
                if (j <= active && cost >= fresh) cost = fresh + 1;
                int64_t slack = cost - work[row].row - work[j].column;
                if (slack < work[j].slack) {
                    work[j].slack = slack;
                    work[j].previous = col;
                }
                if (work[j].slack < delta) {
                    delta = work[j].slack;
                    next = j;
                }
            }
            for (int j = 0; j <= columns; ++j) {
                if (work[j].visited) {
                    work[work[j].contact].row += delta;
                    work[j].column -= delta;
                } else {
                    work[j].slack -= delta;
                }
            }
            col = next;
        } while (work[col].contact);
        do {
            int prev = work[col].previous;
            work[col].contact = work[prev].contact;
            col = prev;
        } while (col);
        slots[i - 1] = -1;
    }
    for (int j = 1; j <= active; ++j)
        if (work[j].contact) slots[work[j].contact - 1] = work[j].index;
    int next = 0;
    for (int i = 0; i < num_pos; ++i) {
        if (slots[i] >= 0) continue;
        while (next < mt->num_slots && input_mt_is_active(&mt->slots[next])) ++next;
        if (next < mt->num_slots) slots[i] = next++;
    }
    return 0;
}
EXPORT_SYMBOL(input_mt_assign_slots);

struct input_dev *input_allocate_device(void)
{
    struct input_allocation *allocation = kzalloc(sizeof(*allocation), GFP_KERNEL);
    if (!allocation) return NULL;
    struct input_dev *dev = &allocation->input;
    dev->absinfo = allocation->axes;
    dev->vals = allocation->values;
    dev->max_vals = sizeof(allocation->values) / sizeof(allocation->values[0]);
    dev->dev.release = input_device_release;
    device_initialize(&dev->dev);
    return dev;
}
EXPORT_SYMBOL(input_allocate_device);

void input_free_device(struct input_dev *dev)
{
    if (dev && !device_is_registered(&dev->dev)) put_device(&dev->dev);
}
EXPORT_SYMBOL(input_free_device);

/** @brief Admit a device in task context under execution ownership.
 * On error the caller retains the original allocation. A successful call
 * transfers ownership to input_unregister_device().
 */
int input_register_device(struct input_dev *dev)
{
    static const char *const names[] = {"input4", "input5", "input6", "input7"};
    _Static_assert(sizeof(names) / sizeof(names[0]) == STORAGE_EVDEV_COUNT - STORAGE_EVDEV_FIXED,
                   "Each dynamic input minor needs a unique device name");
    if (!dev || !dev->name || !dev->name[0] || dev->dev.release != input_device_release)
        return -EINVAL;
    if (device_is_registered(&dev->dev)) return -EBUSY;
    unsigned i = 0;
    while (i < STORAGE_EVDEV_COUNT - STORAGE_EVDEV_FIXED &&
           input_evdev_present(STORAGE_DEV_KIND_INPUT_BASE + i)) ++i;
    if (i == STORAGE_EVDEV_COUNT - STORAGE_EVDEV_FIXED) return -ENOSPC;
    if (dev->mt) {
        unsigned int events = 16 + dev->mt->num_slots * (ABS_MT_LAST - ABS_MT_FIRST + 2);
        if (events > dev->max_vals) {
            struct input_value *vals = kcalloc(events, sizeof(*vals), GFP_KERNEL);
            if (!vals) return -ENOMEM;
            struct input_allocation *a = container_of(dev, struct input_allocation, input);
            if (dev->vals != a->values) kfree(dev->vals);
            dev->vals = vals;
            dev->max_vals = events;
        }
    }
    dev->native_kind = STORAGE_DEV_KIND_INPUT_BASE + i;
    dev->dev.init_name = names[i];
    dev->evbit[0] |= 1UL << EV_SYN;
    dev->keybit[0] &= ~(1UL << KEY_RESERVED);
    int ret = device_add(&dev->dev);
    if (ret) return ret;
    ret = input_evdev_connect(dev);
    if (ret) {
        device_del(&dev->dev);
        return ret;
    }
    sysfs_input_add_event(dev->native_kind);
    return 0;
}
EXPORT_SYMBOL(input_register_device);

void input_unregister_device(struct input_dev *dev)
{
    if (!dev || !device_is_registered(&dev->dev)) return;
    input_evdev_disconnect(dev);
    sysfs_input_remove_event(dev->native_kind);
    device_unregister(&dev->dev);
}
EXPORT_SYMBOL(input_unregister_device);
