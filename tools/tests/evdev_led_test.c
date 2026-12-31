/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <uapi/linux/fcntl.h>
#include <uapi/linux/time.h>
#include <linux/init.h>

#define O_NONBLOCK LINUX_O_NONBLOCK
#define CLOCK_REALTIME LINUX_CLOCK_REALTIME
#define CLOCK_MONOTONIC LINUX_CLOCK_MONOTONIC
#define CLOCK_BOOTTIME LINUX_CLOCK_BOOTTIME
/* This fixture calls the ioctl directly and does not boot the kernel. */
#undef device_initcall
#define device_initcall(fn) _Static_assert(__builtin_types_compatible_p(__typeof__(&fn), initcall_t), "initcall signature")
#include "../../drivers/input/evdev.c"

static bool writable = true;

unsigned long copy_to_user(void *to, const void *from, unsigned long count)
{
    if (!writable || !to) return count;
    memcpy(to, from, count);
    return 0;
}

unsigned long copy_from_user(void *to, const void *from, unsigned long count)
{
    if (!from) return count;
    memcpy(to, from, count);
    return 0;
}

unsigned long clear_user(void *to, unsigned long count)
{
    if (!writable || !to) return count;
    memset(to, 0, count);
    return 0;
}

void *kernel_malloc(uint64_t bytes) { return malloc(bytes); }
void kernel_free(void *ptr) { free(ptr); }

int time_clock_get(int clock, struct linux_timespec *now)
{
    (void)clock;
    *now = (struct linux_timespec){0};
    return 0;
}

void input_inject_event(struct input_handle *handle, unsigned int type, unsigned int code, int value)
{ (void)handle; (void)type; (void)code; (void)value; abort(); }
int input_get_keycode(struct input_dev *dev, struct input_keymap_entry *key)
{ (void)dev; (void)key; abort(); }
int input_set_keycode(struct input_dev *dev, const struct input_keymap_entry *key)
{ (void)dev; (void)key; abort(); }
int input_grab_device(struct input_handle *handle) { (void)handle; abort(); }
void input_release_device(struct input_handle *handle) { (void)handle; abort(); }
int input_flush_device(struct input_handle *handle, struct file *file)
{ (void)handle; (void)file; abort(); }
int __wake_up(wait_queue_head_t *head, unsigned int mode, int count, void *key)
{ (void)head; (void)mode; (void)count; (void)key; abort(); }

static void query_leds(struct file *file, struct input_dev *dev, struct evdev_client *client)
{
    unsigned char bytes[16];
    memset(bytes, 0xaa, sizeof(bytes));
    assert(evdev_do_ioctl(file, EVIOCGLED(sizeof(bytes)), bytes) == sizeof(dev->led));
    for (size_t i = 0; i < sizeof(dev->led); ++i) assert(bytes[i] == 0);
    for (size_t i = sizeof(dev->led); i < sizeof(bytes); ++i) assert(bytes[i] == 0xaa);

    set_bit(LED_CAPSL, dev->led);
    const struct input_event pending[] = {
        {.type = EV_LED, .code = LED_CAPSL, .value = 0},
        {.type = EV_KEY, .code = KEY_A, .value = 1},
        {.type = EV_SYN, .code = SYN_REPORT},
    };
    for (size_t i = 0; i < sizeof(pending) / sizeof(pending[0]); ++i)
        evdev_queue_event(client, &pending[i]);
    assert(evdev_do_ioctl(file, EVIOCGLED(1), bytes) == 1);
    assert(bytes[0] == 1U << LED_CAPSL);
    assert(client->head == 2 && client->packet_head == 2);
    assert(client->buffer[0].type == EV_KEY && client->buffer[1].type == EV_SYN);

    writable = false;
    assert(evdev_do_ioctl(file, EVIOCGLED(1), bytes) == -EFAULT);
    assert(client->buffer[2].type == EV_SYN && client->buffer[2].code == SYN_DROPPED);
    assert(evdev_do_ioctl(file, EVIOCGLED(0), NULL) == 0);
    writable = true;
    assert(evdev_do_ioctl(file, EVIOCGLED(1), NULL) == -EFAULT);
}

