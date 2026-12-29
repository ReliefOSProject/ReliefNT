/*
 * Kernel input fan-out: boot/debug consoles consume normalized events while
 * /dev/input/event* exposes independent Linux evdev streams.
 */
#include <reliefnt/input.h>
#include <reliefnt/lock.h>
#include <reliefnt/pty.h>
#include <reliefnt/storage.h>
#include <reliefnt/time.h>
#include <reliefnt/wait.h>
#include <reliefnt/export.h>
#include <linux/input/mt.h>
#include <linux/errno.h>

#define INPUT_QUEUE_CAP 512U
#define INPUT_EVDEV_QUEUE_CAP 1024U
#define INPUT_EVDEV_KEY_BYTES ((KEY_CNT + 7U) / 8U)
#define INPUT_EVDEV_CURSOR_SYNC_REPORT (1ULL << 63)
#define INPUT_EVDEV_CURSOR_SEQUENCE_MASK (~INPUT_EVDEV_CURSOR_SYNC_REPORT)

struct input_evdev_record {
    uint64_t sequence;
    uint32_t device_kind;
    uint32_t graphical_vt;
    uint64_t grab_token;
    struct input_event event;
};

static struct input_raw_event queue[INPUT_QUEUE_CAP];
static struct input_evdev_record evdev_queue[INPUT_EVDEV_QUEUE_CAP];
static volatile uint32_t head;
static volatile uint32_t tail;
static uint64_t evdev_next_sequence;
static uint64_t evdev_first_sequence;
static uint32_t evdev_first_slot;
static uint32_t evdev_next_slot;
static uint32_t evdev_record_count;
static uint64_t evdev_last_lost_sequence[STORAGE_EVDEV_COUNT];
static uint8_t evdev_mouse_buttons;
static uint8_t caps_lock_active, num_lock_active;
static uint8_t vmmouse_relative_buttons;
static uint8_t vmmouse_absolute_buttons;
static uint16_t vmmouse_x, vmmouse_y;
static bool vmmouse_position_valid;
static struct input_dev static_devices[STORAGE_EVDEV_FIXED];
static struct input_dev *input_devices[STORAGE_EVDEV_COUNT];
static uint64_t input_epochs[STORAGE_EVDEV_COUNT];
static struct input_absinfo input_axes[STORAGE_EVDEV_FIXED][ABS_CNT];
static struct input_value input_values[STORAGE_EVDEV_FIXED][128];
static uint8_t evdev_present[STORAGE_EVDEV_COUNT];
static uint32_t evdev_grab_owner[STORAGE_EVDEV_COUNT];
static uint64_t evdev_grab_token[STORAGE_EVDEV_COUNT];
static uint64_t evdev_next_grab_token = 1;
static struct kernel_spinlock input_lock = KERNEL_SPINLOCK_INIT;
static uint32_t input_graphical_vt;
static struct { uint8_t keycode, pressed; } pending_keys[INPUT_QUEUE_CAP];
static uint32_t pending_key_head, pending_key_tail;

static struct input_touchpad_info touchpad;
/* The boot-time I2C endpoint also works before the heap is available. */
static union {
    struct input_mt mt;
    unsigned char storage[sizeof(struct input_mt) + INPUT_TOUCHPAD_SLOTS * sizeof(struct input_mt_slot)];
} touchpad_mt;
static const uint16_t finger_keys[] = {
    BTN_TOOL_FINGER, BTN_TOOL_DOUBLETAP, BTN_TOOL_TRIPLETAP,
    BTN_TOOL_QUADTAP, BTN_TOOL_QUINTTAP,
};

/**
 * @brief Identify the physical keys needed for a Linux VT switch chord.
 * @param keycode Set-1 make/break code.
 * @return Non-zero for Ctrl, Alt or F1-F6, including break events.
 *
 * A graphical evdev grab must not prevent the console from seeing the VT
 * escape chord. Printable keys remain exclusively owned by the grab holder.
 */
static int input_vt_chord_key(uint8_t keycode)
{
    return keycode == 29u || keycode == 116u ||
           keycode == 56u || keycode == 115u ||
           (keycode >= 59u && keycode <= 64u);
}

/**
 * @brief Deliver one physical-key event from a keyboard driver to the kernel.
 * @param keycode Normalized Set-1 or distinct keypad identity.
 * @param pressed Non-zero for a make code, zero for a break code.
 *
 * Shared entry point for PS/2 and USB HID so the hardware paths cannot
 * diverge. After VT initialization, only queues work: the execution-serialized
 * consumer publishes evdev and applies terminal state in physical event order.
 * Before VT initialization, publishes directly for boot-menu input. Callers
 * must not hold input_lock.
 */
void input_handle_scancode(uint8_t keycode, uint8_t pressed)
{
    if (!pty_vt_active()) {
        input_push_key(keycode, pressed);
        return;
    }
    uint64_t flags;
    kernel_spin_lock_irqsave(&input_lock, &flags);
    uint32_t next = (pending_key_head + 1u) % INPUT_QUEUE_CAP;
    if (next != pending_key_tail) {
        pending_keys[pending_key_head].keycode = keycode;
        pending_keys[pending_key_head].pressed = pressed;
        pending_key_head = next;
    }
    kernel_spin_unlock_irqrestore(&input_lock, flags);
}
EXPORT_SYMBOL(input_handle_scancode);

/** @brief Drain a bounded key batch while the caller holds the kernel execution transaction.
 * Terminal/session mutation and framebuffer replay never run in a keyboard IRQ.
 */
void input_process_pending(void)
{
    /* Fast path: every syscall and every task return passes through here,
     * so skip the lock round-trip while the queue is empty. */
    if (__atomic_load_n(&pending_key_tail, __ATOMIC_RELAXED) ==
        __atomic_load_n(&pending_key_head, __ATOMIC_RELAXED))
        return;
    for (uint32_t budget = 0; budget < INPUT_QUEUE_CAP; ++budget) {
        uint64_t flags;
        uint8_t keycode, pressed;
        kernel_spin_lock_irqsave(&input_lock, &flags);
        if (pending_key_tail == pending_key_head) {
            kernel_spin_unlock_irqrestore(&input_lock, flags);
            break;
        }
        keycode = pending_keys[pending_key_tail].keycode;
        pressed = pending_keys[pending_key_tail].pressed;
        pending_key_tail = (pending_key_tail + 1u) % INPUT_QUEUE_CAP;
        kernel_spin_unlock_irqrestore(&input_lock, flags);
        input_push_key(keycode, pressed);
        kernel_spin_lock_irqsave(&input_lock, &flags);
        /* EVIOCGRAB belongs to the graphical consumer, but the open
         * description can outlive a VT release.  A stale grab must not make
         * the text VT lose its console keyboard; the graphical origin filter
         * still keeps those text-VT records out of Xorg. */
        int grabbed = evdev_grab_token[0] != 0 && input_graphical_vt != 0;
        kernel_spin_unlock_irqrestore(&input_lock, flags);
        if (!grabbed || input_vt_chord_key(keycode))
            pty_console_key_event(keycode, pressed);
    }
}

static uint64_t evdev_oldest_sequence(void)
{
    return evdev_record_count ? evdev_first_sequence : evdev_next_sequence;
}

/* Sequence IDs use the low 63 bits so the cursor's high bit can carry its
 * pending-SYN_REPORT state. Zero is skipped, leaving it available for the
 * existing uninitialized-cursor convention. */
static uint64_t evdev_sequence_next(uint64_t sequence)
{
    return sequence == INPUT_EVDEV_CURSOR_SEQUENCE_MASK ? 1U : sequence + 1U;
}

static uint64_t evdev_sequence_distance(uint64_t from, uint64_t to)
{
    return to >= from ? to - from
                      : INPUT_EVDEV_CURSOR_SEQUENCE_MASK - from + to;
}

static int evdev_sequence_before(uint64_t first, uint64_t second)
{
    return first != second &&
           evdev_sequence_distance(first, second) <
               (INPUT_EVDEV_CURSOR_SEQUENCE_MASK / 2U);
}

