/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/reboot.h>
#include <linux/vt_kern.h>
#include <linux/kbd_kern.h>
#include <linux/uaccess.h>
#include <reliefnt/console.h>
#include "../tty.h"
#include <linux/compiler.h>
#include <linux/array_size.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/input.h>
#include <linux/workqueue.h>

static struct input_handler kbd_handler;
static DEFINE_SPINLOCK(kbd_lock);
static struct input_value kbd_queue[512];
static unsigned int kbd_head, kbd_tail, enter_sequence;
struct kbd_struct kbd_table[MAX_NR_CONSOLES];
static unsigned int console_modifier_keys;
static bool console_shift_down, console_ctrl_down, console_alt_down;
static unsigned char ledioctl;
static void kbd_keycode(unsigned short keycode, unsigned char pressed);

static unsigned char led_state(void)
{
    struct kbd_struct *kbd = &kbd_table[fg_console];
    return kbd->ledmode == LED_SHOW_IOCTL ? ledioctl : kbd->ledflagstate;
}

unsigned int vt_enter_sequence(void)
{
    return READ_ONCE(enter_sequence);
}

static int kbd_update_leds(struct input_handle *handle, void *data)
{
    (void)data;
    unsigned char leds = led_state();
    if (test_bit(EV_LED, handle->dev->evbit)) {
        input_inject_event(handle, EV_LED, LED_CAPSL, !!(leds & BIT(VC_CAPSLOCK)));
        input_inject_event(handle, EV_LED, LED_NUML, !!(leds & BIT(VC_NUMLOCK)));
        input_inject_event(handle, EV_LED, LED_SCROLLL, !!(leds & BIT(VC_SCROLLOCK)));
        input_inject_event(handle, EV_SYN, SYN_REPORT, 0);
    }
    return 0;
}

/* TTY delivery can wake tasks and switch VTs. Run it outside the device's
 * event lock, in order, without requiring another syscall from a reader. */
static void kbd_work(struct work_struct *work)
{
    (void)work;
    for (;;) {
        unsigned long flags;
        spin_lock_irqsave(&kbd_lock, flags);
        if (kbd_head == kbd_tail) {
            spin_unlock_irqrestore(&kbd_lock, flags);
            break;
        }
        struct input_value key = kbd_queue[kbd_tail];
        kbd_tail = (kbd_tail + 1) % ARRAY_SIZE(kbd_queue);
        spin_unlock_irqrestore(&kbd_lock, flags);
        struct kbd_struct *kbd = &kbd_table[fg_console];
        if (key.value == 1 && (kbd->kbdmode == VC_UNICODE || kbd->kbdmode == VC_XLATE)) {
            unsigned int mask = key.code == KEY_CAPSLOCK ? BIT(VC_CAPSLOCK) :
                                key.code == KEY_NUMLOCK ? BIT(VC_NUMLOCK) :
                                key.code == KEY_SCROLLLOCK ? BIT(VC_SCROLLOCK) : 0;
            if (mask) {
                kbd->ledflagstate ^= mask;
                input_handler_for_each_handle(&kbd_handler, NULL, kbd_update_leds);
            }
        }
        kbd_keycode(key.code, !!key.value);
    }
}
static DECLARE_WORK(keyboard_work, kbd_work);

static void kbd_event(struct input_handle *handle, unsigned int type, unsigned int code, int value)
{
    (void)handle;
    if (type != EV_KEY || code >= KEY_CNT) return;
    spin_lock(&kbd_lock);
    if (value && (code == KEY_ENTER || code == KEY_KPENTER)) ++enter_sequence;
    unsigned int next = (kbd_head + 1) % ARRAY_SIZE(kbd_queue);
    bool queue = next != kbd_tail;
    if (queue) {
        kbd_queue[kbd_head] = (struct input_value){type, code, value};
        kbd_head = next;
    }
    spin_unlock(&kbd_lock);
    if (queue) schedule_work(&keyboard_work);
}

static bool kbd_match(struct input_handler *handler, struct input_dev *dev)
{
    (void)handler;
    return test_bit(EV_SND, dev->evbit) || !bitmap_empty(dev->keybit, BTN_MISC) ||
           find_next_bit(dev->keybit, KEY_BRL_DOT10 + 1, KEY_BRL_DOT1) <= KEY_BRL_DOT10;
}

