/* Kernel half of the evdev integration fixture; no userspace sources. */
#include <assert.h>
#include <stdio.h>
#include "../../drivers/tty/input/input.c"
#include "../../arch/x86_64/keyboard_led.h"
static unsigned console_key_calls;
static uint32_t active_vt = 1;
uint32_t pty_vt_active(void) { return active_vt; }
void pty_console_key_event(uint8_t keycode, uint8_t pressed)
{ (void)keycode; (void)pressed; ++console_key_calls; }

uint64_t time_uptime_us(void) { return 0; }
void kernel_spin_lock_irqsave(struct kernel_spinlock *lock, uint64_t *flags)
{
    (void)lock;
    *flags = 0;
}
void kernel_spin_unlock_irqrestore(struct kernel_spinlock *lock, uint64_t flags)
{
    (void)lock;
    (void)flags;
}
/* This fixture covers event routing, not poll waiter wakeups. */
void kernel_poll_readiness_notify(void) {}

static void test_evdev_damaged_records(void)
{
    struct input_event events[3];
    uint64_t cursor = 0;
    input_init();
    /* Reproduce the two damaged sequence numbers from the VMware core. */
    while (evdev_next_sequence < 5842) {
        evdev_publish(STORAGE_DEV_KIND_MOUSE, EV_SYN, SYN_REPORT, 0);
    }
    evdev_queue[5103 % INPUT_EVDEV_QUEUE_CAP].sequence = 0xffffffa1u;
    evdev_queue[5104 % INPUT_EVDEV_QUEUE_CAP].sequence = 0;
    assert(!input_evdev_available(STORAGE_DEV_KIND_KEYBOARD, cursor, 0));
    assert(input_evdev_read(STORAGE_DEV_KIND_KEYBOARD, &cursor,
                            events, sizeof(events), 0) == 0);
    assert(cursor == 5842);

    input_push_key(30, 1);
    assert(input_evdev_available(STORAGE_DEV_KIND_KEYBOARD, cursor, 0));
    assert(input_evdev_read(STORAGE_DEV_KIND_KEYBOARD, &cursor,
                            events, sizeof(events), 0) == sizeof(events));
    assert(events[0].type == EV_LED && events[0].code == LED_CAPSL && events[0].value == 0);
    assert(events[1].type == EV_KEY && events[1].code == 30 && events[1].value == 1);
    assert(events[2].type == EV_SYN && events[2].code == SYN_REPORT);
    assert(cursor == input_evdev_cursor_now());

    /* The scan must also terminate when every retained record is damaged. */
    for (unsigned i = 0; i < INPUT_EVDEV_QUEUE_CAP; ++i) {
        evdev_queue[i].sequence = 0;
    }
    cursor = 0;
    assert(input_evdev_read(STORAGE_DEV_KIND_MOUSE, &cursor,
                            events, sizeof(events), 0) == 0);
    assert(cursor == input_evdev_cursor_now());
}


static void test_vt_lock_flags(void)
{
    input_init();
    assert(!input_vt_set_lock_flags(1, 0x72));
    assert(input_num_lock_active() && !input_caps_lock_active());
    input_push_key(KEY_CAPSLOCK, 1);
    input_push_key(KEY_CAPSLOCK, 1);
    input_push_key(KEY_CAPSLOCK, 0);
    assert(input_vt_lock_flags(1) == 0x76 && input_caps_lock_active());
    active_vt = 2;
    assert(!input_caps_lock_active() && !input_num_lock_active());
    input_push_key(KEY_SCROLLLOCK, 1);
    input_push_key(KEY_SCROLLLOCK, 0);
    input_push_key(KEY_NUMLOCK, 1);
    input_push_key(KEY_NUMLOCK, 0);
    assert(input_vt_lock_flags(2) == (K_SCROLLLOCK | K_NUMLOCK));
    assert(input_vt_set_lock_flags(2, 0x08) == -EINVAL);
    assert(input_vt_set_lock_flags(2, 0x80) == -EINVAL);
    assert(input_vt_set_lock_flags(2, 0x100) == -EINVAL);
    assert(input_vt_set_lock_flags(0, 0) == -EINVAL);
    assert(input_vt_set_lock_flags(VT_COUNT + 1, 0) == -EINVAL);
    assert(input_vt_lock_flags(2) == 3);
    active_vt = 1;
    assert(input_vt_lock_flags(1) == 0x76);
}

static void test_keyboard_led_protocol(void)
{
    struct keyboard_led_command state = {.applied = 0xff};
    uint8_t byte;
    assert(!keyboard_led_next(&state, 0, 0, 1, &byte));
    assert(keyboard_led_next(&state, 0, 0, 0, &byte) && byte == 0xed);
    assert(!keyboard_led_reply(&state, 30));
    assert(!keyboard_led_next(&state, 4, 1, 0, &byte));
    assert(keyboard_led_reply(&state, 0xfa));
    assert(keyboard_led_next(&state, 4, 2, 0, &byte) && byte == 0);
    assert(keyboard_led_reply(&state, 0xfa));
    assert(state.applied == 0);
    assert(keyboard_led_next(&state, 4, 3, 0, &byte) && byte == 0xed);
    assert(keyboard_led_reply(&state, 0xfe));
    assert(keyboard_led_next(&state, 4, 4, 0, &byte) && byte == 0xed);
    assert(keyboard_led_reply(&state, 0xfa));
    assert(keyboard_led_next(&state, 4, 5, 0, &byte) && byte == 4);
    assert(keyboard_led_reply(&state, 0xfa));
    assert(!keyboard_led_next(&state, 4, 6, 0, &byte));
    assert(state.applied == 4);
    assert(keyboard_led_next(&state, 0, 7, 0, &byte));
    for (unsigned i = 1; i <= 3; ++i)
        assert(keyboard_led_next(&state, 0, 7 + i * 100000, 0, &byte));
    assert(!keyboard_led_next(&state, 0, 400007, 0, &byte));
    assert(!keyboard_led_next(&state, 0, 400008, 0, &byte));
    puts("PS/2 LEDs passed: ACK, RESEND, busy controller and bounded timeout recovery");
}