static int evdev_sequence_before_or_equal(uint64_t first, uint64_t second)
{
    return second != 0 && (first == second ||
                           evdev_sequence_before(first, second));
}

static uint32_t evdev_slot_for_sequence(uint64_t sequence)
{
    uint64_t offset = evdev_sequence_distance(evdev_first_sequence, sequence);
    return (evdev_first_slot + (uint32_t)(offset % INPUT_EVDEV_QUEUE_CAP)) %
           INPUT_EVDEV_QUEUE_CAP;
}

/* The cursor is already stored per open file description in task_file.aux.
 * Reserve its top bit to remember the second half of an overflow notification
 * when a caller's buffer can hold SYN_DROPPED but not its following report. */
static uint64_t evdev_cursor_sequence(uint64_t cursor)
{
    return cursor & INPUT_EVDEV_CURSOR_SEQUENCE_MASK;
}

static struct input_event evdev_synthetic_sync(uint16_t code)
{
    uint64_t microseconds = time_uptime_us();
    return (struct input_event){
        .time_sec = (int64_t)(microseconds / 1000000ULL),
        .time_usec = (int64_t)(microseconds % 1000000ULL),
        .type = EV_SYN,
        .code = code,
        .value = 0,
    };
}

static int evdev_record_matches(const struct input_evdev_record *record,
                                uint32_t device_kind, uint64_t grab_token,
                                uint32_t number)
{
    return record->device_kind == device_kind &&
           (!number || record->graphical_vt == number) &&
           (!record->grab_token || record->grab_token == grab_token);
}

/** @copydoc input_evdev_identity */
const struct input_dev *input_evdev_identity(uint32_t device_kind)
{
    uint32_t index = storage_evdev_index(device_kind);
    if (index >= STORAGE_EVDEV_COUNT ||
        !__atomic_load_n(&evdev_present[index], __ATOMIC_ACQUIRE))
        return NULL;
    return input_devices[index];
}

const uint64_t *input_evdev_epoch(uint32_t kind)
{
    return input_evdev_identity(kind) ? &input_epochs[storage_evdev_index(kind)] : NULL;
}

/** @brief Publish a driver endpoint after device_add, serialized with producers. */
int input_evdev_connect(struct input_dev *dev)
{
    unsigned int index = storage_evdev_index(dev->native_kind);
    if (index < STORAGE_EVDEV_FIXED || index >= STORAGE_EVDEV_COUNT) return -EINVAL;
    uint64_t flags;
    kernel_spin_lock_irqsave(&input_lock, &flags);
    if (evdev_present[index]) {
        kernel_spin_unlock_irqrestore(&input_lock, flags);
        return -EBUSY;
    }
    input_devices[index] = dev;
    evdev_last_lost_sequence[index] = 0;
    __atomic_store_n(&evdev_present[index], 1, __ATOMIC_RELEASE);
    kernel_spin_unlock_irqrestore(&input_lock, flags);
    return 0;
}

/** @brief Invalidate prior OFDs and grabs before releasing the device reference. */
void input_evdev_disconnect(struct input_dev *dev)
{
    unsigned int index = storage_evdev_index(dev->native_kind);
    if (index < STORAGE_EVDEV_FIXED || index >= STORAGE_EVDEV_COUNT) return;
    uint64_t flags;
    kernel_spin_lock_irqsave(&input_lock, &flags);
    if (input_devices[index] == dev) {
        __atomic_store_n(&evdev_present[index], 0, __ATOMIC_RELEASE);
        __atomic_add_fetch(&input_epochs[index], 1, __ATOMIC_RELEASE);
        evdev_grab_owner[index] = evdev_grab_token[index] = 0;
        input_devices[index] = NULL;
        dev->num_vals = 0;
    }
    kernel_spin_unlock_irqrestore(&input_lock, flags);
    kernel_poll_readiness_notify();
}

static bool input_bit(const unsigned long *bits, unsigned int bit)
{
    return (bits[bit / (sizeof(long) * 8)] >> (bit % (sizeof(long) * 8))) & 1UL;
}

static void input_assign_bit(unsigned long *bits, unsigned int bit, bool value)
{
    unsigned long mask = 1UL << (bit % (sizeof(long) * 8));
    unsigned long *word = &bits[bit / (sizeof(long) * 8)];
    if (value) *word |= mask;
    else *word &= ~mask;
}

/** @brief Build the immutable event masks before publishing a device. */
void input_set_capability(struct input_dev *dev, unsigned int type, unsigned int code)
{
    unsigned long *bits;
    unsigned int count;
    switch (type) {
    case EV_KEY: bits = dev->keybit; count = KEY_CNT; break;
    case EV_REL: bits = dev->relbit; count = REL_CNT; break;
    case EV_ABS: bits = dev->absbit; count = ABS_CNT; break;
    case EV_LED: bits = dev->ledbit; count = LED_CNT; break;
    default: return;
    }
    if (code >= count) return;
    input_assign_bit(bits, code, true);
    input_assign_bit(dev->evbit, type, true);
}

void input_set_abs_params(struct input_dev *dev, unsigned int axis, int min, int max,
                          int fuzz, int flat)
{
    if (axis >= ABS_CNT || !dev->absinfo) return;
    struct input_absinfo *info = &dev->absinfo[axis];
    info->minimum = min;
    info->maximum = max;
    info->fuzz = fuzz;
    info->flat = flat;
    input_set_capability(dev, EV_ABS, axis);
}

/** @brief Initialize one permanent endpoint under input_lock before admission. */
static struct input_dev *input_init_endpoint(uint32_t kind, const char *name,
                                              const char *phys, struct input_id id)
{
    unsigned int i = storage_evdev_index(kind);
    struct input_dev *dev = &static_devices[i];
    input_devices[i] = dev;
    *dev = (struct input_dev){
        .name = name, .phys = phys, .id = id, .native_kind = kind,
        .absinfo = input_axes[i], .vals = input_values[i],
        .max_vals = sizeof(input_values[i]) / sizeof(input_values[i][0]),
    };
    __builtin_memset(dev->absinfo, 0, sizeof(input_axes[i]));
    input_assign_bit(dev->evbit, EV_SYN, true);
    return dev;
}

uint8_t input_caps_lock_active(void)
{
    return __atomic_load_n(&caps_lock_active, __ATOMIC_RELAXED);
}

/** @brief Read the keyboard NumLock state for cooked terminal input.
 * @return Nonzero while NumLock is active, otherwise zero.
 */
uint8_t input_num_lock_active(void)
{
    return __atomic_load_n(&num_lock_active, __ATOMIC_RELAXED);
}

static void evdev_publish_at(uint32_t device_kind, uint16_t type, uint16_t code,
                             int32_t value, uint64_t microseconds)
{
    struct input_evdev_record *record;
    record = &evdev_queue[evdev_next_slot];
    if (evdev_record_count == INPUT_EVDEV_QUEUE_CAP) {
        uint32_t lost_index = storage_evdev_index(record->device_kind);
        if (lost_index < STORAGE_EVDEV_COUNT) {
            evdev_last_lost_sequence[lost_index] = record->sequence;
        }
        evdev_first_sequence = evdev_sequence_next(evdev_first_sequence);
        evdev_first_slot = (evdev_first_slot + 1U) % INPUT_EVDEV_QUEUE_CAP;
    } else {
        if (!evdev_record_count) {
            evdev_first_sequence = evdev_next_sequence;
            evdev_first_slot = evdev_next_slot;
        }
        ++evdev_record_count;
    }
    *record = (struct input_evdev_record){
        .sequence = evdev_next_sequence,
        .device_kind = device_kind,
        .graphical_vt = input_graphical_vt,
        .grab_token = evdev_grab_token[storage_evdev_index(device_kind)],
        .event = {
            .time_sec = (int64_t)(microseconds / 1000000ULL),
            .time_usec = (int64_t)(microseconds % 1000000ULL),
            .type = type,
            .code = code,
            .value = value,
        },
    };
    struct input_dev *dev = input_devices[storage_evdev_index(device_kind)];
    if (type == EV_KEY && code < KEY_CNT && value != 2)
        input_assign_bit(dev->key, code, value != 0);
    if (type == EV_LED && code < LED_CNT)
        input_assign_bit(dev->led, code, value != 0);
    if (type == EV_ABS && code < ABS_CNT && !input_is_mt_value(code))
        dev->absinfo[code].value = value;
    evdev_next_sequence = evdev_sequence_next(evdev_next_sequence);
    evdev_next_slot = (evdev_next_slot + 1U) % INPUT_EVDEV_QUEUE_CAP;
}