static int kbd_connect(struct input_handler *handler, struct input_dev *dev,
                       const struct input_device_id *id)
{
    (void)id;
    struct input_handle *handle = kzalloc(sizeof(*handle), GFP_KERNEL);
    if (!handle) return -ENOMEM;
    handle->dev = dev;
    handle->handler = handler;
    handle->name = "kbd";
    int err = input_register_handle(handle);
    if (!err) {
        err = input_open_device(handle);
        if (!err) return 0;
        input_unregister_handle(handle);
    }
    kfree(handle);
    return err;
}

static void kbd_disconnect(struct input_handle *handle)
{
    input_close_device(handle);
    input_unregister_handle(handle);
    kfree(handle);
}

static void kbd_start(struct input_handle *handle)
{
    kbd_update_leds(handle, NULL);
}

static const struct input_device_id kbd_ids[] = {
    { .flags = INPUT_DEVICE_ID_MATCH_EVBIT, .evbit = {BIT_MASK(EV_KEY)} },
    { .flags = INPUT_DEVICE_ID_MATCH_EVBIT, .evbit = {BIT_MASK(EV_SND)} },
    {}
};

static struct input_handler kbd_handler = {
    .name = "kbd",
    .event = kbd_event,
    .match = kbd_match,
    .connect = kbd_connect,
    .disconnect = kbd_disconnect,
    .start = kbd_start,
    .id_table = kbd_ids,
};

static int __init kbd_init(void)
{
    return input_register_handler(&kbd_handler);
}
device_initcall(kbd_init);

#define CONSOLE_KEY_LSHIFT (1U << 0)
#define CONSOLE_KEY_RSHIFT (1U << 1)
#define CONSOLE_KEY_LCTRL  (1U << 2)
#define CONSOLE_KEY_RCTRL  (1U << 3)
#define CONSOLE_KEY_LALT   (1U << 4)
#define CONSOLE_KEY_RALT   (1U << 5)

static int console_key_to_bytes(uint16_t keycode, char *buffer, uint32_t *length);

/**
 * @brief Record a modifier make/break code and refresh the derived key levels.
 * @param held Bit identifying this physical modifier key.
 * @param pressed Non-zero for a make code, zero for a break code.
 *
 * The deferred keyboard path holds the kernel execution transaction, so
 * the held-key set needs no additional lock. Tracking left and right sides separately
 * keeps, for example, a released left Ctrl from clearing a still-held right
 * Ctrl, which would otherwise turn the next plain letter into a control byte.
 */
static void console_update_modifier(uint32_t held, uint8_t pressed);

/* Physical keys cannot retry a partial queue write. Drop a whole encoded key
 * when raw input is full, rather than delivering half an escape sequence. */
static void console_queue_key(struct vc_data *vc, const char *bytes, uint32_t length)
{
    struct tty_port *port = &vc->port;
    if (!port->tty) return;
    if (tty_buffer_request_room(port, length) < length) return;
    tty_insert_flip_string(port, (const u8 *)bytes, length);
    tty_flip_buffer_push(port);
}

