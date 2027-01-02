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
#include <reliefnt/power.h>
#include <reliefnt/export.h>
#include <linux/input.h>
#include <linux/kd.h>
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
static uint8_t vmmouse_relative_buttons;
static uint8_t vmmouse_absolute_buttons;
static uint16_t vmmouse_x, vmmouse_y;
static bool vmmouse_position_valid;
static uint8_t evdev_key_state[STORAGE_EVDEV_COUNT][INPUT_EVDEV_KEY_BYTES];
static uint8_t evdev_present[STORAGE_EVDEV_COUNT];
static uint32_t evdev_grab_owner[STORAGE_EVDEV_COUNT];
static uint64_t evdev_grab_token[STORAGE_EVDEV_COUNT];
static uint64_t evdev_next_grab_token = 1;
static struct kernel_spinlock input_lock = KERNEL_SPINLOCK_INIT;
static uint32_t input_graphical_vt;
static struct { uint8_t keycode, pressed; } pending_keys[INPUT_QUEUE_CAP];
static uint32_t pending_key_head, pending_key_tail;

struct touchpad_slot {
    uint32_t id;
    int32_t tracking, x, y, tool;
};

static struct input_touchpad_info touchpad;
static struct input_evdev_identity touchpad_identity;
static struct touchpad_slot touchpad_slots[INPUT_TOUCHPAD_SLOTS];
static uint32_t touchpad_next_tracking, touchpad_selected;
static int32_t touchpad_x, touchpad_y;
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
#ifdef CONFIG_ACPI_LAPTOP_POWER
    if (pressed)
        power_notify_wake();
#endif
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
const struct input_evdev_identity *input_evdev_identity(uint32_t device_kind)
{
    static const struct input_evdev_identity devices[STORAGE_EVDEV_COUNT] = {
        { { BUS_I8042, 0x0001, 0x0001, 0x0100 },
          "ReliefNT PS/2 Keyboard", "platform/i8042/serio0" },
        { { BUS_I8042, 0x0001, 0x0002, 0x0100 },
          "ReliefNT relative mouse", "platform/i8042/serio1" },
        { { BUS_I8042, 0x0001, 0x0003, 0x0100 },
          "VMware absolute pointer", "platform/i8042/serio1/input1" },
    };
    uint32_t index = storage_evdev_index(device_kind);
    if (device_kind == STORAGE_DEV_KIND_TOUCHPAD)
        return __atomic_load_n(&evdev_present[index], __ATOMIC_ACQUIRE) ? &touchpad_identity : NULL;
    return index < STORAGE_EVDEV_COUNT ? &devices[index] : NULL;
}

/* Linux packs the current flags in bits 0..2 and defaults in bits 4..6.
 * Slot zero covers early keyboard input before the VTs are initialized. */
static uint8_t vt_lock_flags[VT_COUNT + 1];

/** @copydoc input_vt_lock_flags */
uint8_t input_vt_lock_flags(uint32_t number)
{
    if (number > VT_COUNT) return 0;
    return __atomic_load_n(&vt_lock_flags[number], __ATOMIC_RELAXED);
}

/** @copydoc input_vt_set_lock_flags */
int input_vt_set_lock_flags(uint32_t number, uint64_t flags)
{
    if (!number || number > VT_COUNT || (flags & ~0x77ULL)) return -EINVAL;
    __atomic_store_n(&vt_lock_flags[number], (uint8_t)flags, __ATOMIC_RELAXED);
    return 0;
}

uint8_t input_caps_lock_active(void)
{
    return (input_vt_lock_flags(pty_vt_active()) & K_CAPSLOCK) != 0;
}

/** @brief Read the keyboard NumLock state for cooked terminal input.
 * @return Nonzero while NumLock is active, otherwise zero.
 */
uint8_t input_num_lock_active(void)
{
    return (input_vt_lock_flags(pty_vt_active()) & K_NUMLOCK) != 0;
}

static void evdev_set_key(uint32_t index, uint16_t code, int32_t value)
{
    if (code < KEY_CNT && value != 0) {
        evdev_key_state[index][code / 8U] |= (uint8_t)(1U << (code % 8U));
    } else if (code < KEY_CNT) {
        evdev_key_state[index][code / 8U] &= (uint8_t)~(1U << (code % 8U));
    }
}

