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
uint64_t time_uptime_us(void) { return 0; }
void kernel_spin_lock_irqsave(struct kernel_spinlock *lock, uint64_t *flags)
{ (void)lock; *flags = 0; }
void kernel_spin_unlock_irqrestore(struct kernel_spinlock *lock, uint64_t flags)
{ (void)lock; (void)flags; }
/* This fixture covers LED/ioctl state, not poll waiter wakeups. */
void kernel_poll_readiness_notify(void) {}
uint32_t kernel_wait_queue_wake_one_interruptible(struct kernel_wait_queue *queue)
{
    (void)queue;
    assert(!"unexpected epoll notification in evdev LED test");
    return 0;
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
    puts("EVIOCGLED passed: real input state, bitmap size, untouched tail and EFAULT");
    return 0;
}

uint32_t pty_vt_id(uint32_t number) { return number >= 1 && number <= 6 ? number : 0; }