static int console_key_to_bytes(uint16_t keycode, char *buffer, uint32_t *length)
{
    char ch = 0;
    if (!buffer || !length) {
        return 0;
    }
    *length = 0;
    switch (keycode) {
    case KEY_KPSLASH: ch = '/'; break;
    case KEY_KPASTERISK: ch = '*'; break;
    case KEY_KPMINUS: ch = '-'; break;
    case KEY_KPPLUS: ch = '+'; break;
    case KEY_ESC: ch = '\033'; break;
    case KEY_KPENTER:
    case KEY_ENTER: ch = '\r'; break;
    case 14: ch = '\177'; break;
    case 15: ch = '\t'; break;
    case 57: ch = ' '; break;
    case 2: ch = '1'; break; case 3: ch = '2'; break; case 4: ch = '3'; break;
    case 5: ch = '4'; break; case 6: ch = '5'; break; case 7: ch = '6'; break;
    case 8: ch = '7'; break; case 9: ch = '8'; break; case 10: ch = '9'; break;
    case 11: ch = '0'; break; case 12: ch = '-'; break; case 13: ch = '='; break;
    case 16: ch = 'q'; break; case 17: ch = 'w'; break; case 18: ch = 'e'; break;
    case 19: ch = 'r'; break; case 20: ch = 't'; break; case 21: ch = 'y'; break;
    case 22: ch = 'u'; break; case 23: ch = 'i'; break; case 24: ch = 'o'; break;
    case 25: ch = 'p'; break; case 26: ch = '['; break; case 27: ch = ']'; break;
    case 30: ch = 'a'; break; case 31: ch = 's'; break; case 32: ch = 'd'; break;
    case 33: ch = 'f'; break; case 34: ch = 'g'; break; case 35: ch = 'h'; break;
    case 36: ch = 'j'; break; case 37: ch = 'k'; break; case 38: ch = 'l'; break;
    case 39: ch = ';'; break; case 40: ch = '\''; break; case 41: ch = '`'; break;
    case 43: ch = '\\'; break; case 44: ch = 'z'; break; case 45: ch = 'x'; break;
    case 46: ch = 'c'; break; case 47: ch = 'v'; break; case 48: ch = 'b'; break;
    case 49: ch = 'n'; break; case 50: ch = 'm'; break; case 51: ch = ','; break;
    case 52: ch = '.'; break; case 53: ch = '/'; break;
    default: return 0;
    }
    if (ch >= 'a' && ch <= 'z') {
        if ((console_shift_down ? 1 : 0) != !!(kbd_table[fg_console].ledflagstate & BIT(VC_CAPSLOCK))) {
            ch = (char)(ch - 'a' + 'A');
        }
    } else if (console_shift_down) {
        switch (ch) {
        case '1': ch = '!'; break; case '2': ch = '@'; break; case '3': ch = '#'; break;
        case '4': ch = '$'; break; case '5': ch = '%'; break; case '6': ch = '^'; break;
        case '7': ch = '&'; break; case '8': ch = '*'; break; case '9': ch = '('; break;
        case '0': ch = ')'; break; case '-': ch = '_'; break; case '=': ch = '+'; break;
        case '[': ch = '{'; break; case ']': ch = '}'; break; case ';': ch = ':'; break;
        case '\'': ch = '"'; break; case '`': ch = '~'; break; case '\\': ch = '|'; break;
        case ',': ch = '<'; break; case '.': ch = '>'; break; case '/': ch = '?'; break;
        default: break;
        }
    }
    if (console_ctrl_down) {
        if ((ch >= '@' && ch <= '_') || (ch >= 'a' && ch <= 'z')) ch &= 0x1f;
        else switch (ch) {
        case ' ': case '2': ch = 0; break;
        case '3': ch = 27; break;
        case '4': ch = 28; break;
        case '5': ch = 29; break;
        case '6': ch = 30; break;
        case '7': case '-': case '/': ch = 31; break;
        case '8': case '?': ch = 127; break;
        default: break;
        }
    }
    buffer[0] = ch;
    *length = 1;
    return 1;
}

/**
 * @brief Record a modifier make/break code and refresh the derived key levels.
 * @param held Bit identifying this physical modifier key.
 * @param pressed Non-zero for a make code, zero for a break code.
 *
 * The deferred keyboard path holds the kernel execution transaction, so
 * the held-key set needs no additional lock. Tracking left and right sides separately
 * keeps, for example, a released left Ctrl from clearing a still-held right
 * Ctrl, which would otherwise turn the next plain letter into a control byte.
 */
static void console_update_modifier(uint32_t held, uint8_t pressed)
{
    if (pressed) {
        console_modifier_keys |= held;
    } else {
        console_modifier_keys &= ~held;
    }
    console_shift_down = (uint8_t)((console_modifier_keys &
                                    (CONSOLE_KEY_LSHIFT | CONSOLE_KEY_RSHIFT)) != 0);
    console_ctrl_down = (uint8_t)((console_modifier_keys &
                                   (CONSOLE_KEY_LCTRL | CONSOLE_KEY_RCTRL)) != 0);
    console_alt_down = (uint8_t)((console_modifier_keys &
                                  (CONSOLE_KEY_LALT | CONSOLE_KEY_RALT)) != 0);
}

/**
 * @brief Offer one physical keyboard event to the console terminal.
 * @param keycode Linux input key code.
 * @param pressed Non-zero for a make code, zero for a break code.
 * @return Nothing.
 *
 * Keyboard translation is independent of KD display mode. Both XLATE and
 * UNICODE modes support console switching. OFF and raw modes suppress cooked
 * shortcuts; raw streams include modifiers and supported E0
 * extensions. The input core suppresses this handler during an exclusive grab.
 * It runs after VT initialization under the kernel execution transaction,
 * never from a keyboard ISR.
 */