static uint16_t evdev_keycode(uint8_t keycode)
{
    uint8_t keypad=input_keypad_linux_code(keycode);
    if(keypad)return keypad;
    /* The legacy GUI uses set-1 scan codes for cursor keys and extended
     * modifiers. Convert those exceptional values to Linux input codes; the
     * ordinary PC set-1 keyboard range already matches Linux key codes. */
    switch (keycode) {
    case 71: return KEY_HOME;
    case 72: return KEY_UP;
    case 73: return KEY_PAGEUP;
    case 75: return KEY_LEFT;
    case 77: return KEY_RIGHT;
    case 79: return KEY_END;
    case 80: return KEY_DOWN;
    case 81: return KEY_PAGEDOWN;
    case 82: return KEY_INSERT;
    case 83: return KEY_DELETE;
    case 112: return KEY_LEFTMETA;
    case 113: return KEY_RIGHTMETA;
    case 114: return KEY_COMPOSE;
    case 115: return KEY_RIGHTALT;
    case 116: return KEY_RIGHTCTRL;
    default: return keycode;
    }
}

static const uint16_t mouse_button_codes[] = {BTN_LEFT, BTN_RIGHT, BTN_MIDDLE};

static bool evdev_key_down(uint32_t index, uint16_t code)
{
    return code < KEY_CNT && input_bit(input_devices[index]->key, code);
}

/** @brief Flush a complete input packet atomically into the fan-out ring. */
static bool input_flush_locked(struct input_dev *dev)
{
    if (!dev->num_vals) return false;
    uint64_t time = time_uptime_us();
    for (unsigned i = 0; i < dev->num_vals; ++i) {
        const struct input_value *v = &dev->vals[i];
        evdev_publish_at(dev->native_kind, v->type, v->code, v->value, time);
    }
    dev->num_vals = 0;
    evdev_publish_at(dev->native_kind, EV_SYN, SYN_REPORT, 0, time);
    return true;
}

static bool input_stage_locked(struct input_dev *dev, unsigned type, unsigned code, int value)
{
    dev->vals[dev->num_vals++] = (struct input_value){type, code, value};
    return dev->num_vals == dev->max_vals && input_flush_locked(dev);
}

/** @brief Filter unsupported and redundant events without publishing partial frames.
 * The caller holds input_lock. A full staging buffer forces a sync before
 * continuing, so an IRQ never allocates and button releases are retained.
 */
static bool input_event_locked(struct input_dev *dev, unsigned type, unsigned code, int value)
{
    if (type >= EV_CNT || !input_bit(dev->evbit, type)) return false;
    switch (type) {
    case EV_SYN:
        if (code == SYN_REPORT) return input_flush_locked(dev);
        if (code != SYN_MT_REPORT && code != SYN_CONFIG) return false;
        break;
    case EV_REL:
        if (!value || code >= REL_CNT || !input_bit(dev->relbit, code)) return false;
        break;
    case EV_KEY:
        if (code >= KEY_CNT || !input_bit(dev->keybit, code)) return false;
        if (value != 2) {
            if (input_bit(dev->key, code) == !!value) return false;
            input_assign_bit(dev->key, code, !!value);
        }
        break;
    case EV_ABS: {
        if (code >= ABS_CNT || !input_bit(dev->absbit, code)) return false;
        struct input_mt *mt = dev->mt;
        if (code == ABS_MT_SLOT) {
            if (mt && value >= 0 && value < mt->num_slots) mt->slot = value;
            return false;
        }
        int *old = &dev->absinfo[code].value;
        if (input_is_mt_value(code)) {
            if (!mt) break; /* Type A reports have no persistent slot. */
            old = &mt->slots[mt->slot].abs[code - ABS_MT_FIRST];
        }
        int fuzz = dev->absinfo[code].fuzz;
        if (fuzz > 0) {
            int64_t distance = (int64_t)value - *old;
            if (distance < 0) distance = -distance;
            if (distance < fuzz / 2) return false;
            if (distance < fuzz) value = (3LL * *old + value) / 4;
            else if (distance < 2LL * fuzz) value = ((int64_t)*old + value) / 2;
        }
        if (*old == value) return false;
        *old = value;
        if (input_is_mt_value(code) && mt->slot != dev->absinfo[ABS_MT_SLOT].value) {
            /* A slot selection alone is invisible. Emit it with the first
             * changed value, never as the last event of a full packet. */
            bool flushed = dev->num_vals + 2 > dev->max_vals && input_flush_locked(dev);
            dev->absinfo[ABS_MT_SLOT].value = mt->slot;
            input_stage_locked(dev, EV_ABS, ABS_MT_SLOT, mt->slot);
            return input_stage_locked(dev, type, code, value) || flushed;
        }
        break;
    }
    case EV_LED:
        if (code >= LED_CNT || !input_bit(dev->ledbit, code) ||
            input_bit(dev->led, code) == !!value) return false;
        input_assign_bit(dev->led, code, !!value);
        break;
    default: return false;
    }
    return input_stage_locked(dev, type, code, value);
}

void input_event(struct input_dev *dev, unsigned int type, unsigned int code, int value)
{
    if (!dev) return;
    uint64_t flags;
    kernel_spin_lock_irqsave(&input_lock, &flags);
    bool published = input_evdev_identity(dev->native_kind) == dev &&
                     input_event_locked(dev, type, code, value);
    kernel_spin_unlock_irqrestore(&input_lock, flags);
    if (published) kernel_poll_readiness_notify();
}

EXPORT_SYMBOL(input_set_capability);
EXPORT_SYMBOL(input_set_abs_params);
EXPORT_SYMBOL(input_event);

/** @copydoc input_mt_configure */
void input_mt_configure(struct input_dev *dev, struct input_mt *mt, unsigned count, unsigned flags)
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
            if (!input_bit(dev->absbit, from[i])) continue;
            input_set_capability(dev, EV_ABS, to[i]);
            dev->absinfo[to[i]] = dev->absinfo[from[i]];
        }
    }
    if (flags & INPUT_MT_POINTER) {
        input_assign_bit(dev->propbit, INPUT_PROP_POINTER, true);
        for (unsigned i = 0; i < 5 && (i < 2 || i < count); ++i)
            input_set_capability(dev, EV_KEY, finger_keys[i]);
    }
    if (flags & INPUT_MT_DIRECT) input_assign_bit(dev->propbit, INPUT_PROP_DIRECT, true);
    if (flags & INPUT_MT_SEMI_MT) input_assign_bit(dev->propbit, INPUT_PROP_SEMI_MT, true);
}

static bool mt_state_locked(struct input_dev *dev, unsigned tool, bool active)
{
    struct input_mt *mt = dev->mt;
    struct input_mt_slot *slot = &mt->slots[mt->slot];
    slot->frame = mt->frame;
    int id = input_mt_get_value(slot, ABS_MT_TRACKING_ID);
    if (active && id < 0) id = input_mt_new_trkid(mt);
    input_event_locked(dev, EV_ABS, ABS_MT_TRACKING_ID, active ? id : -1);
    if (active) input_event_locked(dev, EV_ABS, ABS_MT_TOOL_TYPE, tool);
    return active;
}