static void query_touchpad(struct file *file, struct input_dev *dev)
{
    const unsigned int slot_count = 3;
    struct input_mt *mt = calloc(1, sizeof(*mt) + slot_count * sizeof(mt->slots[0]));
    struct input_absinfo absinfo[ABS_CNT] = {};
    assert(mt);
    mt->num_slots = slot_count;
    dev->mt = mt;
    dev->absinfo = absinfo;
    dev->id = (struct input_id){BUS_I2C, 0x06cb, 0x7e92, 0x100};
    absinfo[ABS_MT_POSITION_Y] = (struct input_absinfo){.minimum = 32, .maximum = 4095, .resolution = 68};
    set_bit(INPUT_PROP_POINTER, dev->propbit);
    set_bit(INPUT_PROP_BUTTONPAD, dev->propbit);
    set_bit(ABS_MT_SLOT, dev->absbit);
    set_bit(ABS_MT_TOOL_TYPE, dev->absbit);
    input_mt_set_value(&mt->slots[0], ABS_MT_TRACKING_ID, 7);
    input_mt_set_value(&mt->slots[1], ABS_MT_TRACKING_ID, 3);
    input_mt_set_value(&mt->slots[2], ABS_MT_TRACKING_ID, -1);

    struct input_id id;
    assert(!evdev_do_ioctl(file, EVIOCGID, &id));
    assert(id.bustype == BUS_I2C && id.product == 0x7e92);
    u32 properties = 0;
    assert(evdev_do_ioctl(file, EVIOCGPROP(sizeof(properties)), &properties) == sizeof(properties));
    assert(properties == (BIT(INPUT_PROP_POINTER) | BIT(INPUT_PROP_BUTTONPAD)));
    unsigned long axes = 0;
    assert(evdev_do_ioctl(file, EVIOCGBIT(EV_ABS, sizeof(axes)), &axes) == sizeof(axes));
    assert(axes & BIT(ABS_MT_SLOT) && axes & BIT(ABS_MT_TOOL_TYPE));
    struct input_absinfo axis;
    assert(!evdev_do_ioctl(file, EVIOCGABS(ABS_MT_POSITION_Y), &axis));
    assert(axis.minimum == 32 && axis.resolution == 68);
    int slots[] = {ABS_MT_TRACKING_ID, 42, 42, 42, 42, 42};
    assert(!evdev_do_ioctl(file, EVIOCGMTSLOTS(sizeof(slots)), slots));
    assert(slots[1] == 7 && slots[2] == 3 && slots[3] == -1 && slots[4] == 42 && slots[5] == 42);
    input_mt_set_value(&mt->slots[0], ABS_MT_TRACKING_ID, -1);
    assert(!evdev_do_ioctl(file, EVIOCGMTSLOTS(sizeof(slots)), slots));
    assert(slots[1] == -1 && slots[2] == 3 && slots[3] == -1);
    slots[0] = ABS_X;
    assert(evdev_do_ioctl(file, EVIOCGMTSLOTS(sizeof(slots)), slots) == -EINVAL);
    assert(evdev_do_ioctl(file, EVIOCGMTSLOTS(3), slots) == -EINVAL);
    slots[0] = ABS_MT_TRACKING_ID;
    writable = false;
    assert(evdev_do_ioctl(file, EVIOCGMTSLOTS(sizeof(slots)), slots) == -EFAULT);
    writable = true;
    free(mt);
}

int main(void)
{
    const unsigned int capacity = 16;
    struct input_dev device = {0};
    struct evdev evdev = {.handle.dev = &device};
    struct evdev_client *client = calloc(1, sizeof(*client) + capacity * sizeof(client->buffer[0]));
    assert(client);
    client->evdev = &evdev;
    client->bufsize = capacity;
    struct file file = {.private_data = client};
    spin_lock_init(&device.event_lock);
    spin_lock_init(&client->buffer_lock);
    query_leds(&file, &device, client);
    query_touchpad(&file, &device);
    free(client);
    puts("evdev ioctl LED snapshots, queue consistency, touchpad capabilities and slots passed");
    return 0;
}
