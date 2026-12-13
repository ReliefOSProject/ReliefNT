/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/chrdev.h>
#include <reliefnt/export.h>
#include <reliefnt/heap.h>
#include <reliefnt/lock.h>
#include <reliefnt/sched.h>
#include <reliefnt/task/accessors.h>
#include <reliefnt/time.h>
#include <reliefnt/wait.h>
#include <reliefnt/usb_printer.h>
#include <reliefnt/devfs.h>
#include <linux/errno.h>
#include <linux/fcntl.h>
#include <linux/poll.h>

#define USB_PRINTER_MAJOR 180u
#define USB_PRINTER_IO_CHUNK 16384u

struct usb_printer {
    struct usb_printer *next;
    struct usb_device *device;
    struct usb_endpoint in, out;
    uint8_t interface_number;
    uint8_t minor;
    bool has_in, registered, writer_busy, disconnect_notified;
    struct character_device_registration registration;
};

static struct kernel_spinlock usb_printer_lock = KERNEL_SPINLOCK_INIT;
static struct usb_printer *usb_printers[USB_PRINTER_MAX_DEVICES];
static bool usb_printer_reserved[USB_PRINTER_MAX_DEVICES];
static struct usb_printer *usb_printer_list;

static struct usb_printer *usb_printer_find_locked(unsigned minor)
{
    for (struct usb_printer *printer = usb_printer_list; printer; printer = printer->next)
        if (printer->minor == minor) return printer;
    return NULL;
}

static struct usb_printer *usb_printer_for_file(const struct task_file *file)
{
    if (!file || file->node.first_cluster != STORAGE_DEV_KIND_USB_PRINTER ||
        file->node.volume_id >= USB_PRINTER_MAX_DEVICES) return NULL;
    uint64_t flags;
    kernel_spin_lock_irqsave(&usb_printer_lock, &flags);
    struct usb_printer *printer = usb_printer_find_locked((unsigned)file->node.volume_id);
    kernel_spin_unlock_irqrestore(&usb_printer_lock, flags);
    return printer;
}

static bool usb_printer_interrupted(const struct task *task)
{
    return task && (sched_task_pending(task) & ~task->blocked_signals);
}

static int usb_printer_host_acquire(struct usb_printer *printer, struct task *task,
                                    const struct task_file *file)
{
    const struct usb_device_operations *operations = printer->device->operations;
    for (;;) {
        if (__atomic_load_n(&printer->device->disconnected, __ATOMIC_ACQUIRE)) return -ENODEV;
        int rc = operations->acquire(printer->device);
        if (rc != -EAGAIN) return rc;
        if (file && (file->flags & LINUX_O_NONBLOCK)) return -EAGAIN;
        if (usb_printer_interrupted(task)) return -EINTR;
        sched_sleep_current_until(time_ticks() + 1u);
    }
}

static int usb_printer_open(struct task *task, struct task_file *file)
{
    struct usb_printer *printer = usb_printer_for_file(file);
    (void)task;
    if (!printer || __atomic_load_n(&printer->device->disconnected, __ATOMIC_ACQUIRE))
        return -ENODEV;
    return 0;
}

/** @brief Clear an endpoint halt once and retry a transfer that moved no data.
 * @param printer Open printer state pinned by the character OFD.
 * @param endpoint Configured bulk endpoint. @param buffer Transfer buffer.
 * @param length Maximum transfer size. @param actual Required byte count output.
 * @return Host-controller status; partial transfers are returned unchanged.
 * Caller holds the host-controller gate and releases it after this helper.
 */
static int usb_printer_bulk(struct usb_printer *printer, struct usb_endpoint *endpoint,
                            void *buffer, uint32_t length, uint32_t *actual)
{
    const struct usb_device_operations *operations = printer->device->operations;
    *actual = 0;
    int rc = operations->bulk(printer->device, endpoint, buffer, length, actual);
    if (rc != -EPIPE || *actual) return rc;

    rc = operations->clear_halt(printer->device, endpoint);
    if (rc || __atomic_load_n(&printer->device->disconnected, __ATOMIC_ACQUIRE))
        return rc ? rc : -ENODEV;
    *actual = 0;
    return operations->bulk(printer->device, endpoint, buffer, length, actual);
}

static int64_t usb_printer_read(struct task *task, struct task_file *file,
                                void *buffer, uint64_t length)
{
    struct usb_printer *printer = usb_printer_for_file(file);
    if (!printer || __atomic_load_n(&printer->device->disconnected, __ATOMIC_ACQUIRE))
        return -ENODEV;
    if (!printer->has_in) return -EINVAL;
    if (!length) return 0;
    if (!buffer) return -EFAULT;
    if (length > USB_PRINTER_IO_CHUNK) length = USB_PRINTER_IO_CHUNK;

    int rc = usb_printer_host_acquire(printer, task, file);
    if (rc) return rc;
    uint32_t actual = 0;
    rc = usb_printer_bulk(printer, &printer->in, buffer, (uint32_t)length, &actual);
    printer->device->operations->release(printer->device);
    if (actual > length) return -EPROTO;
    if (actual) return (int64_t)actual;
    return rc;
}