static void kbd_keycode(unsigned short keycode, unsigned char pressed)
{
    struct vc_data *vc = vc_cons[fg_console].d;
    char bytes[8];
    uint32_t length;
    int keyboard_mode;
    int modifier = 1;
    if (!vc) return;
    switch (keycode) {
    case KEY_LEFTSHIFT: console_update_modifier(CONSOLE_KEY_LSHIFT, pressed); break;
    case KEY_RIGHTSHIFT: console_update_modifier(CONSOLE_KEY_RSHIFT, pressed); break;
    case KEY_LEFTCTRL: console_update_modifier(CONSOLE_KEY_LCTRL, pressed); break;
    case KEY_RIGHTCTRL: console_update_modifier(CONSOLE_KEY_RCTRL, pressed); break;
    case KEY_LEFTALT: console_update_modifier(CONSOLE_KEY_LALT, pressed); break;
    case KEY_RIGHTALT: console_update_modifier(CONSOLE_KEY_RALT, pressed); break;
    case KEY_CAPSLOCK: break;
    default: modifier = 0; break;
    }
    keyboard_mode = vt_do_kdgkbmode(vc->vc_num);
    if (pressed && console_alt_down && (keyboard_mode == K_XLATE || keyboard_mode == K_UNICODE)) {
        if (console_ctrl_down && (keycode == KEY_DELETE || keycode == KEY_KPDOT)) {
            ctrl_alt_del();
            return;
        }
        int index = keycode >= KEY_F1 && keycode <= KEY_F10 ? keycode - KEY_F1 :
                    keycode == KEY_F11 ? 10 : keycode == KEY_F12 ? 11 : -1;
        if (index >= 0) {
            if (!vc_allocate(index)) (void)set_console(index);
            return;
        }
    }
    if (keyboard_mode == K_OFF) return;
    if (keyboard_mode == K_RAW || keyboard_mode == K_MEDIUMRAW) {
        uint16_t code = keycode;
        bool extended = false;
        if (keyboard_mode == K_RAW) {
            /* AT-compatible raw mode is the only boundary that needs Set 1. */
            static const uint8_t e0[KEY_CNT] = {
                [KEY_LEFTMETA] = 0x5b, [KEY_RIGHTMETA] = 0x5c, [KEY_COMPOSE] = 0x5d,
                [KEY_RIGHTALT] = 0x38, [KEY_RIGHTCTRL] = 0x1d, [KEY_KPENTER] = 0x1c,
                [KEY_KPSLASH] = 0x35, [KEY_HOME] = 0x47, [KEY_UP] = 0x48,
                [KEY_PAGEUP] = 0x49, [KEY_LEFT] = 0x4b, [KEY_RIGHT] = 0x4d,
                [KEY_END] = 0x4f, [KEY_DOWN] = 0x50, [KEY_PAGEDOWN] = 0x51,
                [KEY_INSERT] = 0x52, [KEY_DELETE] = 0x53, [KEY_SYSRQ] = 0x37,
                [KEY_MUTE] = 0x20, [KEY_VOLUMEDOWN] = 0x2e, [KEY_VOLUMEUP] = 0x30,
            };
            if (keycode < KEY_CNT && e0[keycode]) {
                code = e0[keycode];
                extended = true;
            } else if (keycode == KEY_PAUSE) {
                bytes[0] = (char)0xe1;
                bytes[1] = (char)(pressed ? 0x1d : 0x9d);
                bytes[2] = (char)(pressed ? 0x45 : 0xc5);
                console_queue_key(vc, bytes, 3);
                return;
            } else if (keycode > KEY_F12) {
                return;
            }
        }
        length = 0;
        if (extended) bytes[length++] = (char)0xe0;
        if (keyboard_mode == K_MEDIUMRAW && code >= 128) {
            bytes[length++] = (char)(pressed ? 0 : 0x80);
            bytes[length++] = (char)((code >> 7) | 0x80);
            bytes[length++] = (char)(code | 0x80);
        } else bytes[length++] = (char)(code | (pressed ? 0 : 0x80));
        console_queue_key(vc, bytes, length);
        return;
    }
    if (modifier) return;
    if (!pressed) return;
    uint16_t navigation = keycode;
    if (keycode >= KEY_KP7 && keycode <= KEY_KPDOT &&
        keycode != KEY_KPMINUS && keycode != KEY_KPPLUS) {
        static const char keypad_chars[] = "789-456+1230.";
        static const uint16_t keypad_navigation[] = {
            KEY_HOME, KEY_UP, KEY_PAGEUP, 0, KEY_LEFT, 0, KEY_RIGHT, 0,
            KEY_END, KEY_DOWN, KEY_PAGEDOWN, KEY_INSERT, KEY_DELETE,
        };
        if (!!(kbd_table[fg_console].ledflagstate & BIT(VC_NUMLOCK)) != !!console_shift_down) {
            bytes[0] = keypad_chars[keycode - KEY_KP7];
            console_queue_key(vc, bytes, 1);
            return;
        }
        navigation = keypad_navigation[keycode - KEY_KP7];
    }
    length=vga_console_key(vc->vc_num + 1,navigation,
        1u+(console_shift_down?1u:0u)+(console_alt_down?2u:0u)+(console_ctrl_down?4u:0u),bytes);
    if (!length && !console_key_to_bytes(keycode,bytes,&length)) return;
    if (length == 1 && console_alt_down) {
        if (kbd_table[fg_console].modeflags & BIT(VC_META)) {
            bytes[1] = bytes[0]; bytes[0] = 27; length = 2;
        } else bytes[0] |= 0x80;
    }
    /* Feed through the same canonical/ISIG handling used by PTY hosts. */
    console_queue_key(vc, bytes, length);
}

