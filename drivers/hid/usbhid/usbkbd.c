/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/array_size.h>
#include <linux/errno.h>
#include <linux/hid.h>
#include <linux/usb/input.h>
#include <linux/sprintf.h>

/* HID Usage Tables, Keyboard/Keypad page (0x07). */
static const unsigned short usb_kbd_keycode[256] = {
    [0x04] = KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F, KEY_G, KEY_H,
             KEY_I, KEY_J, KEY_K, KEY_L, KEY_M, KEY_N, KEY_O, KEY_P,
             KEY_Q, KEY_R, KEY_S, KEY_T, KEY_U, KEY_V, KEY_W, KEY_X, KEY_Y, KEY_Z,
    [0x1e] = KEY_1, KEY_2, KEY_3, KEY_4, KEY_5, KEY_6, KEY_7, KEY_8, KEY_9, KEY_0,
    [0x28] = KEY_ENTER, KEY_ESC, KEY_BACKSPACE, KEY_TAB, KEY_SPACE, KEY_MINUS,
             KEY_EQUAL, KEY_LEFTBRACE, KEY_RIGHTBRACE, KEY_BACKSLASH, KEY_BACKSLASH,
             KEY_SEMICOLON, KEY_APOSTROPHE, KEY_GRAVE, KEY_COMMA, KEY_DOT, KEY_SLASH,
             KEY_CAPSLOCK,
    [0x3a] = KEY_F1, KEY_F2, KEY_F3, KEY_F4, KEY_F5, KEY_F6,
             KEY_F7, KEY_F8, KEY_F9, KEY_F10, KEY_F11, KEY_F12,
    [0x46] = KEY_SYSRQ, KEY_SCROLLLOCK, KEY_PAUSE, KEY_INSERT, KEY_HOME, KEY_PAGEUP,
             KEY_DELETE, KEY_END, KEY_PAGEDOWN, KEY_RIGHT, KEY_LEFT, KEY_DOWN, KEY_UP,
    [0x53] = KEY_NUMLOCK, KEY_KPSLASH, KEY_KPASTERISK, KEY_KPMINUS, KEY_KPPLUS,
             KEY_KPENTER, KEY_KP1, KEY_KP2, KEY_KP3, KEY_KP4, KEY_KP5, KEY_KP6,
             KEY_KP7, KEY_KP8, KEY_KP9, KEY_KP0, KEY_KPDOT, KEY_102ND, KEY_COMPOSE,
             KEY_POWER, KEY_KPEQUAL,
    [0x68] = KEY_F13, KEY_F14, KEY_F15, KEY_F16, KEY_F17, KEY_F18,
             KEY_F19, KEY_F20, KEY_F21, KEY_F22, KEY_F23, KEY_F24,
    [0x74] = KEY_OPEN, KEY_HELP, KEY_PROPS, KEY_FRONT, KEY_STOP, KEY_AGAIN,
             KEY_UNDO, KEY_CUT, KEY_COPY, KEY_PASTE, KEY_FIND, KEY_MUTE,
             KEY_VOLUMEUP, KEY_VOLUMEDOWN,
    [0x85] = KEY_KPCOMMA,
    [0x87] = KEY_RO, KEY_KATAKANAHIRAGANA, KEY_YEN, KEY_HENKAN, KEY_MUHENKAN,
             KEY_KPJPCOMMA,
    [0x90] = KEY_HANGEUL, KEY_HANJA, KEY_KATAKANA, KEY_HIRAGANA, KEY_ZENKAKUHANKAKU,
    [0xe0] = KEY_LEFTCTRL, KEY_LEFTSHIFT, KEY_LEFTALT, KEY_LEFTMETA,
             KEY_RIGHTCTRL, KEY_RIGHTSHIFT, KEY_RIGHTALT, KEY_RIGHTMETA,
};

struct usb_kbd {
    struct input_dev *dev;
    struct usb_device *usbdev;
    u8 old[8];
    struct urb *irq, *led;
    u8 newleds;
    char name[128], phys[64];
    u8 *new;
    struct usb_ctrlrequest *cr;
    u8 *leds;
    dma_addr_t new_dma, leds_dma;
    spinlock_t leds_lock;
    bool led_urb_submitted;
};

