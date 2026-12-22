#include "../internal.h"
#include <reliefnt/swap.h>

/** @brief Prepare an actually consumed bounded evdev/VT operand at syscall entry.
 * @param address User address. @param size Bytes consumed by this command.
 * @param writing True for device output. @return Zero, EFAULT or a private
 * prerequisite-wait marker. No device or input lock is held across page-in.
 */
static int input_ioctl_prepare(uint64_t address, uint64_t size, bool writing)
{
#ifdef CONFIG_SWAP
    int rc = swap_prepare_user_range(sched_current_task(), address, size, writing);
    if (rc == SWAP_STORAGE_CONTENDED) return KERNEL_SYSCALL_SWAP_CONTENDED;
    if (rc < 0) return -RELIEFOS_EFAULT;
#else
    (void)address; (void)size; (void)writing;
#endif
    return 0;
}

static void evdev_copy_text(char *dst, uint32_t capacity, const char *src);


/**
 * @brief Resolve the VT that owns an evdev-opening task.
 * @param task Current task; may be null.
 * @return Fixed VT number, or zero for an unbound raw evdev client.
 *
 * A directly started Xorg can inherit its console on standard input without
 * owning the controlling terminal. Brokers such as logind hold management
 * descriptors for multiple VTs; those descriptors do not identify the input
 * recipient. Leave their evdev descriptions unfiltered for session hand-off.
 */
uint32_t task_evdev_vt_hint(const struct task *task)
{
    const struct task_fd_table_state *fds;
    if (!task) return 0;
    if (pty_vt_number(task->controlling_pty_id))
        return task->controlling_pty_id;
    fds = sched_task_fds(task);
    for (uint32_t i = 0; i < fds->pty_fd_count; ++i) {
        const struct task_pty_fd *entry = &fds->pty_fds[i];
        if (entry->used && entry->fd == 0 && entry->endpoint == TASK_PTY_ENDPOINT_SLAVE &&
            pty_vt_number(entry->pty_id))
            return entry->pty_id;
    }
    return 0;
}

/**
 * @brief Bind an evdev description once its reader has a controlling or launch VT.
 * @param task Current task; may be null for an invalid syscall context.
 * @param file Evdev open-file description to update.
 * @return Nothing; an already-bound or otherwise unresolvable descriptor is unchanged.
 *
 * Direct graphical sessions may open evdev before attaching their launch
 * terminal. Retry the lookup at read/poll time and preserve any hand-off
 * snapshots queued before the terminal was attached.
 */
void task_evdev_bind_vt(struct task *task, struct task_file *file)
{
    uint32_t number;
    if (!task || !file || file->input_vt || file->input_vt_manual) return;
    number = task_evdev_vt_hint(task);
    if (number) file->input_vt = number;
}