static void mt_count_locked(struct input_dev *dev, int count)
{
    for (int i = 0; i < 5; ++i)
        input_event_locked(dev, EV_KEY, finger_keys[i], count == i + 1);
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
    input_event_locked(dev, EV_KEY, BTN_TOUCH, count > 0);
    if (use_count) {
        if (!count && !input_bit(dev->absbit, ABS_MT_DISTANCE) &&
            input_bit(dev->absbit, ABS_DISTANCE) && dev->absinfo[ABS_DISTANCE].value)
            count = 1;
        mt_count_locked(dev, count);
    }
    if (oldest) {
        input_event_locked(dev, EV_ABS, ABS_X, input_mt_get_value(oldest, ABS_MT_POSITION_X));
        input_event_locked(dev, EV_ABS, ABS_Y, input_mt_get_value(oldest, ABS_MT_POSITION_Y));
    }
    if (input_bit(dev->absbit, ABS_MT_PRESSURE))
        input_event_locked(dev, EV_ABS, ABS_PRESSURE,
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
                input_event_locked(dev, EV_ABS, ABS_MT_TRACKING_ID, -1);
            }
        }
    }
    if (!drop_only)
        mt_pointer_locked(dev, (mt->flags & (INPUT_MT_POINTER | INPUT_MT_SEMI_MT)) == INPUT_MT_POINTER);
    ++mt->frame;
}

/* Drivers serialize frames. The input lock also protects readers taking
 * EVIOCGMTSLOTS snapshots and prevents concurrent detach during a report. */
static bool mt_lock(struct input_dev *dev, uint64_t *flags)
{
    kernel_spin_lock_irqsave(&input_lock, flags);
    if (dev->mt && input_evdev_identity(dev->native_kind) == dev) return true;
    kernel_spin_unlock_irqrestore(&input_lock, *flags);
    return false;
}

bool input_mt_report_slot_state(struct input_dev *dev, unsigned tool, bool active)
{
    uint64_t flags;
    if (!mt_lock(dev, &flags)) return false;
    bool result = mt_state_locked(dev, tool, active);
    kernel_spin_unlock_irqrestore(&input_lock, flags);
    return result;
}
EXPORT_SYMBOL(input_mt_report_slot_state);

void input_mt_report_finger_count(struct input_dev *dev, int count)
{
    uint64_t flags;
    if (!mt_lock(dev, &flags)) return;
    mt_count_locked(dev, count);
    kernel_spin_unlock_irqrestore(&input_lock, flags);
}
EXPORT_SYMBOL(input_mt_report_finger_count);

void input_mt_report_pointer_emulation(struct input_dev *dev, bool use_count)
{
    uint64_t flags;
    if (!mt_lock(dev, &flags)) return;
    mt_pointer_locked(dev, use_count);
    kernel_spin_unlock_irqrestore(&input_lock, flags);
}
EXPORT_SYMBOL(input_mt_report_pointer_emulation);

void input_mt_drop_unused(struct input_dev *dev)
{
    uint64_t flags;
    if (!mt_lock(dev, &flags)) return;
    mt_finish_locked(dev, true);
    kernel_spin_unlock_irqrestore(&input_lock, flags);
}
EXPORT_SYMBOL(input_mt_drop_unused);

void input_mt_sync_frame(struct input_dev *dev)
{
    uint64_t flags;
    if (!mt_lock(dev, &flags)) return;
    mt_finish_locked(dev, false);
    kernel_spin_unlock_irqrestore(&input_lock, flags);
}
EXPORT_SYMBOL(input_mt_sync_frame);

int input_mt_get_slot_by_key(struct input_dev *dev, int key)
{
    uint64_t flags;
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
    kernel_spin_unlock_irqrestore(&input_lock, flags);
    return result;
}
EXPORT_SYMBOL(input_mt_get_slot_by_key);

/** @copydoc input_touchpad_register */
int input_touchpad_register(const struct input_touchpad_info *info)
{
    const uint32_t index = storage_evdev_index(STORAGE_DEV_KIND_TOUCHPAD);
    if (!info || !info->slots || info->slots > INPUT_TOUCHPAD_SLOTS ||
        info->x.minimum >= info->x.maximum || info->y.minimum >= info->y.maximum)
        return -EINVAL;
    uint64_t flags;
    kernel_spin_lock_irqsave(&input_lock, &flags);
    if (evdev_present[index]) {
        kernel_spin_unlock_irqrestore(&input_lock, flags);
        return -EBUSY;
    }
    touchpad = *info;
    touchpad.name[sizeof(touchpad.name) - 1] = 0;
    touchpad.phys[sizeof(touchpad.phys) - 1] = 0;
    struct input_dev *dev = input_init_endpoint(STORAGE_DEV_KIND_TOUCHPAD, touchpad.name,
                                                 touchpad.phys, info->id);
    input_assign_bit(dev->propbit, INPUT_PROP_BUTTONPAD, info->buttonpad);
    for (unsigned i = 0; i < 3; ++i)
        if (info->buttons & (1u << i)) input_set_capability(dev, EV_KEY, BTN_LEFT + i);
    input_set_capability(dev, EV_ABS, ABS_MT_POSITION_X);
    input_set_capability(dev, EV_ABS, ABS_MT_POSITION_Y);
    dev->absinfo[ABS_MT_POSITION_X] = info->x;
    dev->absinfo[ABS_MT_POSITION_Y] = info->y;
    dev->absinfo[ABS_MT_POSITION_X].value = info->x.minimum;
    dev->absinfo[ABS_MT_POSITION_Y].value = info->y.minimum;
    if (info->confidence) input_set_abs_params(dev, ABS_MT_TOOL_TYPE, 0, MT_TOOL_PALM, 0, 0);
    __builtin_memset(&touchpad_mt, 0, sizeof(touchpad_mt));
    input_mt_configure(dev, &touchpad_mt.mt, info->slots, INPUT_MT_POINTER);
    for (unsigned i = 0; i < info->slots; ++i) {
        input_mt_set_value(&dev->mt->slots[i], ABS_MT_POSITION_X, info->x.minimum);
        input_mt_set_value(&dev->mt->slots[i], ABS_MT_POSITION_Y, info->y.minimum);
    }
    __atomic_store_n(&evdev_present[index], 1, __ATOMIC_RELEASE);
    kernel_spin_unlock_irqrestore(&input_lock, flags);
    return 0;
}

/** @copydoc input_touchpad_report */
void input_touchpad_report(const struct input_touchpad_contact *contacts, uint32_t count,
                           uint8_t buttons)
{
    uint64_t flags;
    kernel_spin_lock_irqsave(&input_lock, &flags);
    if (!evdev_present[storage_evdev_index(STORAGE_DEV_KIND_TOUCHPAD)] ||
        count > touchpad.slots || (count && !contacts)) {
        kernel_spin_unlock_irqrestore(&input_lock, flags);
        return;
    }
    for (uint32_t i = 0; i < count; ++i) {
        for (uint32_t j = 0; j < i; ++j) {
            if (contacts[i].id == contacts[j].id) {
                kernel_spin_unlock_irqrestore(&input_lock, flags);
                return;
            }
        }
    }
    struct input_dev *dev = input_devices[storage_evdev_index(STORAGE_DEV_KIND_TOUCHPAD)];
    struct input_mt *mt = dev->mt;
    input_event_locked(dev, EV_KEY, BTN_TOUCH, count != 0);
    /* Retire missing IDs before admitting new ones. A complete replacement
     * can reuse every slot even when the previous frame was full. */
    int slots[INPUT_TOUCHPAD_SLOTS];
    for (unsigned i = 0; i < count; ++i) slots[i] = -1;
    for (int i = 0; i < mt->num_slots; ++i) {
        struct input_mt_slot *slot = &mt->slots[i];
        if (!input_mt_is_active(slot)) continue;
        unsigned j = 0;
        while (j < count && contacts[j].id != slot->key) ++j;
        if (j < count) slots[j] = i;
        else {
            mt->slot = i;
            mt_state_locked(dev, 0, false);
        }
    }
    int next = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (slots[i] < 0) {
            while (next < mt->num_slots && input_mt_is_active(&mt->slots[next])) ++next;
            if (next == mt->num_slots) break;
            slots[i] = next++;
        }
        mt->slot = slots[i];
        mt->slots[mt->slot].key = contacts[i].id;
        mt_state_locked(dev, contacts[i].palm ? MT_TOOL_PALM : MT_TOOL_FINGER, true);
        input_event_locked(dev, EV_ABS, ABS_MT_POSITION_X, contacts[i].x);
        input_event_locked(dev, EV_ABS, ABS_MT_POSITION_Y, contacts[i].y);
    }
    mt_finish_locked(dev, false);
    for (unsigned i = 0; i < 3; ++i)
        input_event_locked(dev, EV_KEY, BTN_LEFT + i, !!(buttons & (1u << i)));
    bool published = input_flush_locked(dev);
    kernel_spin_unlock_irqrestore(&input_lock, flags);
    if (published) kernel_poll_readiness_notify();
}