static void evdev_publish(uint32_t device_kind, uint16_t type, uint16_t code,
                          int32_t value)
{
    struct input_evdev_record *record;
    uint64_t microseconds = time_uptime_us();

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
    if (type == EV_KEY) evdev_set_key(storage_evdev_index(device_kind), code, value);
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
    return (evdev_key_state[index][code / 8U] >> (code % 8U)) & 1U;
}

static void touchpad_select(uint32_t slot)
{
    if (slot == touchpad_selected) return;
    touchpad_selected = slot;
    evdev_publish(STORAGE_DEV_KIND_TOUCHPAD, EV_ABS, ABS_MT_SLOT, slot);
}

static void touchpad_key(uint16_t code, bool down, bool snapshot)
{
    uint32_t index = storage_evdev_index(STORAGE_DEV_KIND_TOUCHPAD);
    if (snapshot || evdev_key_down(index, code) != down)
        evdev_publish(STORAGE_DEV_KIND_TOUCHPAD, EV_KEY, code, down);
}

static void touchpad_summary(uint8_t buttons, bool snapshot)
{
    uint32_t count = 0, age = 0;
    const struct touchpad_slot *first = NULL;
    for (uint32_t i = 0; i < touchpad.slots; ++i) {
        const struct touchpad_slot *slot = &touchpad_slots[i];
        if (slot->tracking < 0) continue;
        ++count;
        uint32_t elapsed = (touchpad_next_tracking - (uint32_t)slot->tracking) & UINT16_MAX;
        if (!first || elapsed > age) {
            first = slot;
            age = elapsed;
        }
    }
    for (uint32_t i = 0; i < touchpad.slots && i < sizeof(finger_keys) / sizeof(finger_keys[0]); ++i)
        touchpad_key(finger_keys[i], count == i + 1, snapshot);
    if (first) {
        if (touchpad_x != first->x || snapshot)
            evdev_publish(STORAGE_DEV_KIND_TOUCHPAD, EV_ABS, ABS_X, first->x);
        if (touchpad_y != first->y || snapshot)
            evdev_publish(STORAGE_DEV_KIND_TOUCHPAD, EV_ABS, ABS_Y, first->y);
        touchpad_x = first->x;
        touchpad_y = first->y;
    }
    for (uint32_t i = 0; i < 3; ++i)
        if (touchpad.buttons & (1u << i))
            touchpad_key(BTN_LEFT + i, (buttons & (1u << i)) != 0, snapshot);
}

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
    touchpad_identity = (struct input_evdev_identity){info->id, touchpad.name, touchpad.phys};
    touchpad_selected = 0;
    touchpad_next_tracking = 0;
    touchpad_x = info->x.minimum;
    touchpad_y = info->y.minimum;
    for (uint32_t i = 0; i < info->slots; ++i)
        touchpad_slots[i] = (struct touchpad_slot){.tracking = -1,
            .x = info->x.minimum, .y = info->y.minimum};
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
    uint64_t sequence = evdev_next_sequence;
    /* BTN_TOUCH precedes the rest of the frame, including MT slot changes. */
    touchpad_key(BTN_TOUCH, count != 0, false);
    int8_t slots[INPUT_TOUCHPAD_SLOTS];
    __builtin_memset(slots, -1, sizeof(slots));
    for (uint32_t i = 0; i < touchpad.slots; ++i) {
        struct touchpad_slot *slot = &touchpad_slots[i];
        if (slot->tracking < 0) continue;
        uint32_t contact = 0;
        while (contact < count && contacts[contact].id != slot->id)
            ++contact;
        if (contact < count) {
            slots[contact] = i;
        } else {
            touchpad_select(i);
            slot->tracking = -1;
            evdev_publish(STORAGE_DEV_KIND_TOUCHPAD, EV_ABS, ABS_MT_TRACKING_ID, -1);
        }
    }
    uint32_t free_slot = 0;
    for (uint32_t i = 0; i < count; ++i) {
        bool fresh = slots[i] < 0;
        if (fresh) {
            while (free_slot < touchpad.slots && touchpad_slots[free_slot].tracking >= 0)
                ++free_slot;
            if (free_slot == touchpad.slots) break;
            slots[i] = free_slot++;
        }
        struct touchpad_slot *slot = &touchpad_slots[(uint32_t)slots[i]];
        int32_t tool = contacts[i].palm ? MT_TOOL_PALM : MT_TOOL_FINGER;
        if (fresh || slot->x != contacts[i].x || slot->y != contacts[i].y ||
            (touchpad.confidence && slot->tool != tool))
            touchpad_select((uint32_t)slots[i]);
        if (fresh) {
            slot->id = contacts[i].id;
            slot->tracking = touchpad_next_tracking++ & UINT16_MAX;
            evdev_publish(STORAGE_DEV_KIND_TOUCHPAD, EV_ABS, ABS_MT_TRACKING_ID, slot->tracking);
        }
        if (fresh || slot->x != contacts[i].x)
            evdev_publish(STORAGE_DEV_KIND_TOUCHPAD, EV_ABS, ABS_MT_POSITION_X, contacts[i].x);
        if (fresh || slot->y != contacts[i].y)
            evdev_publish(STORAGE_DEV_KIND_TOUCHPAD, EV_ABS, ABS_MT_POSITION_Y, contacts[i].y);
        if (touchpad.confidence && (fresh || slot->tool != tool))
            evdev_publish(STORAGE_DEV_KIND_TOUCHPAD, EV_ABS, ABS_MT_TOOL_TYPE, tool);
        slot->x = contacts[i].x;
        slot->y = contacts[i].y;
        slot->tool = tool;
    }
    touchpad_summary(buttons, false);
    bool published = evdev_next_sequence != sequence;
    if (published) evdev_publish(STORAGE_DEV_KIND_TOUCHPAD, EV_SYN, SYN_REPORT, 0);
    kernel_spin_unlock_irqrestore(&input_lock, flags);
    if (published) kernel_poll_readiness_notify();
}

