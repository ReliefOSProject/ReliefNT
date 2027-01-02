#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "modules/syscall_dispatch.h"
#include "../../drivers/tty/input/input.c"

void drm_file_close(struct task_file *file)
{ if (file) file->drm_file = NULL; }

static bool output_writable = true;
bool user_range_ok(uint64_t address, uint64_t length)
{ return address != 0 || length == 0; }
bool user_range_writable(uint64_t address, uint64_t length)
{ return output_writable && user_range_ok(address, length); }
uint32_t sched_current_pid(void) { return 1; }
uint32_t pty_vt_active(void) { return 1; }
uint64_t time_uptime_us(void) { return 0; }
void kernel_spin_lock_irqsave(struct kernel_spinlock *lock, uint64_t *flags)
{ (void)lock; *flags = 0; }
void kernel_spin_unlock_irqrestore(struct kernel_spinlock *lock, uint64_t flags)
{ (void)lock; (void)flags; }
static unsigned poll_notifications;
void kernel_poll_readiness_notify(void) { ++poll_notifications; }
uint32_t kernel_wait_queue_wake_one_interruptible(struct kernel_wait_queue *queue)
{
    (void)queue;
    assert(!"unexpected epoll notification in evdev LED test");
    return 0;
}

static void check_touchpad(struct task_file *file)
{
    input_init();
    const uint32_t kind = STORAGE_DEV_KIND_TOUCHPAD;
    assert(!input_evdev_present(kind) && !input_evdev_identity(kind));
    struct input_touchpad_info info = {
        .id = {BUS_I2C, 0x06cb, 0x7e92, 0x100},
        .name = "DELL0870 Touchpad", .phys = "i2c-DELL0870:00/input0",
        .x = {.minimum = 16, .maximum = 4095, .resolution = 37},
        .y = {.minimum = 32, .maximum = 4095, .resolution = 68},
        .slots = 3, .buttons = 1, .buttonpad = true, .confidence = true,
    };
    assert(input_touchpad_register(&info) == 0);
    assert(input_evdev_present(kind));
    assert(input_touchpad_register(&info) == -RELIEFOS_EBUSY);
    file->node.first_cluster = kind;
    struct input_id id;
    assert(task_evdev_ioctl(file, EVIOCGID, (uintptr_t)&id) == 0);
    assert(id.bustype == BUS_I2C && id.product == 0x7e92);
    uint32_t props = 0;
    assert(task_evdev_ioctl(file, EVIOCGPROP(sizeof(props)), (uintptr_t)&props) == sizeof(props));
    assert(props == (1u << INPUT_PROP_POINTER | 1u << INPUT_PROP_BUTTONPAD));
    uint64_t axes = 0;
    assert(task_evdev_ioctl(file, EVIOCGBIT(EV_ABS, sizeof(axes)), (uintptr_t)&axes) == 0);
    assert(axes & (1ull << ABS_MT_SLOT));
    assert(axes & (1ull << ABS_MT_TOOL_TYPE));
    struct input_absinfo axis;
    assert(task_evdev_ioctl(file, EVIOCGABS(ABS_MT_POSITION_Y), (uintptr_t)&axis) == 0);
    assert(axis.value == 32 && axis.minimum == 32 && axis.resolution == 68);

    int32_t slots[6] = {ABS_MT_TRACKING_ID, 42, 42, 42, 42, 42};
    assert(task_evdev_ioctl(file, EVIOCGMTSLOTS(sizeof(slots)), (uintptr_t)slots) == 0);
    assert(slots[1] == -1 && slots[2] == -1 && slots[3] == -1 && slots[4] == 42 && slots[5] == 42);
    slots[0] = ABS_X;
    assert(task_evdev_ioctl(file, EVIOCGMTSLOTS(sizeof(slots)), (uintptr_t)slots) == -RELIEFOS_EINVAL);
    assert(task_evdev_ioctl(file, EVIOCGMTSLOTS(3), (uintptr_t)slots) == -RELIEFOS_EINVAL);
    slots[0] = ABS_MT_TRACKING_ID;
    output_writable = false;
    assert(task_evdev_ioctl(file, EVIOCGMTSLOTS(sizeof(slots)), (uintptr_t)slots) == -RELIEFOS_EFAULT);
    output_writable = true;

    struct input_touchpad_contact contacts[] = {{7, 400, 800, false}, {3, 700, 1200, true}};
    uint64_t cursor = input_evdev_cursor_now();
    unsigned notifications = poll_notifications;
    input_touchpad_report(contacts, 2, 1);
    assert(poll_notifications == notifications + 1);
    struct input_event packet[64];
    int bytes = input_evdev_read(kind, &cursor, packet, sizeof(packet), 0);
    assert(bytes > 0 && bytes % sizeof(*packet) == 0);
    assert(packet[0].code == BTN_TOUCH && packet[0].type == EV_KEY && packet[0].value == 1);
    assert(packet[bytes / sizeof(*packet) - 1].type == EV_SYN);
    assert(task_evdev_ioctl(file, EVIOCGMTSLOTS(sizeof(slots)), (uintptr_t)slots) == 0);
    int32_t tracking = slots[2];
    assert(tracking >= 0 && tracking != slots[1] && slots[3] == -1);

    /* Moving a remaining contact keeps its slot and tracking ID. */
    contacts[1].x += 12;
    input_touchpad_report(contacts + 1, 1, 0);
    assert(task_evdev_ioctl(file, EVIOCGMTSLOTS(sizeof(slots)), (uintptr_t)slots) == 0);
    assert(slots[1] == -1 && slots[2] == tracking);
    slots[0] = ABS_MT_TOOL_TYPE;
    assert(task_evdev_ioctl(file, EVIOCGMTSLOTS(sizeof(slots)), (uintptr_t)slots) == 0);
    assert(slots[2] == MT_TOOL_PALM);

    input_set_graphical_vt(1);
    cursor = input_evdev_cursor_now();
    input_set_graphical_vt(0);
    input_touchpad_report(NULL, 0, 0);
    assert(!input_evdev_available_vt(kind, cursor, 0, 1));
    input_set_graphical_vt(1);
    bytes = input_evdev_read_vt(kind, &cursor, packet, sizeof(packet), 0, 1);
    assert(bytes > 0 && packet[0].code == BTN_TOUCH && !packet[0].value);
    slots[0] = ABS_MT_TRACKING_ID;
    assert(task_evdev_ioctl(file, EVIOCGMTSLOTS(sizeof(slots)), (uintptr_t)slots) == 0);
    assert(slots[1] == -1 && slots[2] == -1 && slots[3] == -1);
}