static void touchpad_snapshot(void)
{
    const uint32_t index = storage_evdev_index(STORAGE_DEV_KIND_TOUCHPAD);
    if (!evdev_present[index]) return;
    struct input_dev *dev = input_devices[index];
    struct input_mt *mt = dev->mt;
    input_stage_locked(dev, EV_KEY, BTN_TOUCH, evdev_key_down(index, BTN_TOUCH));
    for (int i = 0; i < mt->num_slots; ++i) {
        const struct input_mt_slot *slot = &mt->slots[i];
        input_stage_locked(dev, EV_ABS, ABS_MT_SLOT, i);
        input_stage_locked(dev, EV_ABS, ABS_MT_TRACKING_ID,
                           input_mt_get_value(slot, ABS_MT_TRACKING_ID));
        if (!input_mt_is_active(slot)) continue;
        const unsigned axes[] = {ABS_MT_POSITION_X, ABS_MT_POSITION_Y, ABS_MT_TOOL_TYPE};
        for (unsigned j = 0; j < 3; ++j)
            if (input_bit(dev->absbit, axes[j]))
                input_stage_locked(dev, EV_ABS, axes[j], input_mt_get_value(slot, axes[j]));
    }
    for (unsigned i = 0; i < 5; ++i)
        if (input_bit(dev->keybit, finger_keys[i]))
            input_stage_locked(dev, EV_KEY, finger_keys[i], evdev_key_down(index, finger_keys[i]));
    input_stage_locked(dev, EV_ABS, ABS_X, dev->absinfo[ABS_X].value);
    input_stage_locked(dev, EV_ABS, ABS_Y, dev->absinfo[ABS_Y].value);
    for (unsigned i = 0; i < 3; ++i)
        if (input_bit(dev->keybit, BTN_LEFT + i))
            input_stage_locked(dev, EV_KEY, BTN_LEFT + i, evdev_key_down(index, BTN_LEFT + i));
    input_flush_locked(dev);
}

static bool input_mouse_sync_locked(uint32_t kind, uint8_t buttons, bool snapshot)
{
    struct input_dev *dev = input_devices[storage_evdev_index(kind)];
    for (unsigned bit = 0; bit < sizeof(mouse_button_codes) / sizeof(mouse_button_codes[0]); ++bit) {
        bool down = buttons & (1u << bit);
        if (snapshot) input_stage_locked(dev, EV_KEY, mouse_button_codes[bit], down);
        else input_event_locked(dev, EV_KEY, mouse_button_codes[bit], down);
    }
    return input_flush_locked(dev);
}

/**
 * @brief Label graphical input and restore pointer state when a VT resumes.
 * @param number Graphical VT number, or zero for a text terminal.
 * The snapshot repairs releases filtered out while text owned input, including
 * when no userspace input consumer ran between the two switches.
 */
void input_set_graphical_vt(uint32_t number)
{
    uint64_t flags;
    kernel_spin_lock_irqsave(&input_lock, &flags);
    uint32_t previous = input_graphical_vt;
    input_graphical_vt = number;
    if (number && number != previous) {
        input_mouse_sync_locked(STORAGE_DEV_KIND_MOUSE,
                                evdev_mouse_buttons | vmmouse_relative_buttons, true);
        if (vmmouse_position_valid) {
            struct input_dev *abs = input_devices[storage_evdev_index(STORAGE_DEV_KIND_MOUSE_ABSOLUTE)];
            input_stage_locked(abs, EV_ABS, ABS_X, vmmouse_x);
            input_stage_locked(abs, EV_ABS, ABS_Y, vmmouse_y);
        }
        input_mouse_sync_locked(STORAGE_DEV_KIND_MOUSE_ABSOLUTE, vmmouse_absolute_buttons, true);
        touchpad_snapshot();
        /* Reconcile modifiers released on text VTs without forwarding any
         * printable key that could be part of a password. */
        const uint16_t modifiers[] = {KEY_LEFTSHIFT, KEY_RIGHTSHIFT,
            KEY_LEFTCTRL, KEY_RIGHTCTRL, KEY_LEFTALT, KEY_RIGHTALT,
            KEY_LEFTMETA, KEY_RIGHTMETA};
        for (uint32_t i = 0; i < sizeof(modifiers) / sizeof(modifiers[0]); ++i) {
            uint16_t code = modifiers[i];
            input_stage_locked(input_devices[0], EV_KEY, code, evdev_key_down(0, code));
        }
        input_flush_locked(input_devices[0]);
    }
    kernel_spin_unlock_irqrestore(&input_lock, flags);
}

/* Caller holds input_lock. */
static void push_event(const struct input_raw_event *event)
{
    if (event && event->type == INPUT_EVENT_MOUSE && head != tail) {
        uint32_t prev = (head + INPUT_QUEUE_CAP - 1U) % INPUT_QUEUE_CAP;
        if (queue[prev].type == INPUT_EVENT_MOUSE && queue[prev].buttons == event->buttons) {
            queue[prev].x = event->x;
            queue[prev].y = event->y;
            int64_t dx = (int64_t)queue[prev].dx + event->dx;
            int64_t dy = (int64_t)queue[prev].dy + event->dy;
            queue[prev].dx = dx > INT32_MAX ? INT32_MAX : dx < INT32_MIN ? INT32_MIN : (int32_t)dx;
            queue[prev].dy = dy > INT32_MAX ? INT32_MAX : dy < INT32_MIN ? INT32_MIN : (int32_t)dy;
            return;
        }
    }
    {
        uint32_t next = (head + 1U) % INPUT_QUEUE_CAP;
        if (next == tail) {
            tail = (tail + 1U) % INPUT_QUEUE_CAP;
        }
        queue[head] = *event;
        head = next;
    }
}

/** @brief Reset raw and evdev input streams and device state. */
void input_init(void)
{
    uint64_t flags;
    kernel_spin_lock_irqsave(&input_lock, &flags);
    head = 0;
    tail = 0;
    evdev_next_sequence = 1;
    evdev_first_sequence = 1;
    evdev_first_slot = 0;
    evdev_next_slot = 0;
    evdev_record_count = 0;
    for (uint32_t i = 0; i < STORAGE_EVDEV_COUNT; ++i)
        evdev_last_lost_sequence[i] = 0;
    input_graphical_vt = 0;
    pending_key_head = pending_key_tail = 0;
    evdev_mouse_buttons = 0;
    __atomic_store_n(&caps_lock_active, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&num_lock_active, 0, __ATOMIC_RELAXED);
    vmmouse_relative_buttons = 0;
    vmmouse_absolute_buttons = 0;
    vmmouse_x = vmmouse_y = 0;
    vmmouse_position_valid = false;
    evdev_next_grab_token = 1;
    struct input_dev *kbd = input_init_endpoint(STORAGE_DEV_KIND_KEYBOARD,
        "ReliefNT PS/2 Keyboard", "platform/i8042/serio0", (struct input_id){BUS_I8042, 1, 1, 0x100});
    for (unsigned int code = KEY_ESC; code <= KEY_COMPOSE; ++code)
        input_set_capability(kbd, EV_KEY, code);
    input_set_capability(kbd, EV_LED, LED_CAPSL);
    struct input_dev *mouse = input_init_endpoint(STORAGE_DEV_KIND_MOUSE,
        "ReliefNT relative mouse", "platform/i8042/serio1", (struct input_id){BUS_I8042, 1, 2, 0x100});
    struct input_dev *absolute = input_init_endpoint(STORAGE_DEV_KIND_MOUSE_ABSOLUTE,
        "VMware absolute pointer", "platform/i8042/serio1/input1", (struct input_id){BUS_I8042, 1, 3, 0x100});
    for (unsigned int code = BTN_LEFT; code <= BTN_MIDDLE; ++code) {
        input_set_capability(mouse, EV_KEY, code);
        input_set_capability(absolute, EV_KEY, code);
    }
    input_set_capability(mouse, EV_REL, REL_X);
    input_set_capability(mouse, EV_REL, REL_Y);
    input_set_capability(mouse, EV_REL, REL_WHEEL);
    input_set_abs_params(absolute, ABS_X, 0, INPUT_VMMOUSE_AXIS_MAX, 0, 0);
    input_set_abs_params(absolute, ABS_Y, 0, INPUT_VMMOUSE_AXIS_MAX, 0, 0);
    for (uint32_t i = 0; i < STORAGE_EVDEV_COUNT; ++i) {
        evdev_present[i] = i < STORAGE_EVDEV_FIXED && i != storage_evdev_index(STORAGE_DEV_KIND_TOUCHPAD);
        evdev_grab_owner[i] = 0;
        evdev_grab_token[i] = 0;
    }
    kernel_spin_unlock_irqrestore(&input_lock, flags);
}

