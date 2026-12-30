/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/input/mt.h>
#include "input.h"

static const uint16_t finger_keys[] = {
    BTN_TOOL_FINGER, BTN_TOOL_DOUBLETAP, BTN_TOOL_TRIPLETAP,
    BTN_TOOL_QUADTAP, BTN_TOOL_QUINTTAP,
};

/* One row per observation, one column per active slot plus dummy columns
 * for new contacts. Reused between interrupt frames. */
struct mt_match {
    int64_t row, column, slack;
    int contact, previous, index;
    bool visited;
};

static void input_mt_configure(struct input_dev *dev, struct input_mt *mt, unsigned count, unsigned flags)
{
    dev->mt = mt;
    mt->num_slots = count;
    mt->frame = 1;
    mt->flags = flags;
    for (unsigned i = 0; i < count; ++i)
        input_mt_set_value(&mt->slots[i], ABS_MT_TRACKING_ID, -1);
    input_set_abs_params(dev, ABS_MT_SLOT, 0, count - 1, 0, 0);
    input_set_abs_params(dev, ABS_MT_TRACKING_ID, 0, TRKID_MAX, 0, 0);
    if (flags & (INPUT_MT_POINTER | INPUT_MT_DIRECT)) {
        input_set_capability(dev, EV_KEY, BTN_TOUCH);
        const unsigned from[] = {ABS_MT_POSITION_X, ABS_MT_POSITION_Y, ABS_MT_PRESSURE};
        const unsigned to[] = {ABS_X, ABS_Y, ABS_PRESSURE};
        for (unsigned i = 0; i < 3; ++i) {
            if (!test_bit(from[i], dev->absbit)) continue;
            input_set_capability(dev, EV_ABS, to[i]);
            dev->absinfo[to[i]] = dev->absinfo[from[i]];
        }
    }
    if (flags & INPUT_MT_POINTER) {
        set_bit(INPUT_PROP_POINTER, dev->propbit);
        for (unsigned i = 0; i < 5 && (i < 2 || i < count); ++i)
            input_set_capability(dev, EV_KEY, finger_keys[i]);
    }
    if (flags & INPUT_MT_DIRECT) set_bit(INPUT_PROP_DIRECT, dev->propbit);
    if (flags & INPUT_MT_SEMI_MT) set_bit(INPUT_PROP_SEMI_MT, dev->propbit);
}

