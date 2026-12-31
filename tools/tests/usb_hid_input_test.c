/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../drivers/hid/hid-input.c"
#include "../../drivers/tty/vt/keyboard.c"

static struct vc_data console;
static struct tty_struct tty;
struct vc vc_cons[MAX_NR_CONSOLES] = {{.d = &console}};
int fg_console;
struct workqueue_struct *system_wq;

static struct input_value events[8];
static size_t event_count;
static char terminal_bytes[8];
static size_t terminal_length;
static struct work_struct *scheduled;

void input_event(struct input_dev *dev, unsigned int type, unsigned int code, int value)
{
    assert(event_count < ARRAY_SIZE(events));
    events[event_count++] = (struct input_value){type, code, value};
    if (type == EV_KEY) {
        if (value) set_bit(code, dev->key);
        else clear_bit(code, dev->key);
        if (code < BTN_MISC) kbd_event(NULL, type, code, value);
    }
}

bool queue_work_on(int cpu, struct workqueue_struct *queue, struct work_struct *work)
{
    assert(cpu == WORK_CPU_UNBOUND && queue == system_wq && work == &keyboard_work);
    scheduled = work;
    return true;
}

int input_handler_for_each_handle(struct input_handler *handler, void *data,
                                  int (*callback)(struct input_handle *, void *))
{
    assert(handler == &kbd_handler && !data && callback == kbd_update_leds);
    return 0;
}

size_t tty_buffer_request_room(struct tty_port *port, size_t size)
{ assert(port == &console.port && size <= sizeof(terminal_bytes) - terminal_length); return size; }

size_t __tty_insert_flip_string_flags(struct tty_port *port, const u8 *chars, const u8 *flags,
                                      bool mutable_flags, size_t size)
{
    assert(port == &console.port && *flags == TTY_NORMAL && !mutable_flags);
    memcpy(terminal_bytes + terminal_length, chars, size);
    terminal_length += size;
    return size;
}
void tty_flip_buffer_push(struct tty_port *port) { assert(port == &console.port); }

unsigned int vga_console_key(uint32_t vt, uint16_t key, unsigned int modifiers, char *bytes)
{
    assert(vt == 1 && modifiers == 1);
    if (key != KEY_UP)
        return 0;
    memcpy(bytes, "\033[A", 3);
    return 3;
}

void ctrl_alt_del(void) { abort(); }
int vc_allocate(unsigned int number) { (void)number; abort(); }
int set_console(int number) { (void)number; abort(); }

int input_register_handler(struct input_handler *handler)
{ assert(handler == &kbd_handler); return 0; }
void input_inject_event(struct input_handle *handle, unsigned int type, unsigned int code, int value)
{ (void)handle; (void)type; (void)code; (void)value; abort(); }
int input_register_handle(struct input_handle *handle) { (void)handle; abort(); }
void input_unregister_handle(struct input_handle *handle) { (void)handle; abort(); }
int input_open_device(struct input_handle *handle) { (void)handle; abort(); }
void input_close_device(struct input_handle *handle) { (void)handle; abort(); }
void *kernel_malloc(size_t size) { (void)size; abort(); }
void kernel_free(void *ptr) { (void)ptr; abort(); }

static void deliver_keys(void)
{
    assert(scheduled == &keyboard_work);
    assert(!terminal_length);
    scheduled = NULL;
    kbd_work(&keyboard_work);
}

static struct hid_usage map(struct hid_input *input, struct hid_field *field, unsigned int usage)
{
    unsigned long *bits = NULL;
    int max = 0;
    struct hid_usage result = {.hid = usage};
    hidinput_map(input, field, &result, &bits, &max);
    assert(bits && result.code <= max);
    return result;
}

static void check_event(size_t index, unsigned int type, unsigned int code, int value)
{
    assert(index < event_count && events[index].type == type);
    assert(events[index].code == code && events[index].value == value);
}