static void touchpad_snapshot(void)
{
    const uint32_t index = storage_evdev_index(STORAGE_DEV_KIND_TOUCHPAD);
    if (!evdev_present[index]) return;
    touchpad_key(BTN_TOUCH, evdev_key_down(index, BTN_TOUCH), true);
    /* The incoming VT has its own last observed slot selection. */
    touchpad_selected = UINT32_MAX;
    for (uint32_t i = 0; i < touchpad.slots; ++i) {
        touchpad_select(i);
        const struct touchpad_slot *slot = &touchpad_slots[i];
        evdev_publish(STORAGE_DEV_KIND_TOUCHPAD, EV_ABS, ABS_MT_TRACKING_ID, slot->tracking);
        if (slot->tracking < 0) continue;
        evdev_publish(STORAGE_DEV_KIND_TOUCHPAD, EV_ABS, ABS_MT_POSITION_X, slot->x);
        evdev_publish(STORAGE_DEV_KIND_TOUCHPAD, EV_ABS, ABS_MT_POSITION_Y, slot->y);
        if (touchpad.confidence)
            evdev_publish(STORAGE_DEV_KIND_TOUCHPAD, EV_ABS, ABS_MT_TOOL_TYPE, slot->tool);
    }
    uint8_t buttons = 0;
    for (uint32_t i = 0; i < 3; ++i)
        if (evdev_key_down(index, BTN_LEFT + i)) buttons |= 1u << i;
    touchpad_summary(buttons, true);
    evdev_publish(STORAGE_DEV_KIND_TOUCHPAD, EV_SYN, SYN_REPORT, 0);
}