void input_push_mouse(int32_t x, int32_t y, int32_t dx, int32_t dy, uint8_t buttons)
{
    uint64_t flags;
    struct input_raw_event event = {
        .type = INPUT_EVENT_MOUSE,
        .x = x,
        .y = y,
        .dx = dx,
        .dy = dy,
        .buttons = buttons,
    };
    kernel_spin_lock_irqsave(&input_lock, &flags);
    push_event(&event);
    evdev_mouse_buttons = buttons;
    struct input_dev *dev = input_devices[storage_evdev_index(STORAGE_DEV_KIND_MOUSE)];
    input_event_locked(dev, EV_REL, REL_X, dx);
    input_event_locked(dev, EV_REL, REL_Y, dy);
    bool published = input_mouse_sync_locked(STORAGE_DEV_KIND_MOUSE,
                                             buttons | vmmouse_relative_buttons, false);
    kernel_spin_unlock_irqrestore(&input_lock, flags);
    if (published) kernel_poll_readiness_notify();
}

void input_push_mouse_wheel(int32_t x, int32_t y, int32_t wheel, uint8_t buttons)
{
    uint64_t flags;
    struct input_raw_event event = {
        .type = INPUT_EVENT_MOUSE_WHEEL,
        .x = x,
        .y = y,
        .dy = wheel,
        .buttons = buttons,
    };
    kernel_spin_lock_irqsave(&input_lock, &flags);
    push_event(&event);
    evdev_mouse_buttons = buttons;
    struct input_dev *dev = input_devices[storage_evdev_index(STORAGE_DEV_KIND_MOUSE)];
    input_event_locked(dev, EV_REL, REL_WHEEL, wheel);
    bool published = input_mouse_sync_locked(STORAGE_DEV_KIND_MOUSE,
                                             buttons | vmmouse_relative_buttons, false);
    kernel_spin_unlock_irqrestore(&input_lock, flags);
    if (published) kernel_poll_readiness_notify();
}

/* Keep a VMware button on the device that reported its press through release. */
static void vmmouse_update_buttons(uint8_t buttons, bool absolute)
{
    vmmouse_relative_buttons &= buttons;
    vmmouse_absolute_buttons &= buttons;
    uint8_t pressed = buttons & ~(vmmouse_relative_buttons | vmmouse_absolute_buttons);
    if (absolute) vmmouse_absolute_buttons |= pressed;
    else vmmouse_relative_buttons |= pressed;
}

static bool vmmouse_sync_locked(void)
{
    bool changed = input_mouse_sync_locked(STORAGE_DEV_KIND_MOUSE_ABSOLUTE,
                                           vmmouse_absolute_buttons, false);
    return input_mouse_sync_locked(STORAGE_DEV_KIND_MOUSE,
                                   evdev_mouse_buttons | vmmouse_relative_buttons, false) || changed;
}

void input_push_vmmouse(const struct input_vmmouse_packet *packet)
{
    uint64_t flags;
    kernel_spin_lock_irqsave(&input_lock, &flags);
    struct input_dev *rel = input_devices[storage_evdev_index(STORAGE_DEV_KIND_MOUSE)];
    push_event(&packet->motion);
    if (packet->absolute) {
        struct input_dev *abs = input_devices[storage_evdev_index(STORAGE_DEV_KIND_MOUSE_ABSOLUTE)];
        /* After a mode change the first sample re-establishes both coordinates,
         * even if one axis happens to match the old value. */
        vmmouse_x = packet->absolute_x;
        vmmouse_y = packet->absolute_y;
        if (!vmmouse_position_valid) {
            input_stage_locked(abs, EV_ABS, ABS_X, vmmouse_x);
            input_stage_locked(abs, EV_ABS, ABS_Y, vmmouse_y);
        } else {
            input_event_locked(abs, EV_ABS, ABS_X, vmmouse_x);
            input_event_locked(abs, EV_ABS, ABS_Y, vmmouse_y);
        }
        vmmouse_position_valid = true;
    } else {
        input_event_locked(rel, EV_REL, REL_X, packet->motion.dx);
        input_event_locked(rel, EV_REL, REL_Y, packet->motion.dy);
        vmmouse_position_valid = false;
    }
    if (packet->wheel) {
        struct input_raw_event wheel = packet->motion;
        wheel.type = INPUT_EVENT_MOUSE_WHEEL;
        wheel.dx = 0;
        wheel.dy = packet->wheel;
        push_event(&wheel);
        input_event_locked(rel, EV_REL, REL_WHEEL, packet->wheel);
    }
    vmmouse_update_buttons(packet->motion.buttons, packet->absolute);
    bool published = vmmouse_sync_locked();
    kernel_spin_unlock_irqrestore(&input_lock, flags);
    if (published) kernel_poll_readiness_notify();
}
EXPORT_SYMBOL(input_push_vmmouse);

void input_release_vmmouse(void)
{
    uint64_t flags;
    kernel_spin_lock_irqsave(&input_lock, &flags);
    vmmouse_relative_buttons = vmmouse_absolute_buttons = 0;
    vmmouse_position_valid = false;
    bool published = vmmouse_sync_locked();
    kernel_spin_unlock_irqrestore(&input_lock, flags);
    if (published) kernel_poll_readiness_notify();
}
EXPORT_SYMBOL(input_release_vmmouse);

void input_push_key(uint8_t keycode, uint8_t pressed)
{
    uint64_t flags;
    uint16_t code = evdev_keycode(keycode);
    struct input_raw_event event = {
        .type = INPUT_EVENT_KEYBOARD,
        .keycode = keycode,
        .pressed = pressed,
    };
    kernel_spin_lock_irqsave(&input_lock, &flags);
    bool down = evdev_key_down(0, code);
    if (code == KEY_CAPSLOCK && pressed && !down) {
        __atomic_store_n(&caps_lock_active, !caps_lock_active, __ATOMIC_RELAXED);
    }
    if (code == KEY_NUMLOCK && pressed && !down)
        __atomic_store_n(&num_lock_active, !num_lock_active, __ATOMIC_RELAXED);
    event.modifiers = caps_lock_active ? 1U : 0U;
    push_event(&event);
    /* Repeat the absolute LED state before each key so readers opening late
     * or recovering from queue overflow cannot interpret keys with stale locks. */
    struct input_dev *dev = input_devices[storage_evdev_index(STORAGE_DEV_KIND_KEYBOARD)];
    bool published = false;
    if (code < KEY_CNT && input_bit(dev->keybit, code) && (pressed || down)) {
        input_stage_locked(dev, EV_LED, LED_CAPSL, caps_lock_active);
        input_event_locked(dev, EV_KEY, code, pressed ? (down ? 2 : 1) : 0);
        published = input_flush_locked(dev);
    }
    kernel_spin_unlock_irqrestore(&input_lock, flags);
    if (published) kernel_poll_readiness_notify();
}