int main(void)
{
    struct task_file file = {.flags = TASK_FILE_FLAG_DEV_NODE};
    file.node.first_cluster = STORAGE_DEV_KIND_KEYBOARD;
    uint8_t buffer[16];
    input_init();
    memset(buffer, 0xaa, sizeof(buffer));
    assert(task_evdev_ioctl(&file, EVIOCGLED(16), (uintptr_t)buffer) == 8);
    for (unsigned i = 0; i < 8; ++i) assert(buffer[i] == 0);
    for (unsigned i = 8; i < sizeof(buffer); ++i) assert(buffer[i] == 0xaa);
    input_push_key(KEY_CAPSLOCK, 1);
    assert(task_evdev_ioctl(&file, EVIOCGLED(1), (uintptr_t)buffer) == 1);
    assert(buffer[0] == 1U << LED_CAPSL);
    input_push_key(KEY_CAPSLOCK, 1);
    assert(task_evdev_ioctl(&file, EVIOCGLED(1), (uintptr_t)buffer) == 1);
    assert(buffer[0] == 1U << LED_CAPSL);
    output_writable = false;
    assert(task_evdev_ioctl(&file, EVIOCGLED(1), (uintptr_t)buffer) == -RELIEFOS_EFAULT);
    assert(task_evdev_ioctl(&file, EVIOCGLED(0), 0) == 0);
    output_writable = true;
    assert(task_evdev_ioctl(&file, EVIOCGLED(1), 0) == -RELIEFOS_EFAULT);
    uint32_t scope = 7;
    assert(task_evdev_ioctl(&file, RELIEFOS_EVIOCSVT, (uintptr_t)&scope) == -RELIEFOS_EINVAL);
    scope = 1;
    assert(task_evdev_ioctl(&file, RELIEFOS_EVIOCSVT, (uintptr_t)&scope) == 0);
    assert(file.input_vt == 1 && file.aux == input_evdev_cursor_now());
    input_set_graphical_vt(0);
    input_push_key(30, 1);
    assert(!input_evdev_available_vt(STORAGE_DEV_KIND_KEYBOARD, file.aux, 0, 1));
    assert(input_evdev_available(STORAGE_DEV_KIND_KEYBOARD, file.aux, 0));
    file.node.first_cluster = STORAGE_DEV_KIND_MOUSE;
    assert(task_evdev_ioctl(&file, EVIOCGLED(1), (uintptr_t)buffer) == 1);
    assert(buffer[0] == 0);
    struct input_absinfo axis = {.value = -1};
    assert(task_evdev_ioctl(&file, EVIOCGABS(ABS_X), (uintptr_t)&axis) == -RELIEFOS_EINVAL);
    assert(axis.value == -1);
    file.node.first_cluster = STORAGE_DEV_KIND_MOUSE_ABSOLUTE;
    const struct input_vmmouse_packet motion = {
        .motion.type = INPUT_EVENT_MOUSE, .absolute = true, .absolute_x = 45000,
    };
    input_push_vmmouse(&motion);
    assert(task_evdev_ioctl(&file, EVIOCGABS(ABS_X), (uintptr_t)&axis) == 0);
    assert(axis.value == 45000 && axis.minimum == 0 && axis.maximum == 65535);
    assert(task_evdev_ioctl(&file, EVIOCGABS(ABS_Z), (uintptr_t)&axis) == 0);
    assert(axis.value == 0 && axis.maximum == 0);
    output_writable = false;
    assert(task_evdev_ioctl(&file, EVIOCGABS(ABS_X), (uintptr_t)&axis) == -RELIEFOS_EFAULT);
    output_writable = true;
    check_touchpad(&file);
    puts("EVIOCGLED passed: real input state, bitmap size, untouched tail and EFAULT");
    return 0;
}

uint32_t pty_vt_id(uint32_t number) { return number >= 1 && number <= 6 ? number : 0; }