static bool evdev_publish_mouse_buttons(uint32_t kind, uint8_t buttons, bool snapshot)
{
    uint32_t index = storage_evdev_index(kind);
    bool published = false;
    for (uint32_t bit = 0; bit < sizeof(mouse_button_codes) / sizeof(mouse_button_codes[0]); ++bit) {
        uint16_t code = mouse_button_codes[bit];
        bool down = (buttons & (1U << bit)) != 0;
        if (snapshot || down != evdev_key_down(index, code)) {
            evdev_publish(kind, EV_KEY, code, down);
            published = true;
        }
    }
    return published;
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
        evdev_publish_mouse_buttons(STORAGE_DEV_KIND_MOUSE,
                                    evdev_mouse_buttons | vmmouse_relative_buttons, true);
        evdev_publish(STORAGE_DEV_KIND_MOUSE, EV_SYN, SYN_REPORT, 0);
        if (vmmouse_position_valid) {
            evdev_publish(STORAGE_DEV_KIND_MOUSE_ABSOLUTE, EV_ABS, ABS_X, vmmouse_x);
            evdev_publish(STORAGE_DEV_KIND_MOUSE_ABSOLUTE, EV_ABS, ABS_Y, vmmouse_y);
        }
        evdev_publish_mouse_buttons(STORAGE_DEV_KIND_MOUSE_ABSOLUTE,
                                    vmmouse_absolute_buttons, true);
        evdev_publish(STORAGE_DEV_KIND_MOUSE_ABSOLUTE, EV_SYN, SYN_REPORT, 0);
        touchpad_snapshot();
        /* Reconcile modifiers released on text VTs without forwarding any
         * printable key that could be part of a password. */
        const uint16_t modifiers[] = {KEY_LEFTSHIFT, KEY_RIGHTSHIFT,
            KEY_LEFTCTRL, KEY_RIGHTCTRL, KEY_LEFTALT, KEY_RIGHTALT,
            KEY_LEFTMETA, KEY_RIGHTMETA};
        for (uint32_t i = 0; i < sizeof(modifiers) / sizeof(modifiers[0]); ++i) {
            uint16_t code = modifiers[i];
            evdev_publish(STORAGE_DEV_KIND_KEYBOARD, EV_KEY, code, evdev_key_down(0, code));
        }
        evdev_publish(STORAGE_DEV_KIND_KEYBOARD, EV_SYN, SYN_REPORT, 0);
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
    for (unsigned vt = 0; vt <= VT_COUNT; ++vt)
        __atomic_store_n(&vt_lock_flags[vt], 0, __ATOMIC_RELAXED);
    vmmouse_relative_buttons = 0;
    vmmouse_absolute_buttons = 0;
    vmmouse_x = vmmouse_y = 0;
    vmmouse_position_valid = false;
    evdev_next_grab_token = 1;
    for (uint32_t i = 0; i < STORAGE_EVDEV_COUNT; ++i) {
        evdev_present[i] = i != storage_evdev_index(STORAGE_DEV_KIND_TOUCHPAD);
        evdev_grab_owner[i] = 0;
        evdev_grab_token[i] = 0;
    }
    __builtin_memset(evdev_key_state, 0, sizeof(evdev_key_state));
    kernel_spin_unlock_irqrestore(&input_lock, flags);
}

static bool evdev_publish_relative_axes(int32_t dx, int32_t dy)
{
    if (dx) evdev_publish(STORAGE_DEV_KIND_MOUSE, EV_REL, REL_X, dx);
    if (dy) evdev_publish(STORAGE_DEV_KIND_MOUSE, EV_REL, REL_Y, dy);
    return dx || dy;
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
    bool published = evdev_publish_relative_axes(dx, dy);
    published |= evdev_publish_mouse_buttons(STORAGE_DEV_KIND_MOUSE,
                                            buttons | vmmouse_relative_buttons, false);
    if (published) evdev_publish(STORAGE_DEV_KIND_MOUSE, EV_SYN, SYN_REPORT, 0);
    kernel_spin_unlock_irqrestore(&input_lock, flags);
    if (published) kernel_poll_readiness_notify();
}