static void usb_kbd_changes(struct input_dev *input, const u8 *keys, const u8 *other, bool down)
{
    for (unsigned int i = 2; i < 8; ++i) {
        unsigned int code = usb_kbd_keycode[keys[i]];
        if (code && !memchr(other + 2, keys[i], 6)) input_report_key(input, code, down);
    }
}

static void usb_kbd_irq(struct urb *urb)
{
    struct usb_kbd *kbd = urb->context;
    switch (urb->status) {
    case -ECONNRESET: case -ENOENT: case -ESHUTDOWN: case -ENODEV:
        return;
    case 0:
        if (urb->actual_length != sizeof(kbd->old)) break;
        for (unsigned int i = 0; i < 8; ++i)
            input_report_key(kbd->dev, usb_kbd_keycode[0xe0 + i], kbd->new[0] & BIT(i));
        usb_kbd_changes(kbd->dev, kbd->old, kbd->new, false);
        usb_kbd_changes(kbd->dev, kbd->new, kbd->old, true);
        input_sync(kbd->dev);
        memcpy(kbd->old, kbd->new, sizeof(kbd->old));
        break;
    }
    usb_submit_urb(urb, GFP_ATOMIC);
}

static void usb_kbd_submit_leds(struct usb_kbd *kbd)
{
    if (*kbd->leds == kbd->newleds) return;
    u8 old = *kbd->leds;
    *kbd->leds = kbd->newleds;
    if (usb_submit_urb(kbd->led, GFP_ATOMIC)) *kbd->leds = old;
    else kbd->led_urb_submitted = true;
}

static void usb_kbd_led(struct urb *urb)
{
    struct usb_kbd *kbd = urb->context;
    unsigned long flags;
    spin_lock_irqsave(&kbd->leds_lock, flags);
    kbd->led_urb_submitted = false;
    if (!urb->status) usb_kbd_submit_leds(kbd);
    spin_unlock_irqrestore(&kbd->leds_lock, flags);
}

static int usb_kbd_event(struct input_dev *dev, unsigned int type, unsigned int code, int value)
{
    struct usb_kbd *kbd = input_get_drvdata(dev);
    unsigned long flags;
    (void)code;
    (void)value;
    if (type != EV_LED) return -EINVAL;
    spin_lock_irqsave(&kbd->leds_lock, flags);
    kbd->newleds = test_bit(LED_NUML, dev->led) |
                   (test_bit(LED_CAPSL, dev->led) << 1) |
                   (test_bit(LED_SCROLLL, dev->led) << 2) |
                   (test_bit(LED_COMPOSE, dev->led) << 3) |
                   (test_bit(LED_KANA, dev->led) << 4);
    /* The in-flight DMA byte is immutable. Its completion submits any change. */
    if (!kbd->led_urb_submitted) usb_kbd_submit_leds(kbd);
    spin_unlock_irqrestore(&kbd->leds_lock, flags);
    return 0;
}

static int usb_kbd_open(struct input_dev *dev)
{
    struct usb_kbd *kbd = input_get_drvdata(dev);
    return usb_submit_urb(kbd->irq, GFP_KERNEL) ? -EIO : 0;
}

static void usb_kbd_close(struct input_dev *dev)
{
    struct usb_kbd *kbd = input_get_drvdata(dev);
    usb_kill_urb(kbd->irq);
}

static void usb_kbd_free_mem(struct usb_device *udev, struct usb_kbd *kbd)
{
    usb_free_urb(kbd->irq);
    usb_free_urb(kbd->led);
    usb_free_coherent(udev, 8, kbd->new, kbd->new_dma);
    usb_free_coherent(udev, 1, kbd->leds, kbd->leds_dma);
    kfree(kbd->cr);
    kfree(kbd);
}