static bool has_capability(uint32_t kind, uint32_t type, uint16_t code)
{
    uint8_t bits[(KEY_CNT + 7U) / 8U];
    input_evdev_capabilities(kind, type, bits, sizeof(bits));
    return (bits[code / 8U] >> (code % 8U)) & 1U;
}

static bool has_button(uint32_t kind, uint16_t code)
{
    uint8_t bits[(KEY_CNT + 7U) / 8U];
    input_evdev_key_state(kind, bits, sizeof(bits));
    return (bits[code / 8U] >> (code % 8U)) & 1U;
}

static void expect_event(const struct input_event *event, uint16_t type,
                         uint16_t code, int32_t value)
{
    assert(event->type == type && event->code == code && event->value == value);
}

static void test_pointer_streams(void)
{
    const uint32_t relative = STORAGE_DEV_KIND_MOUSE, absolute = STORAGE_DEV_KIND_MOUSE_ABSOLUTE;
    struct input_event events[8];
    input_init();
    assert(has_capability(relative, 0, EV_REL) && !has_capability(relative, 0, EV_ABS));
    assert(has_capability(absolute, 0, EV_ABS) && !has_capability(absolute, 0, EV_REL));
    assert(has_capability(relative, EV_REL, REL_WHEEL) && !has_capability(absolute, EV_REL, REL_WHEEL));
    assert(!has_capability(relative, EV_ABS, ABS_X) && has_capability(absolute, EV_ABS, ABS_X));
    uint64_t relative_cursor = input_evdev_cursor_now(), absolute_cursor = relative_cursor;

    /* The boot console may be at an edge while Xorg has recentered. */
    input_push_mouse(0, 799, -7, 15, 0);
    assert(input_evdev_read(relative, &relative_cursor, events, sizeof(events), 0) ==
           3 * (int)sizeof(*events));
    expect_event(&events[0], EV_REL, REL_X, -7);
    expect_event(&events[1], EV_REL, REL_Y, 15);
    expect_event(&events[2], EV_SYN, SYN_REPORT, 0);
    assert(!input_evdev_available(absolute, absolute_cursor, 0));

    struct input_vmmouse_packet packet = {
        .motion = {.type = INPUT_EVENT_MOUSE, .x = 900, .y = 700, .dx = 900, .buttons = 1},
        .absolute_x = 50000, .absolute_y = 42000, .wheel = 1, .absolute = true,
    };
    input_push_vmmouse(&packet);
    assert(input_evdev_read(absolute, &absolute_cursor, events, sizeof(events), 0) ==
           4 * (int)sizeof(*events));
    expect_event(&events[0], EV_ABS, ABS_X, 50000);
    expect_event(&events[1], EV_ABS, ABS_Y, 42000);
    expect_event(&events[2], EV_KEY, BTN_LEFT, 1);
    expect_event(&events[3], EV_SYN, SYN_REPORT, 0);
    assert(input_evdev_read(relative, &relative_cursor, events, sizeof(events), 0) ==
           2 * (int)sizeof(*events));
    expect_event(&events[0], EV_REL, REL_WHEEL, 1);
    expect_event(&events[1], EV_SYN, SYN_REPORT, 0);
    assert(has_button(absolute, BTN_LEFT) && !has_button(relative, BTN_LEFT));
    struct input_absinfo axis;
    assert(input_evdev_absinfo(ABS_Y, &axis) == 0);
    assert(axis.minimum == 0 && axis.maximum == 65535 && axis.value == 42000);

    /* VMware changes mode while a button is held. Release it on the
     * original device and deliver the relative delta only once. */
    packet.absolute = false;
    packet.motion.dx = -12;
    packet.motion.buttons = 0;
    packet.wheel = 0;
    input_push_vmmouse(&packet);
    assert(input_evdev_read(relative, &relative_cursor, events, sizeof(events), 0) ==
           2 * (int)sizeof(*events));
    expect_event(&events[0], EV_REL, REL_X, -12);
    assert(input_evdev_read(absolute, &absolute_cursor, events, sizeof(events), 0) ==
           2 * (int)sizeof(*events));
    expect_event(&events[0], EV_KEY, BTN_LEFT, 0);
    assert(!has_button(absolute, BTN_LEFT) && !has_button(relative, BTN_LEFT));

    input_set_graphical_vt(1);
    assert(input_evdev_read(absolute, &absolute_cursor, events, sizeof(events), 0) ==
           4 * (int)sizeof(*events));
    for (unsigned i = 0; i < 4; ++i) assert(events[i].type != EV_ABS);
    packet.absolute = true;
    packet.motion.buttons = 1;
    input_push_vmmouse(&packet);
    input_push_mouse(0, 0, 0, 0, 1);
    input_release_vmmouse();
    assert(!has_button(absolute, BTN_LEFT) && has_button(relative, BTN_LEFT));
    puts("PASS evdev pointer streams: raw relative motion, VMware axes, wheel, buttons and VT restore");
}

void input_routing_fixture_checks(void)
{
    input_init();
    input_handle_scancode(30, 1);
    assert(console_key_calls == 0); /* Physical IRQ must not render a VT. */
    input_process_pending();
    assert(console_key_calls == 1);
    test_vt_lock_flags();
    test_keyboard_led_protocol();
    test_evdev_damaged_records();
    test_pointer_streams();
}