void input_push_mouse_wheel(int32_t x, int32_t y, int32_t wheel, uint8_t buttons)
{
    uint64_t flags;
    uint8_t published = 0;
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
    if (wheel != 0) {
        evdev_publish(STORAGE_DEV_KIND_MOUSE, EV_REL, REL_WHEEL, wheel);
        published = 1;
    }
    if (evdev_publish_mouse_buttons(STORAGE_DEV_KIND_MOUSE,
                                    buttons | vmmouse_relative_buttons, false)) {
        published = 1;
    }
    if (published) {
        evdev_publish(STORAGE_DEV_KIND_MOUSE, EV_SYN, SYN_REPORT, 0);
    }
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

static bool vmmouse_publish_absolute(uint16_t x, uint16_t y)
{
    bool changed_x = !vmmouse_position_valid || x != vmmouse_x;
    bool changed_y = !vmmouse_position_valid || y != vmmouse_y;
    if (changed_x) evdev_publish(STORAGE_DEV_KIND_MOUSE_ABSOLUTE, EV_ABS, ABS_X, x);
    if (changed_y) evdev_publish(STORAGE_DEV_KIND_MOUSE_ABSOLUTE, EV_ABS, ABS_Y, y);
    vmmouse_x = x;
    vmmouse_y = y;
    vmmouse_position_valid = true;
    return changed_x || changed_y;
}

void input_push_vmmouse(const struct input_vmmouse_packet *packet)
{
    uint64_t flags;
    bool absolute_changed = false, relative_changed = false;
    kernel_spin_lock_irqsave(&input_lock, &flags);
    push_event(&packet->motion);
    if (packet->absolute) {
        absolute_changed = vmmouse_publish_absolute(packet->absolute_x, packet->absolute_y);
    } else {
        relative_changed = evdev_publish_relative_axes(packet->motion.dx, packet->motion.dy);
        vmmouse_position_valid = false;
    }
    if (packet->wheel) {
        struct input_raw_event wheel = packet->motion;
        wheel.type = INPUT_EVENT_MOUSE_WHEEL;
        wheel.dx = 0;
        wheel.dy = packet->wheel;
        push_event(&wheel);
        evdev_publish(STORAGE_DEV_KIND_MOUSE, EV_REL, REL_WHEEL, packet->wheel);
        relative_changed = true;
    }
    vmmouse_update_buttons(packet->motion.buttons, packet->absolute);
    absolute_changed |= evdev_publish_mouse_buttons(STORAGE_DEV_KIND_MOUSE_ABSOLUTE,
                                                   vmmouse_absolute_buttons, false);
    relative_changed |= evdev_publish_mouse_buttons(STORAGE_DEV_KIND_MOUSE,
                                                   evdev_mouse_buttons | vmmouse_relative_buttons,
                                                   false);
    if (absolute_changed) evdev_publish(STORAGE_DEV_KIND_MOUSE_ABSOLUTE, EV_SYN, SYN_REPORT, 0);
    if (relative_changed) evdev_publish(STORAGE_DEV_KIND_MOUSE, EV_SYN, SYN_REPORT, 0);
    kernel_spin_unlock_irqrestore(&input_lock, flags);
    if (absolute_changed || relative_changed) kernel_poll_readiness_notify();
}
EXPORT_SYMBOL(input_push_vmmouse);

void input_release_vmmouse(void)
{
    uint64_t flags;
    kernel_spin_lock_irqsave(&input_lock, &flags);
    vmmouse_relative_buttons = vmmouse_absolute_buttons = 0;
    vmmouse_position_valid = false;
    bool absolute_changed = evdev_publish_mouse_buttons(STORAGE_DEV_KIND_MOUSE_ABSOLUTE, 0, false);
    bool relative_changed = evdev_publish_mouse_buttons(STORAGE_DEV_KIND_MOUSE,
                                                        evdev_mouse_buttons, false);
    if (absolute_changed) evdev_publish(STORAGE_DEV_KIND_MOUSE_ABSOLUTE, EV_SYN, SYN_REPORT, 0);
    if (relative_changed) evdev_publish(STORAGE_DEV_KIND_MOUSE, EV_SYN, SYN_REPORT, 0);
    kernel_spin_unlock_irqrestore(&input_lock, flags);
    if (absolute_changed || relative_changed) kernel_poll_readiness_notify();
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
    uint32_t vt = pty_vt_active();
    if (pressed && !down && vt <= VT_COUNT) {
        uint8_t toggle = 0;
        if (code == KEY_CAPSLOCK) toggle = K_CAPSLOCK;
        if (code == KEY_NUMLOCK) toggle = K_NUMLOCK;
        if (code == KEY_SCROLLLOCK) toggle = K_SCROLLLOCK;
        if (toggle) __atomic_fetch_xor(&vt_lock_flags[vt], toggle, __ATOMIC_RELAXED);
    }
    event.modifiers = (input_vt_lock_flags(vt) & K_CAPSLOCK) != 0;
    push_event(&event);
    /* Repeat the absolute LED state before each key so readers opening late
     * or recovering from queue overflow cannot interpret keys with stale locks. */
    evdev_publish(STORAGE_DEV_KIND_KEYBOARD, EV_LED, LED_CAPSL, event.modifiers);
    evdev_publish(STORAGE_DEV_KIND_KEYBOARD, EV_KEY, code,
                  pressed ? (down ? 2 : 1) : 0);
    evdev_publish(STORAGE_DEV_KIND_KEYBOARD, EV_SYN, SYN_REPORT, 0);
    kernel_spin_unlock_irqrestore(&input_lock, flags);
    kernel_poll_readiness_notify();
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
            uint32_t vt = pty_vt_active();
            if (vt > VT_COUNT) return -EINVAL;
            if (event->value)
                __atomic_fetch_or(&vt_lock_flags[vt], K_CAPSLOCK, __ATOMIC_RELAXED);
            else
                __atomic_fetch_and(&vt_lock_flags[vt], (uint8_t)~K_CAPSLOCK, __ATOMIC_RELAXED);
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
    if (index < STORAGE_EVDEV_COUNT)
        __builtin_memcpy(buffer, evdev_key_state[index], copy);
    else
        __builtin_memset(buffer, 0, copy);
    kernel_spin_unlock_irqrestore(&input_lock, flags);
    return copy;
}

static void input_evdev_set_cap(uint8_t *bits, uint32_t capacity, uint32_t bit)
{
    if (bits && bit / 8U < capacity) {
        bits[bit / 8U] |= (uint8_t)(1U << (bit % 8U));
    }
}

/** @brief Return the event types and axes supported by the normalized stream. */
void input_evdev_capabilities(uint32_t device_kind, uint32_t event_type,
                              void *buffer, uint32_t length)
{
    uint8_t bits[INPUT_EVDEV_KEY_BYTES] = {0};
    uint32_t copy = length < sizeof(bits) ? length : sizeof(bits);
    if (!buffer || !length) return;
    if (event_type == 0) {
        input_evdev_set_cap(bits, sizeof(bits), EV_SYN);
        input_evdev_set_cap(bits, sizeof(bits), EV_KEY);
        if (device_kind == STORAGE_DEV_KIND_KEYBOARD) {
            input_evdev_set_cap(bits, sizeof(bits), EV_LED);
        }
        if (device_kind == STORAGE_DEV_KIND_MOUSE)
            input_evdev_set_cap(bits, sizeof(bits), EV_REL);
        if (device_kind == STORAGE_DEV_KIND_MOUSE_ABSOLUTE ||
            device_kind == STORAGE_DEV_KIND_TOUCHPAD)
            input_evdev_set_cap(bits, sizeof(bits), EV_ABS);
    } else if (event_type == EV_KEY) {
        if (device_kind == STORAGE_DEV_KIND_KEYBOARD) {
            for (uint32_t key = KEY_ESC; key <= KEY_COMPOSE; ++key) {
                input_evdev_set_cap(bits, sizeof(bits), key);
            }
        } else if (device_kind == STORAGE_DEV_KIND_TOUCHPAD) {
            if (input_evdev_present(device_kind)) {
                input_evdev_set_cap(bits, sizeof(bits), BTN_TOUCH);
                for (uint32_t i = 0; i < touchpad.slots && i < sizeof(finger_keys) / sizeof(finger_keys[0]); ++i)
                    input_evdev_set_cap(bits, sizeof(bits), finger_keys[i]);
                for (uint32_t i = 0; i < 3; ++i)
                    if (touchpad.buttons & (1u << i)) input_evdev_set_cap(bits, sizeof(bits), BTN_LEFT + i);
            }
        } else {
            input_evdev_set_cap(bits, sizeof(bits), BTN_LEFT);
            input_evdev_set_cap(bits, sizeof(bits), BTN_RIGHT);
            input_evdev_set_cap(bits, sizeof(bits), BTN_MIDDLE);
        }
    } else if (event_type == EV_LED && device_kind == STORAGE_DEV_KIND_KEYBOARD) {
        input_evdev_set_cap(bits, sizeof(bits), LED_CAPSL);
    } else if (event_type == EV_REL &&
               device_kind == STORAGE_DEV_KIND_MOUSE) {
        input_evdev_set_cap(bits, sizeof(bits), REL_X);
        input_evdev_set_cap(bits, sizeof(bits), REL_Y);
        input_evdev_set_cap(bits, sizeof(bits), REL_WHEEL);
    } else if (event_type == EV_ABS && device_kind == STORAGE_DEV_KIND_MOUSE_ABSOLUTE) {
        input_evdev_set_cap(bits, sizeof(bits), ABS_X);
        input_evdev_set_cap(bits, sizeof(bits), ABS_Y);
    } else if (event_type == EV_ABS && device_kind == STORAGE_DEV_KIND_TOUCHPAD) {
        const uint16_t axes[] = {ABS_X, ABS_Y, ABS_MT_SLOT, ABS_MT_TRACKING_ID,
                                 ABS_MT_POSITION_X, ABS_MT_POSITION_Y};
        for (uint32_t i = 0; i < sizeof(axes) / sizeof(axes[0]); ++i)
            input_evdev_set_cap(bits, sizeof(bits), axes[i]);
        if (input_evdev_present(device_kind) && touchpad.confidence)
            input_evdev_set_cap(bits, sizeof(bits), ABS_MT_TOOL_TYPE);
    }
    for (uint32_t i = 0; i < copy; ++i) {
        ((uint8_t *)buffer)[i] = bits[i];
    }
    for (uint32_t i = copy; i < length; ++i) {
        ((uint8_t *)buffer)[i] = 0;
    }
}

int input_evdev_absinfo(uint32_t axis, struct input_absinfo *info)
{
    uint64_t flags;
    if (!info || axis > ABS_MAX) return -22;
    kernel_spin_lock_irqsave(&input_lock, &flags);
    *info = (struct input_absinfo){0};
    if (axis == ABS_X || axis == ABS_Y) {
        info->value = axis == ABS_X ? vmmouse_x : vmmouse_y;
        info->maximum = INPUT_VMMOUSE_AXIS_MAX;
    }
    kernel_spin_unlock_irqrestore(&input_lock, flags);
    return 0;
}

static bool touchpad_mt_value(const struct touchpad_slot *slot, uint32_t axis, int32_t *value)
{
    switch (axis) {
    case ABS_MT_TRACKING_ID: *value = slot->tracking; return true;
    case ABS_MT_POSITION_X: *value = slot->x; return true;
    case ABS_MT_POSITION_Y: *value = slot->y; return true;
    case ABS_MT_TOOL_TYPE: *value = slot->tool; return touchpad.confidence;
    default: return false;
    }
}

/** @copydoc input_evdev_device_absinfo */
int input_evdev_device_absinfo(uint32_t kind, uint32_t axis, struct input_absinfo *info)
{
    if (kind == STORAGE_DEV_KIND_MOUSE_ABSOLUTE) return input_evdev_absinfo(axis, info);
    if (kind != STORAGE_DEV_KIND_TOUCHPAD || !info || !input_evdev_present(kind))
        return -EINVAL;

    uint64_t flags;
    kernel_spin_lock_irqsave(&input_lock, &flags);
    *info = (struct input_absinfo){0};
    switch (axis) {
    case ABS_X: case ABS_MT_POSITION_X: *info = touchpad.x; break;
    case ABS_Y: case ABS_MT_POSITION_Y: *info = touchpad.y; break;
    case ABS_MT_SLOT: info->maximum = touchpad.slots - 1; break;
    case ABS_MT_TRACKING_ID: info->maximum = UINT16_MAX; break;
    case ABS_MT_TOOL_TYPE: info->maximum = MT_TOOL_PALM; break;
    }
    bool valid = true;
    if (axis == ABS_X) info->value = touchpad_x;
    else if (axis == ABS_Y) info->value = touchpad_y;
    else if (axis == ABS_MT_SLOT) info->value = touchpad_selected;
    else valid = touchpad_mt_value(&touchpad_slots[touchpad_selected], axis, &info->value);
    kernel_spin_unlock_irqrestore(&input_lock, flags);
    return valid ? 0 : -EINVAL;
}

/** @copydoc input_evdev_properties */
uint32_t input_evdev_properties(uint32_t kind)
{
    if (kind != STORAGE_DEV_KIND_TOUCHPAD || !input_evdev_present(kind)) return 0;
    return (1u << INPUT_PROP_POINTER) | (touchpad.buttonpad ? 1u << INPUT_PROP_BUTTONPAD : 0);
}

/** @copydoc input_evdev_mt_slots */
int input_evdev_mt_slots(uint32_t kind, uint32_t axis, int32_t *values, uint32_t count)
{
    if (kind != STORAGE_DEV_KIND_TOUCHPAD || !input_evdev_present(kind)) return -EINVAL;
    uint64_t flags;
    kernel_spin_lock_irqsave(&input_lock, &flags);
    int32_t ignored;
    bool valid = touchpad_mt_value(touchpad_slots, axis, &ignored);
    if (count > touchpad.slots) count = touchpad.slots;
    if (valid)
        for (uint32_t i = 0; i < count; ++i)
            touchpad_mt_value(&touchpad_slots[i], axis, &values[i]);
    kernel_spin_unlock_irqrestore(&input_lock, flags);
    return valid ? (int)count : -EINVAL;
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