static int usb_printer_writer_acquire(struct usb_printer *printer, struct task *task,
                                      const struct task_file *file)
{
    for (;;) {
        if (__atomic_load_n(&printer->device->disconnected, __ATOMIC_ACQUIRE)) return -ENODEV;
        bool expected = false;
        if (__atomic_compare_exchange_n(&printer->writer_busy, &expected, true, false,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return 0;
        if (file && (file->flags & LINUX_O_NONBLOCK)) return -EAGAIN;
        if (usb_printer_interrupted(task)) return -EINTR;
        sched_sleep_current_until(time_ticks() + 1u);
    }
}

static int64_t usb_printer_write(struct task *task, struct task_file *file,
                                 const void *buffer, uint64_t length)
{
    struct usb_printer *printer = usb_printer_for_file(file);
    if (!printer || __atomic_load_n(&printer->device->disconnected, __ATOMIC_ACQUIRE))
        return -ENODEV;
    if (!length) return 0;
    if (!buffer) return -EFAULT;

    int rc = usb_printer_writer_acquire(printer, task, file);
    if (rc) return rc;

    uint64_t done = 0;
    while (done < length) {
        if (__atomic_load_n(&printer->device->disconnected, __ATOMIC_ACQUIRE)) {
            rc = -ENODEV;
            break;
        }
        uint32_t chunk = length - done > USB_PRINTER_IO_CHUNK
            ? USB_PRINTER_IO_CHUNK : (uint32_t)(length - done);
        rc = usb_printer_host_acquire(printer, task, file);
        if (rc) break;

        uint32_t actual = 0;
        rc = usb_printer_bulk(printer, &printer->out,
            (void *)((uintptr_t)buffer + done), chunk, &actual);
        if (actual > chunk) {
            printer->device->operations->release(printer->device);
            rc = -EPROTO;
            break;
        }
        printer->device->operations->release(printer->device);
        done += actual;
        if (rc || actual < chunk) {
            if (!rc && !actual) rc = -EIO;
            break;
        }
    }

    __atomic_store_n(&printer->writer_busy, false, __ATOMIC_RELEASE);
    kernel_poll_readiness_notify();
    return done ? (int64_t)done : rc;
}

static short usb_printer_poll(struct task_file *file, short events)
{
    struct usb_printer *printer = usb_printer_for_file(file);
    if (!printer || __atomic_load_n(&printer->device->disconnected, __ATOMIC_ACQUIRE))
        return POLLERR | POLLHUP;
    if ((file->flags & LINUX_O_ACCMODE) == LINUX_O_RDONLY ||
        __atomic_load_n(&printer->writer_busy, __ATOMIC_ACQUIRE)) return 0;
    return events & (POLLOUT | POLLWRNORM);
}

static const struct character_file_operations usb_printer_file_operations = {
    .open = usb_printer_open,
    .read = usb_printer_read,
    .write = usb_printer_write,
    .poll = usb_printer_poll,
};

int usb_printer_probe(struct usb_device *device, uint8_t interface_number,
                      struct usb_endpoint in, struct usb_endpoint out,
                      struct usb_printer **result)
{
    if (!result || *result || !device || !device->operations ||
        !device->operations->acquire || !device->operations->release ||
        !device->operations->bulk || !device->operations->clear_halt ||
        !out.address || (out.address & 0xf0u) || !(out.address & 0x0fu) ||
        (out.address & 0x80u) || !out.max_packet ||
        (in.address && ((in.address & 0xf0u) != 0x80u || !(in.address & 0x0fu) ||
                        !in.max_packet))) return -EINVAL;

    struct usb_printer *printer = kernel_malloc(sizeof(*printer));
    if (!printer) return -ENOMEM;
    *printer = (struct usb_printer){.device = device, .interface_number = interface_number,
        .in = in, .out = out, .has_in = in.address != 0};

    uint64_t flags;
    kernel_spin_lock_irqsave(&usb_printer_lock, &flags);
    unsigned minor;
    for (minor = 0; minor < USB_PRINTER_MAX_DEVICES; ++minor)
        if (!usb_printer_reserved[minor]) break;
    if (minor == USB_PRINTER_MAX_DEVICES) {
        kernel_spin_unlock_irqrestore(&usb_printer_lock, flags);
        kernel_free(printer);
        return -ENOSPC;
    }
    usb_printer_reserved[minor] = true;
    printer->minor = (uint8_t)minor;
    kernel_spin_unlock_irqrestore(&usb_printer_lock, flags);

    printer->registration = (struct character_device_registration){
        .major = USB_PRINTER_MAJOR, .first_minor = minor, .count = 1,
        .owner = device->owner, .operations = &usb_printer_file_operations,
    };
    int rc = character_device_register(&printer->registration);
    if (rc) {
        kernel_spin_lock_irqsave(&usb_printer_lock, &flags);
        usb_printer_reserved[minor] = false;
        kernel_spin_unlock_irqrestore(&usb_printer_lock, flags);
        kernel_free(printer);
        return rc;
    }

    kernel_spin_lock_irqsave(&usb_printer_lock, &flags);
    printer->registered = true;
    usb_printers[minor] = printer;
    printer->next = usb_printer_list;
    usb_printer_list = printer;
    kernel_spin_unlock_irqrestore(&usb_printer_lock, flags);
    devtmpfs_notify();
    if (__atomic_load_n(&device->disconnected, __ATOMIC_ACQUIRE)) {
        rc = usb_printer_disconnect(printer);
        if (!rc) {
            kernel_free(printer);
            return -ENODEV;
        }
    }
    *result = printer;
    return 0;
}

int usb_printer_disconnect(struct usb_printer *printer)
{
    if (!printer) return 0;
    __atomic_store_n(&printer->device->disconnected, true, __ATOMIC_RELEASE);
    if (!__atomic_exchange_n(&printer->disconnect_notified, true, __ATOMIC_ACQ_REL))
        kernel_poll_readiness_notify();
    if (printer->registered) {
        int rc = character_device_unregister(&printer->registration);
        if (rc && rc != -ENOENT) return rc;
        printer->registered = false;
    }

    uint64_t flags;
    kernel_spin_lock_irqsave(&usb_printer_lock, &flags);
    struct usb_printer **at = &usb_printer_list;
    while (*at && *at != printer) at = &(*at)->next;
    if (*at) *at = printer->next;
    usb_printers[printer->minor] = NULL;
    usb_printer_reserved[printer->minor] = false;
    kernel_spin_unlock_irqrestore(&usb_printer_lock, flags);
    devtmpfs_notify();
    return 0;
}

void usb_printer_release(struct usb_printer *printer)
{
    if (!printer) return;
    kernel_free(printer);
}

int usb_printer_devfs_lookup(const char *name, struct storage_node *out)
{
    if (!name || name[0] != 'l' || name[1] != 'p' || !name[2]) return -EINVAL;
    if (name[2] == '0' && name[3]) return -ENOENT;
    unsigned minor = 0;
    for (const char *digit = name + 2; *digit; ++digit) {
        if (*digit < '0' || *digit > '9') return -EINVAL;
        unsigned value = (unsigned)(*digit - '0');
        if (minor > (USB_PRINTER_MAX_DEVICES - 1u - value) / 10u) return -ENOENT;
        minor = minor * 10u + value;
    }
    if (minor >= USB_PRINTER_MAX_DEVICES) return -ENOENT;

    uint64_t flags;
    kernel_spin_lock_irqsave(&usb_printer_lock, &flags);
    struct usb_printer *printer = usb_printers[minor];
    bool active = printer && !__atomic_load_n(&printer->device->disconnected, __ATOMIC_ACQUIRE);
    kernel_spin_unlock_irqrestore(&usb_printer_lock, flags);
    if (!active) return -ENOENT;
    if (out) *out = (struct storage_node){
        .type = RELIEFOS_FS_TYPE_DEVICE,
        .flags = STORAGE_NODE_FLAG_DEV_NODE,
        .first_cluster = STORAGE_DEV_KIND_USB_PRINTER,
        .volume_id = minor,
    };
    return 0;
}

int usb_printer_devfs_readdir(uint64_t *cursor, struct reliefos_dir_entry *entry)
{
    if (!cursor || !entry) return -EINVAL;
    while (*cursor < USB_PRINTER_MAX_DEVICES) {
        unsigned minor = (unsigned)(*cursor)++;
        uint64_t flags;
        kernel_spin_lock_irqsave(&usb_printer_lock, &flags);
        struct usb_printer *printer = usb_printers[minor];
        bool active = printer && !__atomic_load_n(&printer->device->disconnected, __ATOMIC_ACQUIRE);
        kernel_spin_unlock_irqrestore(&usb_printer_lock, flags);
        if (!active) continue;
        entry->type = RELIEFOS_FS_TYPE_DEVICE;
        entry->name[0] = 'l';
        entry->name[1] = 'p';
        if (minor >= 10u) {
            entry->name[2] = (char)('0' + minor / 10u);
            entry->name[3] = (char)('0' + minor % 10u);
            entry->name[4] = 0;
        } else {
            entry->name[2] = (char)('0' + minor);
            entry->name[3] = 0;
        }
        return 1;
    }
    return 0;
}

EXPORT_SYMBOL(usb_printer_probe);
EXPORT_SYMBOL(usb_printer_disconnect);
EXPORT_SYMBOL(usb_printer_release);