static int usb_kbd_probe(struct usb_interface *intf, const struct usb_device_id *id)
{
    struct usb_device *udev = interface_to_usbdev(intf);
    struct usb_host_interface *alt = intf->cur_altsetting;
    struct usb_endpoint_descriptor *ep;
    (void)id;
    if (alt->desc.bNumEndpoints != 1 ||
        usb_find_common_endpoints(alt, NULL, NULL, &ep, NULL) || usb_endpoint_maxp(ep) < 8)
        return -ENODEV;
    struct usb_kbd *kbd = kzalloc(sizeof(*kbd), GFP_KERNEL);
    if (!kbd) return -ENOMEM;
    struct input_dev *dev = input_allocate_device();
    int err = -ENOMEM;
    kbd->dev = dev;
    kbd->usbdev = udev;
    spin_lock_init(&kbd->leds_lock);
    kbd->irq = usb_alloc_urb(0, GFP_KERNEL);
    kbd->led = usb_alloc_urb(0, GFP_KERNEL);
    kbd->cr = kzalloc(sizeof(*kbd->cr), GFP_KERNEL);
    kbd->new = usb_alloc_coherent(udev, 8, GFP_KERNEL, &kbd->new_dma);
    kbd->leds = usb_alloc_coherent(udev, 1, GFP_KERNEL, &kbd->leds_dma);
    if (!dev || !kbd->irq || !kbd->led || !kbd->cr || !kbd->new || !kbd->leds) goto fail;
    *kbd->leds = 0;
    int n = usb_make_path(udev, kbd->phys, sizeof(kbd->phys));
    if (n < 0) { err = n; goto fail; }
    snprintf(kbd->phys + n, sizeof(kbd->phys) - n, "/input%u", alt->desc.bInterfaceNumber);
    snprintf(kbd->name, sizeof(kbd->name), "%s%s%s", udev->manufacturer ?: "",
             udev->manufacturer ? " " : "", udev->product ?: "USB HID Boot Keyboard");
    dev->name = kbd->name;
    dev->phys = kbd->phys;
    dev->dev.parent = &intf->dev;
    usb_to_input_id(udev, &dev->id);
    input_set_drvdata(dev, kbd);
    dev->open = usb_kbd_open;
    dev->close = usb_kbd_close;
    dev->event = usb_kbd_event;
    set_bit(EV_REP, dev->evbit);
    for (unsigned int i = 0; i < ARRAY_SIZE(usb_kbd_keycode); ++i)
        if (usb_kbd_keycode[i]) input_set_capability(dev, EV_KEY, usb_kbd_keycode[i]);
    for (unsigned int i = LED_NUML; i <= LED_KANA; ++i) input_set_capability(dev, EV_LED, i);
    usb_fill_int_urb(kbd->irq, udev, usb_rcvintpipe(udev, usb_endpoint_num(ep)),
                     kbd->new, 8, usb_kbd_irq, kbd, ep->bInterval);
    kbd->irq->transfer_dma = kbd->new_dma;
    kbd->irq->transfer_flags |= URB_NO_TRANSFER_DMA_MAP;
    *kbd->cr = (struct usb_ctrlrequest){
        .bRequestType = USB_TYPE_CLASS | USB_RECIP_INTERFACE,
        .bRequest = HID_REQ_SET_REPORT,
        .wValue = cpu_to_le16(0x0200),
        .wIndex = cpu_to_le16(alt->desc.bInterfaceNumber),
        .wLength = cpu_to_le16(1),
    };
    usb_fill_control_urb(kbd->led, udev, usb_sndctrlpipe(udev, 0), (u8 *)kbd->cr,
                         kbd->leds, 1, usb_kbd_led, kbd);
    kbd->led->transfer_dma = kbd->leds_dma;
    kbd->led->transfer_flags |= URB_NO_TRANSFER_DMA_MAP;
    err = input_register_device(dev);
    if (err) goto fail;
    usb_set_intfdata(intf, kbd);
    return 0;
fail:
    input_free_device(dev);
    usb_kbd_free_mem(udev, kbd);
    return err;
}

static void usb_kbd_disconnect(struct usb_interface *intf)
{
    struct usb_kbd *kbd = usb_get_intfdata(intf);
    usb_set_intfdata(intf, NULL);
    input_unregister_device(kbd->dev);
    usb_kill_urb(kbd->led);
    usb_kbd_free_mem(kbd->usbdev, kbd);
}

static const struct usb_device_id usb_kbd_id_table[] = {
    { USB_INTERFACE_INFO(USB_INTERFACE_CLASS_HID, USB_INTERFACE_SUBCLASS_BOOT, USB_INTERFACE_PROTOCOL_KEYBOARD) },
    { }
};
MODULE_DEVICE_TABLE(usb, usb_kbd_id_table);
static struct usb_driver usb_kbd_driver = {
    .name = "usbkbd", .id_table = usb_kbd_id_table,
    .probe = usb_kbd_probe, .disconnect = usb_kbd_disconnect,
};
module_usb_driver(usb_kbd_driver);
MODULE_LICENSE("Apache-2.0");
MODULE_DESCRIPTION("USB boot protocol keyboard");