static void check_keypad(struct hid_input *input, struct hid_field *field)
{
    const unsigned short codes[] = {
        KEY_NUMLOCK, KEY_KPSLASH, KEY_KPASTERISK, KEY_KPMINUS, KEY_KPPLUS,
        KEY_KPENTER, KEY_KP1, KEY_KP2, KEY_KP3, KEY_KP4, KEY_KP5, KEY_KP6,
        KEY_KP7, KEY_KP8, KEY_KP9, KEY_KP0, KEY_KPDOT,
    };
    const u8 scan_codes[] = {
        0x45, 0x35, 0x37, 0x4a, 0x4e, 0x1c, 0x4f, 0x50, 0x51,
        0x4b, 0x4c, 0x4d, 0x47, 0x48, 0x49, 0x52, 0x53,
    };
    kbd_table[0].kbdmode = VC_RAW;
    for (unsigned int i = 0; i < ARRAY_SIZE(codes); ++i) {
        struct hid_usage key = map(input, field, HID_UP_KEYBOARD | (0x53 + i));
        assert(key.type == EV_KEY && key.code == codes[i]);
        event_count = terminal_length = 0;
        hidinput_hid_event(NULL, field, &key, 1);
        hidinput_hid_event(NULL, field, &key, 0);
        assert(event_count == 4);
        check_event(0, EV_MSC, MSC_SCAN, key.hid);
        check_event(1, EV_KEY, key.code, 1);
        check_event(3, EV_KEY, key.code, 0);
        deliver_keys();
        if (key.code == KEY_KPSLASH || key.code == KEY_KPENTER) {
            assert(terminal_length == 4 &&
                   (u8)terminal_bytes[0] == 0xe0 && (u8)terminal_bytes[2] == 0xe0);
        } else {
            assert(terminal_length == 2);
        }
        assert((u8)terminal_bytes[terminal_length / 2 - 1] == scan_codes[i]);
        assert((u8)terminal_bytes[terminal_length - 1] == (scan_codes[i] | 0x80));
    }

    struct hid_usage key = map(input, field, HID_UP_KEYBOARD | 0x60);
    kbd_table[0].kbdmode = VC_XLATE;
    for (unsigned int numlock = 0; numlock < 2; ++numlock) {
        kbd_table[0].ledflagstate = numlock ? BIT(VC_NUMLOCK) : 0;
        terminal_length = event_count = 0;
        hidinput_hid_event(NULL, field, &key, 1);
        hidinput_hid_event(NULL, field, &key, 0);
        deliver_keys();
        if (numlock) assert(terminal_length == 1 && terminal_bytes[0] == '8');
        else assert(terminal_length == 3 && !memcmp(terminal_bytes, "\033[A", 3));
    }
}

static void check_mouse(struct hid_input *input, struct hid_field *field)
{
    struct hid_field button_field = *field;
    button_field.flags = HID_MAIN_ITEM_VARIABLE;
    field->flags = HID_MAIN_ITEM_RELATIVE;
    struct hid_usage x = map(input, field, HID_GD_X);
    struct hid_usage y = map(input, field, HID_GD_Y);
    struct hid_usage button = map(input, &button_field, HID_UP_BUTTON | 1);
    struct hid_usage wheel = map(input, field, HID_GD_WHEEL);
    event_count = 0;
    hidinput_hid_event(NULL, field, &x, -17);
    hidinput_hid_event(NULL, field, &y, 23);
    hidinput_hid_event(NULL, &button_field, &button, 1);
    hidinput_hid_event(NULL, field, &wheel, -1);
    hidinput_hid_event(NULL, &button_field, &button, 0);
    check_event(0, EV_REL, REL_X, -17);
    check_event(1, EV_REL, REL_Y, 23);
    check_event(3, EV_KEY, BTN_LEFT, 1);
    check_event(4, EV_REL, REL_WHEEL, -1);
    check_event(5, EV_REL, REL_WHEEL_HI_RES, -120);
    check_event(7, EV_KEY, BTN_LEFT, 0);
    assert(event_count == 8);
}

void input_set_abs_params(struct input_dev *dev, unsigned int axis, int min, int max, int fuzz, int flat)
{ (void)dev; (void)axis; (void)min; (void)max; (void)fuzz; (void)flat; abort(); }

int main(void)
{
    assert(!kbd_init());
    console.port.tty = &tty;
    struct input_dev dev = {0};
    struct hid_input input = {.input = &dev, .registered = true};
    struct hid_field field = {.report_type = HID_INPUT_REPORT, .hidinput = &input};
    check_keypad(&input, &field);
    check_mouse(&input, &field);
    puts("HID keypad mapping, deferred raw/cooked console input and mouse events passed");
}