/** @brief Allocate tracking state before registration. Report processing never sleeps. */
int input_mt_init_slots(struct input_dev *dev, unsigned int count, unsigned int flags)
{
    if (!count) return 0;
    if (count > 1024) return -EINVAL;
    input_alloc_absinfo(dev);
    if (!dev->absinfo) return -ENOMEM;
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

static bool mt_state_locked(struct input_dev *dev, unsigned tool, bool active)
{
    struct input_mt *mt = dev->mt;
    struct input_mt_slot *slot = &mt->slots[mt->slot];
    slot->frame = mt->frame;
    int id = input_mt_get_value(slot, ABS_MT_TRACKING_ID);
    if (active && id < 0) id = input_mt_new_trkid(mt);
    input_handle_event(dev, EV_ABS, ABS_MT_TRACKING_ID, active ? id : -1);
    if (active) input_handle_event(dev, EV_ABS, ABS_MT_TOOL_TYPE, tool);
    return active;
}

static void mt_count_locked(struct input_dev *dev, int count)
{
    for (int i = 0; i < 5; ++i)
        input_handle_event(dev, EV_KEY, finger_keys[i], count == i + 1);
}

static void mt_pointer_locked(struct input_dev *dev, bool use_count)
{
    struct input_mt *mt = dev->mt;
    struct input_mt_slot *oldest = NULL;
    int count = 0, old_id = mt->trkid;
    for (int i = 0; i < mt->num_slots; ++i) {
        struct input_mt_slot *slot = &mt->slots[i];
        int id = input_mt_get_value(slot, ABS_MT_TRACKING_ID);
        if (id < 0) continue;
        if (!oldest || ((id - old_id) & 0x8000)) {
            oldest = slot;
            old_id = id;
        }
        ++count;
    }
    input_handle_event(dev, EV_KEY, BTN_TOUCH, count > 0);
    if (use_count) {
        if (!count && !test_bit(ABS_MT_DISTANCE, dev->absbit) &&
            test_bit(ABS_DISTANCE, dev->absbit) && dev->absinfo[ABS_DISTANCE].value)
            count = 1;
        mt_count_locked(dev, count);
    }
    if (oldest) {
        input_handle_event(dev, EV_ABS, ABS_X, input_mt_get_value(oldest, ABS_MT_POSITION_X));
        input_handle_event(dev, EV_ABS, ABS_Y, input_mt_get_value(oldest, ABS_MT_POSITION_Y));
    }
    if (test_bit(ABS_MT_PRESSURE, dev->absbit))
        input_handle_event(dev, EV_ABS, ABS_PRESSURE,
                           oldest ? input_mt_get_value(oldest, ABS_MT_PRESSURE) : 0);
}

static void mt_finish_locked(struct input_dev *dev, bool drop_only)
{
    struct input_mt *mt = dev->mt;
    if (drop_only || (mt->flags & INPUT_MT_DROP_UNUSED)) {
        for (int i = 0; i < mt->num_slots; ++i) {
            struct input_mt_slot *slot = &mt->slots[i];
            if (input_mt_is_active(slot) && !input_mt_is_used(mt, slot)) {
                mt->slot = i;
                input_handle_event(dev, EV_ABS, ABS_MT_TRACKING_ID, -1);
            }
        }
    }
    if (!drop_only)
        mt_pointer_locked(dev, (mt->flags & (INPUT_MT_POINTER | INPUT_MT_SEMI_MT)) == INPUT_MT_POINTER);
    ++mt->frame;
}

static bool mt_lock(struct input_dev *dev, unsigned long *flags)
{
    if (!dev->mt) return false;
    spin_lock_irqsave(&dev->event_lock, *flags);
    return true;
}

bool input_mt_report_slot_state(struct input_dev *dev, unsigned tool, bool active)
{
    unsigned long flags;
    if (!mt_lock(dev, &flags)) return false;
    bool result = mt_state_locked(dev, tool, active);
    spin_unlock_irqrestore(&dev->event_lock, flags);
    return result;
}
EXPORT_SYMBOL(input_mt_report_slot_state);

void input_mt_report_finger_count(struct input_dev *dev, int count)
{
    unsigned long flags;
    if (!mt_lock(dev, &flags)) return;
    mt_count_locked(dev, count);
    spin_unlock_irqrestore(&dev->event_lock, flags);
}
EXPORT_SYMBOL(input_mt_report_finger_count);

void input_mt_report_pointer_emulation(struct input_dev *dev, bool use_count)
{
    unsigned long flags;
    if (!mt_lock(dev, &flags)) return;
    mt_pointer_locked(dev, use_count);
    spin_unlock_irqrestore(&dev->event_lock, flags);
}
EXPORT_SYMBOL(input_mt_report_pointer_emulation);

void input_mt_drop_unused(struct input_dev *dev)
{
    unsigned long flags;
    if (!mt_lock(dev, &flags)) return;
    mt_finish_locked(dev, true);
    spin_unlock_irqrestore(&dev->event_lock, flags);
}
EXPORT_SYMBOL(input_mt_drop_unused);

void input_mt_sync_frame(struct input_dev *dev)
{
    unsigned long flags;
    if (!mt_lock(dev, &flags)) return;
    mt_finish_locked(dev, false);
    spin_unlock_irqrestore(&dev->event_lock, flags);
}
EXPORT_SYMBOL(input_mt_sync_frame);

int input_mt_get_slot_by_key(struct input_dev *dev, int key)
{
    unsigned long flags;
    if (!mt_lock(dev, &flags)) return -1;
    struct input_mt *mt = dev->mt;
    int result = -1;
    for (int i = 0; i < mt->num_slots; ++i) {
        struct input_mt_slot *slot = &mt->slots[i];
        if (input_mt_is_active(slot)) {
            if (slot->key == (unsigned)key) {
                result = i;
                break;
            }
        } else if (result < 0 && !input_mt_is_used(mt, slot)) {
            result = i;
        }
    }
    if (result >= 0) mt->slots[result].key = key;
    spin_unlock_irqrestore(&dev->event_lock, flags);
    return result;
}
EXPORT_SYMBOL(input_mt_get_slot_by_key);
