/*
 * ReliefOS input queue interface: declares normalized input event operations.
 * Used by interrupt handlers, drivers, and the input manager.
 */
#ifndef RELIEFNT_INPUT_H
#define RELIEFNT_INPUT_H

#include <reliefnt/types.h>
#include <linux/input.h>

#define INPUT_EVENT_MOUSE 1
#define INPUT_EVENT_KEYBOARD 2
#define INPUT_EVENT_MOUSE_WHEEL 3

/* Distinct normalized identities for USB keypad keys. Legacy 71..83 remain
 * navigation keys, including the existing PS/2 normalization contract. */
enum input_keypad_code {
    INPUT_KEY_NUMLOCK = 128, INPUT_KEY_KPSLASH, INPUT_KEY_KPASTERISK,
    INPUT_KEY_KPMINUS, INPUT_KEY_KPPLUS, INPUT_KEY_KPENTER,
    INPUT_KEY_KP1, INPUT_KEY_KP2, INPUT_KEY_KP3, INPUT_KEY_KP4,
    INPUT_KEY_KP5, INPUT_KEY_KP6, INPUT_KEY_KP7, INPUT_KEY_KP8,
    INPUT_KEY_KP9, INPUT_KEY_KP0, INPUT_KEY_KPDOT
};

/** @brief Translate a normalized keypad identity to its Linux key code.
 * @param keycode Normalized physical key identity.
 * @return Linux keypad key code, or zero when keycode is not a keypad identity.
 */
static inline uint8_t input_keypad_linux_code(uint8_t keycode)
{
    static const uint8_t codes[] = {69,98,55,74,78,96,79,80,81,75,76,77,71,72,73,82,83};
    return keycode>=INPUT_KEY_NUMLOCK && keycode<=INPUT_KEY_KPDOT ?
        codes[keycode-INPUT_KEY_NUMLOCK] : 0;
}

struct input_raw_event {
    uint32_t type;
    int32_t x;
    int32_t y;
    int32_t dx;
    int32_t dy;
    uint8_t buttons;
    uint8_t keycode;
    uint8_t pressed;
    uint8_t modifiers;
};

#define INPUT_VMMOUSE_AXIS_MAX 0xffffu

struct input_vmmouse_packet {
    struct input_raw_event motion;
    uint16_t absolute_x;
    uint16_t absolute_y;
    int32_t wheel;
    bool absolute;
};

/**
 * @brief Initialize the input event queue.
 */
void input_init(void);
/**
 * @brief Report relative mouse motion and buttons. The position is for the legacy queue.
 */
void input_push_mouse(int32_t x, int32_t y, int32_t dx, int32_t dy, uint8_t buttons);
/**
 * @brief Enqueue a mouse wheel event: position (x,y), scroll amount wheel, button mask.
 */
void input_push_mouse_wheel(int32_t x, int32_t y, int32_t wheel, uint8_t buttons);
/** @brief Route a VMware packet to the endpoint matching its motion type.
 * @param packet Normalized console motion and the unchanged VMware axis coordinates.
 */
void input_push_vmmouse(const struct input_vmmouse_packet *packet);
/** @brief Release VMware buttons and retire the cached absolute position on disconnect. */
void input_release_vmmouse(void);
/**
 * @brief Enqueue a keyboard event: keycode is the key, pressed is 1 for down / 0 for up.
 */
void input_push_key(uint8_t keycode, uint8_t pressed);
/**
 * @brief Deliver one physical-key event from a keyboard driver to the kernel.
 * @param keycode Normalized Set-1 or distinct keypad identity.
 * @param pressed Non-zero for a make code, zero for a break code.
 *
 * Shared entry point for PS/2 and USB HID so the hardware paths cannot
 * diverge. Queues runtime input for the execution-serialized consumer; early
 * boot input is published directly. Callable from interrupt context; takes
 * input_lock internally, so callers must not hold it.
 */
void input_handle_scancode(uint8_t keycode, uint8_t pressed);
/** @brief Drain queued keyboard input outside the physical keyboard ISR.
 * The caller must hold the kernel execution transaction, without input_lock.
 */
void input_process_pending(void);
/** @brief Read a console's Linux keyboard flags, including the default high nibble.
 * @param number Fixed virtual console number, or zero during early boot.
 * @return Packed flags, or zero for an invalid VT.
 */
uint8_t input_vt_lock_flags(uint32_t number);
/** @brief Set the current and default keyboard flags on a virtual console.
 * @param number Fixed virtual console number.
 * @param flags Linux KDSKBLED value, checked before narrowing.
 * @return Zero on success, negative EINVAL for invalid numbers or flags.
 */
int input_vt_set_lock_flags(uint32_t number, uint64_t flags);
uint8_t input_caps_lock_active(void);
/** @brief Read the keyboard NumLock state for cooked terminal input.
 * @return Nonzero while NumLock is active, otherwise zero.
 */
uint8_t input_num_lock_active(void);
/**
 * @brief Dequeue the oldest event into event; returns non-zero when one was available.
 */
int input_pop(struct input_raw_event *event);

/* Linux evdev readers receive their own cursor into a bounded fan-out ring.
 * Raw delivery to boot/debug consoles remains independent, so opening an
 * event device cannot consume their input queue. */
uint64_t input_evdev_cursor_now(void);
int input_evdev_write(uint32_t device_kind, const void *buffer, uint32_t length);
int input_evdev_read(uint32_t device_kind, uint64_t *cursor,
                     void *buffer, uint32_t length, uint64_t grab_token);