void vt_reset_unicode(unsigned int console)
{
    kbd_table[console] = (struct kbd_struct){
        .kbdmode = VC_UNICODE, .modeflags = BIT(VC_META) | BIT(VC_REPEAT),
    };
}

void vt_set_leds_compute_shiftstate(void)
{
    console_modifier_keys = 0;
    console_shift_down = console_ctrl_down = console_alt_down = false;
    input_handler_for_each_handle(&kbd_handler, NULL, kbd_update_leds);
}

int vt_do_kdskbmode(unsigned int console, unsigned int arg)
{
    struct kbd_struct *kbd = &kbd_table[console];
    switch (arg) {
    case K_RAW: kbd->kbdmode = VC_RAW; break;
    case K_MEDIUMRAW: kbd->kbdmode = VC_MEDIUMRAW; break;
    case K_XLATE: kbd->kbdmode = VC_XLATE; break;
    case K_UNICODE: kbd->kbdmode = VC_UNICODE; break;
    case K_OFF: kbd->kbdmode = VC_OFF; break;
    default: return -EINVAL;
    }
    struct tty_struct *tty = tty_port_tty_get(&vc_cons[console].d->port);
    if (tty) {
        tty_buffer_flush(tty->port);
        n_tty_flush_buffer(tty);
        tty_kref_put(tty);
    }
    return 0;
}

int vt_do_kdgkbmode(unsigned int console)
{
    switch (kbd_table[console].kbdmode) {
    case VC_RAW: return K_RAW;
    case VC_MEDIUMRAW: return K_MEDIUMRAW;
    case VC_UNICODE: return K_UNICODE;
    case VC_OFF: return K_OFF;
    default: return K_XLATE;
    }
}

int vt_do_kdskbmeta(unsigned int console, unsigned int arg)
{
    if (arg == K_METABIT) kbd_table[console].modeflags &= ~BIT(VC_META);
    else if (arg == K_ESCPREFIX) kbd_table[console].modeflags |= BIT(VC_META);
    else return -EINVAL;
    return 0;
}

int vt_do_kdgkbmeta(unsigned int console)
{
    return kbd_table[console].modeflags & BIT(VC_META) ? K_ESCPREFIX : K_METABIT;
}

int vt_do_kdskled(unsigned int console, int cmd, unsigned long arg, int perm)
{
    struct kbd_struct *kbd = &kbd_table[console];
    switch (cmd) {
    case KDGKBLED:
        return put_user(kbd->ledflagstate | (kbd->default_ledflagstate << 4), (u8 __user *)arg);
    case KDSKBLED:
        if (!perm) return -EPERM;
        if (arg & ~0x77ul) return -EINVAL;
        kbd->ledflagstate = arg & 7;
        kbd->default_ledflagstate = (arg >> 4) & 7;
        break;
    case KDGETLED:
        return put_user(led_state(), (u8 __user *)arg);
    case KDSETLED:
        if (!perm) return -EPERM;
        if (arg <= 7) {
            kbd->ledmode = LED_SHOW_IOCTL;
            ledioctl = arg;
        } else kbd->ledmode = LED_SHOW_FLAGS;
        break;
    default:
        return -ENOIOCTLCMD;
    }
    input_handler_for_each_handle(&kbd_handler, NULL, kbd_update_leds);
    return 0;
}