static void evdev_copy_text(char *dst, uint32_t capacity, const char *src)
{
    uint32_t i = 0;
    if (!dst || !capacity) return;
    while (src && src[i] && i + 1U < capacity) {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = 0;
}

/**
 * @brief Write global VT query results after a VT descriptor has been resolved.
 * @param request VT_OPENQRY or VT_GETSTATE.
 * @param user_arg User output address, checked for writable access here.
 * @return Zero on success or a negative errno.
 */
int task_vt_query_ioctl(uint64_t request, uint64_t user_arg)
{
    if (request == VT_OPENQRY) {
        int rc = input_ioctl_prepare(user_arg, sizeof(int), true);
        if (rc) return rc;
        if (!user_range_writable(user_arg, sizeof(int))) return -RELIEFOS_EFAULT;
        int free_vt = pty_vt_open_query();
        *(int *)(uintptr_t)user_arg = free_vt;
        return 0;
    }
    int rc = input_ioctl_prepare(user_arg, sizeof(struct vt_stat), true);
    if (rc) return rc;
    if (!user_range_writable(user_arg, sizeof(struct vt_stat))) return -RELIEFOS_EFAULT;
    struct vt_stat *state = (struct vt_stat *)(uintptr_t)user_arg;
    state->v_active = (unsigned short)pty_vt_active();
    state->v_state = (unsigned short)pty_vt_state_bitmap();
    return 0;
}

/**
 * @brief Dispatch input ioctls on the canonical open file description.
 * @param file Borrowed evdev description under the execution transaction.
 * @param request Linux ioctl request or the ReliefOS VT filter control.
 * @param user_arg Scalar or user address as selected by the request.
 * @return Ioctl result, negative errno or the swap retry sentinel.
 */
int task_evdev_ioctl(struct task_file *file, uint64_t request, uint64_t user_arg)
{
    uint32_t device_kind;
    uint32_t size;
    if (!task_device_is_evdev(file)) {
        return -RELIEFOS_ENOTTY;
    }
    if (file->input_revoked) return -RELIEFOS_ENODEV;
    device_kind = file->node.first_cluster;
    const struct input_evdev_identity *identity = input_evdev_identity(device_kind);
    if (request == RELIEFOS_EVIOCSVT) {
        uint32_t number;
        int rc = input_ioctl_prepare(user_arg, sizeof(number), false);
        if (rc) return rc;
        if (!user_range_ok(user_arg, sizeof(number))) return -RELIEFOS_EFAULT;
        __builtin_memcpy(&number, (const void *)(uintptr_t)user_arg, sizeof(number));
        if (number && !pty_vt_id(number)) return -RELIEFOS_EINVAL;
        file->input_vt = number;
        file->input_vt_manual = 1;
        file->aux = input_evdev_cursor_now();
        return 0;
    }
    if (request == EVIOCGVERSION) {
        int rc = input_ioctl_prepare(user_arg, sizeof(int), true);
        if (rc) return rc;
        if (!user_range_writable(user_arg, sizeof(int))) return -RELIEFOS_EFAULT;
        *(int *)(uintptr_t)user_arg = 0x00010001;
        return 0;
    }
    if (request == EVIOCGID) {
        int rc = input_ioctl_prepare(user_arg, sizeof(identity->id), true);
        if (rc) return rc;
        if (!user_range_writable(user_arg, sizeof(identity->id))) return -RELIEFOS_EFAULT;
        *(struct input_id *)(uintptr_t)user_arg = identity->id;
        return 0;
    }
    if (request == EVIOCGRAB) {
        /* Linux tests the full scalar argument for nonzero without dereferencing. */
        int64_t token;
        token = input_evdev_grab(device_kind, file->aux2, user_arg != 0,
                                 sched_current_pid());
        if (token < 0) return (int)token;
        file->aux2 = (uint64_t)token;
        return 0;
    }
    if (request == EVIOCREVOKE) {
        if (user_arg) return -RELIEFOS_EINVAL;
        file->input_revoked_readable = input_evdev_available_vt(
            device_kind, file->aux, file->aux2, file->input_vt);
        file->input_revoked = true;
        input_evdev_release(device_kind, file->aux2);
        file->aux2 = 0;
        kernel_poll_readiness_notify_source(KERNEL_POLL_SOURCE_FALLBACK_FILE,
                                            (uintptr_t)file, POLLHUP | POLLERR);
        return 0;
    }
    if (_IOC_TYPE(request) != 'E') {
        return -RELIEFOS_ENOTTY;
    }
    size = _IOC_SIZE(request);
    if (_IOC_NR(request) == 0x03 && _IOC_DIR(request) == _IOC_READ) {
        /* EVIOCGREP: the default key repeat delay and period. */
        unsigned int rep[2] = {250u, 667u};
        if (size < sizeof(rep)) return -RELIEFOS_EFAULT;
        int rc = input_ioctl_prepare(user_arg, sizeof(rep), true);
        if (rc) return rc;
        if (!user_range_writable(user_arg, sizeof(rep)))
            return -RELIEFOS_EFAULT;
        __builtin_memcpy((void *)(uintptr_t)user_arg, rep, sizeof(rep));
        return 0;
    }
    if (_IOC_NR(request) == 0x03 && _IOC_DIR(request) == _IOC_WRITE) {
        /* EVIOCSREP: key repeat parameters are accepted and ignored. */
        return 0;
    }
    if (_IOC_NR(request) == 0x19 && _IOC_DIR(request) == _IOC_READ) {
        uint64_t leds = device_kind == STORAGE_DEV_KIND_KEYBOARD && input_caps_lock_active()
                            ? 1ULL << LED_CAPSL : 0;
        uint32_t count = size < sizeof(leds) ? size : sizeof(leds);
        int rc = input_ioctl_prepare(user_arg, count, true);
        if (rc) return rc;
        if (count && !user_range_writable(user_arg, count)) return -RELIEFOS_EFAULT;
        for (uint32_t i = 0; i < count; ++i)
            ((uint8_t *)(uintptr_t)user_arg)[i] = (uint8_t)(leds >> (8U * i));
        return (int)count;
    }
    if ((_IOC_NR(request) == 0x1a || _IOC_NR(request) == 0x1b) &&
        _IOC_DIR(request) == _IOC_READ) {
        /* EVIOCGSND and EVIOCGSW: no sounds or switch states exist on these
         * devices, so the bitmaps are all zeroes. */
        uint32_t count = size < sizeof(uint64_t) ? size : sizeof(uint64_t);
        int rc = input_ioctl_prepare(user_arg, count, true);
        if (rc) return rc;
        if (count && !user_range_writable(user_arg, count)) return -RELIEFOS_EFAULT;
        for (uint32_t i = 0; i < count; ++i)
            ((uint8_t *)(uintptr_t)user_arg)[i] = 0;
        return (int)count;
    }
    uint32_t nr = _IOC_NR(request);
    if (nr == 0x18 && _IOC_DIR(request) == _IOC_READ) {
        uint32_t bitmap_size = (KEY_CNT + 7U) / 8U;
        uint32_t count = size < bitmap_size ? size : bitmap_size;
        int rc = input_ioctl_prepare(user_arg, count, true);
        if (rc) return rc;
        if (count && !user_range_writable(user_arg, count)) return -RELIEFOS_EFAULT;
        return (int)input_evdev_key_state(device_kind, (void *)(uintptr_t)user_arg, count);
    }
    if (nr >= 0x40 && nr <= 0x40 + ABS_MAX && _IOC_DIR(request) == _IOC_READ) {
        struct input_absinfo info;
        int rc = input_evdev_device_absinfo(device_kind, nr - 0x40, &info);
        if (rc) return rc;
        uint32_t count = size < sizeof(info) ? size : sizeof(info);
        rc = input_ioctl_prepare(user_arg, count, true);
        if (rc) return rc;
        if (count && !user_range_writable(user_arg, count)) return -RELIEFOS_EFAULT;
        if (count) __builtin_memcpy((void *)(uintptr_t)user_arg, &info, count);
        return 0;
    }
    if (nr == 0x09 && _IOC_DIR(request) == _IOC_READ) {
        uint64_t properties = input_evdev_properties(device_kind);
        uint32_t count = size < sizeof(properties) ? size : sizeof(properties);
        int rc = input_ioctl_prepare(user_arg, count, true);
        if (rc) return rc;
        if (count && !user_range_writable(user_arg, count)) return -RELIEFOS_EFAULT;
        if (count) __builtin_memcpy((void *)(uintptr_t)user_arg, &properties, count);
        return (int)count;
    }
    if (nr == 0x0a && _IOC_DIR(request) == _IOC_READ) {
        int32_t values[INPUT_TOUCHPAD_SLOTS];
        uint32_t axis;
        if (size < sizeof(axis)) return -RELIEFOS_EINVAL;
        int rc = input_ioctl_prepare(user_arg, sizeof(axis), false);
        if (rc) return rc;
        if (!user_range_ok(user_arg, sizeof(axis))) return -RELIEFOS_EFAULT;
        __builtin_memcpy(&axis, (const void *)(uintptr_t)user_arg, sizeof(axis));
        rc = input_evdev_mt_slots(device_kind, axis, values,
                                  (size - sizeof(axis)) / sizeof(values[0]));
        if (rc <= 0) return rc;
        uint32_t bytes = (uint32_t)rc * sizeof(values[0]);
        rc = input_ioctl_prepare(user_arg + sizeof(axis), bytes, true);
        if (rc) return rc;
        if (!user_range_writable(user_arg + sizeof(axis), bytes)) return -RELIEFOS_EFAULT;
        __builtin_memcpy((void *)(uintptr_t)(user_arg + sizeof(axis)), values, bytes);
        return 0;
    }
    bool writes = nr == 0x06 || nr == 0x07 || nr == 0x08 ||
                  (nr >= 0x20 && nr <= 0x20 + EV_MAX);
    if (size && writes) {
        int rc = input_ioctl_prepare(user_arg, size, true);
        if (rc) return rc;
    }
    if (!size || !(writes ? user_range_writable(user_arg, size) : user_range_ok(user_arg, size))) {
        return -RELIEFOS_EFAULT;
    }
    if (_IOC_NR(request) == 0x06 || _IOC_NR(request) == 0x07 ||
        _IOC_NR(request) == 0x08) {
        const char *value;
        if (_IOC_NR(request) == 0x06) {
            value = identity->name;
        } else if (_IOC_NR(request) == 0x07) {
            value = identity->phys;
        } else {
            /* EVIOCGUNIQ: the virtual devices carry no unique serial. */
            value = "";
        }
        evdev_copy_text((char *)(uintptr_t)user_arg, size, value);
        return 0;
    }
    if (_IOC_NR(request) >= 0x20 && _IOC_NR(request) <= 0x20 + EV_MAX) {
        uint32_t event_type = _IOC_NR(request) - 0x20U;
        input_evdev_capabilities(device_kind, event_type,
                                 (void *)(uintptr_t)user_arg, size);
        return 0;
    }
    return -RELIEFOS_ENOTTY;
}