int input_pop(struct input_raw_event *event)
{
    uint64_t flags;
    int available = 0;
    if (!event) {
        return 0;
    }
    kernel_spin_lock_irqsave(&input_lock, &flags);
    if (tail != head) {
        *event = queue[tail];
        tail = (tail + 1U) % INPUT_QUEUE_CAP;
        available = 1;
    }
    kernel_spin_unlock_irqrestore(&input_lock, flags);
    return available;
}

uint64_t input_evdev_cursor_now(void)
{
    uint64_t flags;
    uint64_t cursor;
    kernel_spin_lock_irqsave(&input_lock, &flags);
    cursor = evdev_next_sequence;
    kernel_spin_unlock_irqrestore(&input_lock, flags);
    return cursor;
}

/** @brief Accept injected evdev records written to an input device.
 * @param device_kind Keyboard or mouse device kind.
 * @param buffer Complete struct input_event records.
 * @param length Storage size in bytes.
 * @return Bytes consumed, or negative errno.
 */
int input_evdev_write(uint32_t device_kind, const void *buffer, uint32_t length)
{
    const struct input_event *records = (const struct input_event *)buffer;
    uint32_t count;
    if (!buffer && length) return -14; /* EFAULT */
    if (length % sizeof(*records) != 0) return -22; /* EINVAL */
    count = length / sizeof(*records);
    for (uint32_t i = 0; i < count; ++i) {
        const struct input_event *event = &records[i];
        if (device_kind == STORAGE_DEV_KIND_KEYBOARD &&
            event->type == EV_LED && event->code == LED_CAPSL) {
            __atomic_store_n(&caps_lock_active, event->value != 0u,
                             __ATOMIC_RELAXED);
        }
    }
    return (int)length;
}

int input_evdev_read(uint32_t device_kind, uint64_t *cursor,
                     void *buffer, uint32_t length, uint64_t grab_token)
{
    return input_evdev_read_vt(device_kind, cursor, buffer, length, grab_token, 0);
}

/** @brief Copy complete evdev records matching the requested graphical origin.
 * @param device_kind Keyboard or mouse device kind.
 * @param cursor In/out reader sequence position.
 * @param buffer Writable record storage.
 * @param length Storage size in bytes.
 * @param grab_token Open description's grab token.
 * @param number Graphical VT filter, or zero for raw input.
 * @return Bytes copied, or negative errno.
 */
int input_evdev_read_vt(uint32_t device_kind, uint64_t *cursor,
                        void *buffer, uint32_t length, uint64_t grab_token, uint32_t number)
{
    struct input_event *events = (struct input_event *)buffer;
    uint32_t index = storage_evdev_index(device_kind);
    uint32_t capacity;
    uint32_t count = 0;
    uint64_t flags;
    uint64_t sequence;
    uint64_t oldest;
    int report_pending;
    if (!cursor || !buffer || length < sizeof(*events) ||
        index >= STORAGE_EVDEV_COUNT) {
        return -22;
    }
    /* Linux read() semantics: deliver only whole events; a caller buffer that
     * is not a multiple of the record size simply holds fewer events. */
    capacity = length / sizeof(*events);
    kernel_spin_lock_irqsave(&input_lock, &flags);
    if (!evdev_present[index]) {
        kernel_spin_unlock_irqrestore(&input_lock, flags);
        return -19; /* ENODEV */
    }

    sequence = evdev_cursor_sequence(*cursor);
    report_pending = (*cursor & INPUT_EVDEV_CURSOR_SYNC_REPORT) != 0;
    oldest = evdev_oldest_sequence();
    if (sequence == 0) {
        /* An uninitialized/fresh cursor starts at the oldest retained record
         * without claiming it lost events before it existed. */
        sequence = oldest;
    } else {
        /* Only a lost record from this device needs client resynchronization;
         * other-device-only wraparound advances the cursor without false loss. */
        if (!report_pending && evdev_sequence_before(sequence, oldest) &&
            evdev_sequence_before_or_equal(
                sequence, evdev_last_lost_sequence[index])) {
            events[count++] = evdev_synthetic_sync(SYN_DROPPED);
            report_pending = 1;
        }
        if (evdev_sequence_before(sequence, oldest)) sequence = oldest;
    }
    if (report_pending && count < capacity) {
        events[count++] = evdev_synthetic_sync(SYN_REPORT);
        report_pending = 0;
        /* The synthetic report closes the loss episode at this point.
         * Drop all retained backlog: it may start mid-frame and can disagree
         * with EVIOCGKEY/EVIOCGABS state queried for recovery. Snapshot the
         * tail while holding input_lock, then resume with future records. */
        sequence = evdev_next_sequence;
    }
    while (sequence != evdev_next_sequence && count < capacity) {
        uint64_t offset = evdev_sequence_distance(oldest, sequence);
        if (offset >= evdev_record_count) break;
        const struct input_evdev_record *record =
            &evdev_queue[evdev_slot_for_sequence(sequence)];
        if (record->sequence != sequence) {
            /* The producer is locked out. Rewinding on a damaged record
             * would rescan it forever with interrupts disabled. */
            sequence = evdev_sequence_next(sequence);
            continue;
        }
        sequence = evdev_sequence_next(sequence);
        /* Route at publication time: release must not expose grabbed events
         * to other clients that did not read/poll while the grab was held. */
        if (evdev_record_matches(record, device_kind, grab_token, number)) {
            events[count++] = record->event;
        }
    }
    *cursor = sequence | (report_pending ? INPUT_EVDEV_CURSOR_SYNC_REPORT : 0);
    kernel_spin_unlock_irqrestore(&input_lock, flags);
    return (int)(count * sizeof(*events));
}

int input_evdev_available(uint32_t device_kind, uint64_t cursor,
                          uint64_t grab_token)
{
    return input_evdev_available_vt(device_kind, cursor, grab_token, 0);
}

/** @brief Check readiness using the same origin and grab rules as read.
 * @param device_kind Keyboard or mouse device kind.
 * @param cursor Reader sequence position.
 * @param grab_token Open description's grab token.
 * @param number Graphical VT filter, or zero for raw input.
 * @return Nonzero when a matching record is queued.
 */
int input_evdev_available_vt(uint32_t device_kind, uint64_t cursor,
                             uint64_t grab_token, uint32_t number)
{
    uint32_t index = storage_evdev_index(device_kind);
    uint64_t flags;
    int available = 0;
    int report_pending;
    uint64_t sequence;
    uint64_t oldest;
    if (index >= STORAGE_EVDEV_COUNT) {
        return 0;
    }
    kernel_spin_lock_irqsave(&input_lock, &flags);
    if (!evdev_present[index]) {
        kernel_spin_unlock_irqrestore(&input_lock, flags);
        return 0;
    }
    sequence = evdev_cursor_sequence(cursor);
    report_pending = (cursor & INPUT_EVDEV_CURSOR_SYNC_REPORT) != 0;
    oldest = evdev_oldest_sequence();
    if (report_pending) {
        available = 1;
    } else if (sequence != 0 && evdev_sequence_before(sequence, oldest) &&
               evdev_sequence_before_or_equal(
                   sequence, evdev_last_lost_sequence[index])) {
        /* read() must emit a loss marker even if all surviving records are
         * filtered out for this reader. */
        available = 1;
    } else {
        if (sequence == 0 || evdev_sequence_before(sequence, oldest))
            sequence = oldest;
        while (sequence != evdev_next_sequence) {
            uint64_t offset = evdev_sequence_distance(oldest, sequence);
            if (offset >= evdev_record_count) break;
            const struct input_evdev_record *record =
                &evdev_queue[evdev_slot_for_sequence(sequence)];
            if (record->sequence == sequence &&
                evdev_record_matches(record, device_kind, grab_token, number)) {
                available = 1;
                break;
            }
            sequence = evdev_sequence_next(sequence);
        }
    }
    kernel_spin_unlock_irqrestore(&input_lock, flags);
    return available;
}