int input_evdev_available(uint32_t device_kind, uint64_t cursor,
                          uint64_t grab_token);
/** @brief Set graphical origin and publish pointer/modifier state when resuming a VT.
 * @param number Active graphical VT, or zero for text/boot input.
 */
void input_set_graphical_vt(uint32_t number);
/** @brief Read events filtered by their graphical VT at production time.
 * @param device_kind Keyboard or mouse device kind.
 * @param cursor In/out reader sequence position.
 * @param buffer Writable array of Linux input_event records.
 * @param length Buffer size in bytes, a multiple of input_event size.
 * @param grab_token Open description's EVIOCGRAB token.
 * @param number Graphical VT filter, or zero for all events.
 * @return Bytes read or negative errno.
 */
int input_evdev_read_vt(uint32_t device_kind, uint64_t *cursor,
                        void *buffer, uint32_t length, uint64_t grab_token, uint32_t number);
/** @brief Test whether the same filtered read would produce a record.
 * @param device_kind Keyboard or mouse device kind.
 * @param cursor Reader sequence position.
 * @param grab_token Open description's EVIOCGRAB token.
 * @param number Graphical VT filter, or zero for all events.
 * @return Nonzero if a matching record is available.
 */
int input_evdev_available_vt(uint32_t device_kind, uint64_t cursor,
                             uint64_t grab_token, uint32_t number);
/**
 * @brief Identify the newest retained event visible to an evdev reader.
 * @param device_kind Keyboard or mouse device kind.
 * @param grab_token Open description's EVIOCGRAB token.
 * @param number Graphical VT filter, or zero for all VTs.
 * @return Sequence of the newest matching event, or zero if none is retained.
 * Takes input_lock without allocation or callbacks; caller must not hold it.
 * Hidden device, VT and grab traffic does not advance this reader's value.
 */
uint64_t input_evdev_event_generation_vt(uint32_t device_kind,
                                        uint64_t grab_token, uint32_t number);
/**
 * @brief Acquire or release EVIOCGRAB ownership for an event node.
 * @param device_kind Keyboard or mouse device kind.
 * @param current_token Stable open file description token, zero before its first grab.
 * @param enable Non-zero requests the exclusive grab, zero drops it.
 * @param pid Process requesting the change, used to name the new owner.
 * @return Stable OFD token on acquire/release; negative EBUSY for any repeated
 *         grab (including this OFD), or EINVAL for invalid device/nonowner release.
 */
int64_t input_evdev_grab(uint32_t device_kind, uint64_t current_token,
                         int enable, uint32_t pid);
/**
 * @brief Release the grab owned by a closing open file description.
 * @param device_kind Keyboard or mouse device kind.
 * @param grab_token Token of the closing open file description.
 *
 * fork() and dup() share the token, so only the last close releases the grab;
 * the identity of that closing process is irrelevant.
 */
void input_evdev_release(uint32_t device_kind, uint64_t grab_token);
/**
 * @brief Copy the endpoint's current key state bitmap for EVIOCGKEY.
 * @return Bytes of the bitmap copied.
 */
uint32_t input_evdev_key_state(uint32_t device_kind, void *buffer, uint32_t length);
/** @brief Stable identity of an evdev endpoint shared by ioctl and sysfs. */
struct input_evdev_identity {
    struct input_id id;
    const char *name;
    const char *phys;
};

#define INPUT_TOUCHPAD_SLOTS 16u

struct input_touchpad_info {
    struct input_id id;
    char name[48];
    char phys[48];
    struct input_absinfo x, y;
    uint8_t slots;
    uint8_t buttons; /* Bits 0..2 correspond to BTN_LEFT..BTN_MIDDLE. */
    bool buttonpad;
    bool confidence;
};

struct input_touchpad_contact {
    uint32_t id;
    int32_t x, y;
    bool palm;
};

/** @brief Publish the boot-time touchpad identity and its immutable capabilities. */
int input_touchpad_register(const struct input_touchpad_info *info);
/** @brief Notify udev of an evdev endpoint whose sysfs and devfs entries are live. */
void sysfs_input_add_event(uint32_t device_kind);
/** @brief Publish a complete contact snapshot and button state as one evdev frame. */
void input_touchpad_report(const struct input_touchpad_contact *contacts, uint32_t count,
                           uint8_t buttons);

/**
 * @brief Look up the immutable identity of a normalized input endpoint.
 * @param device_kind Device kind used by devfs.
 * @return Borrowed permanent identity, or NULL for other kinds. No locking.
 */
const struct input_evdev_identity *input_evdev_identity(uint32_t device_kind);
/**
 * @brief Copy the supported event/capability bitmap for EVIOCGBIT.
 */
void input_evdev_capabilities(uint32_t device_kind, uint32_t event_type,
                              void *buffer, uint32_t length);
/** @brief Return the current VMware coordinate and fixed protocol axis bounds. */
int input_evdev_absinfo(uint32_t axis, struct input_absinfo *info);
/** @brief Obtain an advertised absolute axis and its current value. */
int input_evdev_device_absinfo(uint32_t kind, uint32_t axis, struct input_absinfo *info);
/** @brief Obtain the touchpad's Linux INPUT_PROP_* bitmap. */
uint32_t input_evdev_properties(uint32_t kind);
/** @brief Snapshot an advertised MT axis for all requested slots. */
int input_evdev_mt_slots(uint32_t kind, uint32_t axis, int32_t *values, uint32_t count);
/**
 * @brief Return non-zero when the event device is currently present.
 */
int input_evdev_present(uint32_t device_kind);

#endif