/**
 * @brief Snapshot the newest event allowed by the reader's origin and grab.
 * @param device_kind Keyboard or mouse kind.
 * @param grab_token Reader's open-description grab token.
 * @param number VT filter, or zero for raw input.
 * @return Newest matching retained sequence, or zero for no visible event.
 * IRQ/task safe; acquires input_lock and scans at most the bounded ring once.
 * No pointer escapes. Ordinary active readers match the newest slot directly.
 */
uint64_t input_evdev_event_generation_vt(uint32_t device_kind,
                                        uint64_t grab_token, uint32_t number)
{
    uint32_t index = storage_evdev_index(device_kind);
    uint64_t flags, generation = 0;
    if (index >= STORAGE_EVDEV_COUNT) return 0;
    kernel_spin_lock_irqsave(&input_lock, &flags);
    if (evdev_present[index]) {
        uint32_t slot = evdev_next_slot;
        for (uint32_t count = evdev_record_count; count; --count) {
            slot = (slot + INPUT_EVDEV_QUEUE_CAP - 1u) % INPUT_EVDEV_QUEUE_CAP;
            const struct input_evdev_record *record = &evdev_queue[slot];
            if (evdev_record_matches(record, device_kind, grab_token, number)) {
                generation = record->sequence;
                break;
            }
        }
    }
    kernel_spin_unlock_irqrestore(&input_lock, flags);
    return generation;
}

int64_t input_evdev_grab(uint32_t device_kind, uint64_t current_token,
                         int enable, uint32_t pid)
{
    uint32_t index = storage_evdev_index(device_kind);
    uint64_t flags;
    int64_t token;
    if (index >= STORAGE_EVDEV_COUNT || !pid) return -22;
    kernel_spin_lock_irqsave(&input_lock, &flags);
    if (!enable) {
        /* The open file description owns the grab, so dropping it is keyed on
         * the token: a forked child closing the shared description must be
         * able to release it even though it never called EVIOCGRAB itself. */
        if (!current_token || current_token != evdev_grab_token[index]) {
            kernel_spin_unlock_irqrestore(&input_lock, flags);
            return -22; /* EINVAL, including release without any grab */
        }
        evdev_grab_owner[index] = 0;
        evdev_grab_token[index] = 0;
        kernel_spin_unlock_irqrestore(&input_lock, flags);
        return (int64_t)current_token; /* OFD identity outlives its active grab. */
    }
    if (evdev_grab_token[index] != 0) {
        kernel_spin_unlock_irqrestore(&input_lock, flags);
        return -16; /* EBUSY */
    }
    if (evdev_next_grab_token == 0) evdev_next_grab_token = 1;
    evdev_grab_token[index] = current_token ? current_token : evdev_next_grab_token++;
    evdev_grab_owner[index] = pid;
    token = (int64_t)evdev_grab_token[index];
    kernel_spin_unlock_irqrestore(&input_lock, flags);
    return token;
}

void input_evdev_release(uint32_t device_kind, uint64_t grab_token)
{
    uint32_t index = storage_evdev_index(device_kind);
    uint64_t flags;
    if (index >= STORAGE_EVDEV_COUNT || !grab_token) return;
    kernel_spin_lock_irqsave(&input_lock, &flags);
    /* Only the matching open file description may release its grab; the
     * closing process is irrelevant because fork()/dup() share the token. */
    if (evdev_grab_token[index] == grab_token) {
        evdev_grab_token[index] = 0;
        evdev_grab_owner[index] = 0;
    }
    kernel_spin_unlock_irqrestore(&input_lock, flags);
}

uint32_t input_evdev_key_state(uint32_t device_kind, void *buffer, uint32_t length)
{
    uint32_t index = storage_evdev_index(device_kind);
    uint64_t flags;
    if (!buffer || !length) return 0;
    uint32_t copy = length < INPUT_EVDEV_KEY_BYTES ? length : INPUT_EVDEV_KEY_BYTES;
    kernel_spin_lock_irqsave(&input_lock, &flags);
    if (index < STORAGE_EVDEV_COUNT && evdev_present[index])
        __builtin_memcpy(buffer, input_devices[index]->key, copy);
    else
        __builtin_memset(buffer, 0, copy);
    kernel_spin_unlock_irqrestore(&input_lock, flags);
    return copy;
}

/** @brief Export the same capability words used for event admission and sysfs. */
void input_evdev_capabilities(uint32_t kind, uint32_t type, void *buffer, uint32_t length)
{
    const struct input_dev *dev = input_evdev_identity(kind);
    if (!buffer || !length) return;
    __builtin_memset(buffer, 0, length);
    if (!dev) return;
    const unsigned long *bits;
    size_t bytes;
    switch (type) {
    case 0: bits = dev->evbit; bytes = sizeof(dev->evbit); break;
    case EV_KEY: bits = dev->keybit; bytes = sizeof(dev->keybit); break;
    case EV_REL: bits = dev->relbit; bytes = sizeof(dev->relbit); break;
    case EV_ABS: bits = dev->absbit; bytes = sizeof(dev->absbit); break;
    case EV_LED: bits = dev->ledbit; bytes = sizeof(dev->ledbit); break;
    default: return;
    }
    __builtin_memcpy(buffer, bits, bytes < length ? bytes : length);
}

int input_evdev_absinfo(uint32_t axis, struct input_absinfo *info)
{
    uint64_t flags;
    if (!info || axis > ABS_MAX) return -22;
    kernel_spin_lock_irqsave(&input_lock, &flags);
    *info = input_axes[storage_evdev_index(STORAGE_DEV_KIND_MOUSE_ABSOLUTE)][axis];
    kernel_spin_unlock_irqrestore(&input_lock, flags);
    return 0;
}

/** @copydoc input_evdev_device_absinfo */
int input_evdev_device_absinfo(uint32_t kind, uint32_t axis, struct input_absinfo *info)
{
    if (!info || axis >= ABS_CNT) return -EINVAL;
    uint64_t flags;
    kernel_spin_lock_irqsave(&input_lock, &flags);
    const struct input_dev *dev = input_evdev_identity(kind);
    int rc = !dev ? -ENODEV : !input_bit(dev->evbit, EV_ABS) ? -EINVAL : 0;
    if (!rc) *info = dev->absinfo[axis];
    kernel_spin_unlock_irqrestore(&input_lock, flags);
    return rc;
}

/** @copydoc input_evdev_properties */
uint32_t input_evdev_properties(uint32_t kind)
{
    const struct input_dev *dev = input_evdev_identity(kind);
    return dev ? (uint32_t)dev->propbit[0] : 0;
}

/** @copydoc input_evdev_mt_slots */
int input_evdev_mt_slots(uint32_t kind, uint32_t axis, int32_t *values, uint32_t count)
{
    if (!input_is_mt_value(axis)) return -EINVAL;
    uint64_t flags;
    kernel_spin_lock_irqsave(&input_lock, &flags);
    const struct input_dev *dev = input_evdev_identity(kind);
    if (!dev || !dev->mt) {
        kernel_spin_unlock_irqrestore(&input_lock, flags);
        return -EINVAL;
    }
    if (count > (unsigned)dev->mt->num_slots) count = dev->mt->num_slots;
    if (values) {
        for (unsigned i = 0; i < count; ++i) {
            int32_t value = input_mt_get_value(&dev->mt->slots[i], axis);
            __builtin_memcpy((unsigned char *)values + i * sizeof(value), &value, sizeof(value));
        }
    }
    kernel_spin_unlock_irqrestore(&input_lock, flags);
    return (int)count;
}

int input_evdev_present(uint32_t device_kind)
{
    uint32_t index = storage_evdev_index(device_kind);
    uint64_t flags;
    int present;
    if (index >= STORAGE_EVDEV_COUNT) return 0;
    kernel_spin_lock_irqsave(&input_lock, &flags);
    present = evdev_present[index];
    kernel_spin_unlock_irqrestore(&input_lock, flags);
    return present;
}
