/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/errno.h>
#include <linux/fcntl.h>
#include <linux/poll.h>
#include <reliefnt/chrdev.h>
#include <reliefnt/devfs.h>
#include <reliefnt/lock.h>
#include <reliefnt/sched.h>
#include <reliefnt/task/types.h>
#include <reliefnt/time.h>
#include <reliefnt/usb_printer.h>

#define CHECK(value) do { if (!(value)) { \
    fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #value); exit(1); \
} } while (0)

static const struct character_device_registration *registration;
static bool fake_open, stall_once, short_write_once;
static bool block_next_write;
static bool transfer_started, allow_transfer;
static int acquire_result;
static unsigned releases, clears, transfers;
static unsigned readiness_notifications;
static unsigned char printed[65536];
static size_t printed_length;

void *kernel_malloc(size_t size) { return calloc(1, size); }
void kernel_free(void *pointer) { free(pointer); }
void kernel_spin_lock_irqsave(struct kernel_spinlock *lock, uint64_t *flags)
{
    while (__atomic_exchange_n(&lock->state, 1, __ATOMIC_ACQUIRE)) sched_yield();
    *flags = 0;
}
void kernel_spin_unlock_irqrestore(struct kernel_spinlock *lock, uint64_t flags)
{ CHECK(__atomic_load_n(&lock->state, __ATOMIC_RELAXED) && !flags);
  __atomic_store_n(&lock->state, 0, __ATOMIC_RELEASE); }
void kernel_poll_readiness_notify(void) { ++readiness_notifications; }
int character_device_register(const struct character_device_registration *value)
{
    CHECK(!registration && value && value->major == 180 && value->count == 1);
    registration = value;
    return 0;
}
int character_device_unregister(const struct character_device_registration *value)
{
    CHECK(value == registration);
    if (fake_open) return -EBUSY;
    registration = NULL;
    return 0;
}
uint64_t time_ticks(void) { return 1; }
void sched_sleep_current_until(uint64_t deadline) { (void)deadline; }
uint64_t storage_block_rdev(uint32_t value) { return value; }
int sound_service_card_index(uint32_t card) { (void)card; return -ENOENT; }

static int acquire(struct usb_device *device)
{ CHECK(device && !device->disconnected); return acquire_result; }
static void release(struct usb_device *device)
{ CHECK(device); ++releases; }
static int bulk(struct usb_device *device, struct usb_endpoint *endpoint,
                void *buffer, uint32_t length, uint32_t *actual)
{
    CHECK(device && endpoint && actual && length <= 16384);
    ++transfers;
    *actual = 0;
    if (stall_once) { stall_once = false; return -EPIPE; }
    if (endpoint->address & 0x80u) {
        *actual = length < 4 ? length : 4;
        memset(buffer, 0x5a, *actual);
        return 0;
    }
    if (block_next_write) {
        block_next_write = false;
        __atomic_store_n(&transfer_started, true, __ATOMIC_RELEASE);
        while (!__atomic_load_n(&allow_transfer, __ATOMIC_ACQUIRE)) sched_yield();
    }
    if (short_write_once) {
        short_write_once = false;
        *actual = length / 2;
        CHECK(printed_length + *actual <= sizeof(printed));
        memcpy(printed + printed_length, buffer, *actual);
        printed_length += *actual;
        return 0;
    }
    CHECK(printed_length + length <= sizeof(printed));
    memcpy(printed + printed_length, buffer, length);
    printed_length += length;
    *actual = length;
    return 0;
}
static int clear_halt(struct usb_device *device, struct usb_endpoint *endpoint)
{ CHECK(device && endpoint); ++clears; return 0; }
static const struct usb_device_operations usb_operations = {
    .acquire = acquire, .release = release, .bulk = bulk, .clear_halt = clear_halt,
};

struct concurrent_write {
    struct task_file *file;
    const unsigned char *buffer;
    int64_t result;
};

static void *run_concurrent_write(void *argument)
{
    struct concurrent_write *write = argument;
    write->result = registration->operations->write(NULL, write->file,
        write->buffer, 64);
    return NULL;
}

int main(void)
{
    struct usb_device device = {.operations = &usb_operations};
    struct usb_endpoint in = {.address = 0x81, .max_packet = 64};
    struct usb_endpoint out = {.address = 2, .max_packet = 64};
    struct usb_printer *printer = NULL;
    CHECK(usb_printer_probe(&device, 3, in, (struct usb_endpoint){0}, &printer) == -EINVAL);
    CHECK(usb_printer_probe(&device, 3, in,
        (struct usb_endpoint){.address = 0x82, .max_packet = 64}, &printer) == -EINVAL);
    CHECK(usb_printer_probe(&device, 3,
        (struct usb_endpoint){.address = 0x91, .max_packet = 64}, out, &printer) == -EINVAL);
    CHECK(usb_printer_probe(&device, 3, in, out, &printer) == 0 && printer);
    CHECK(registration && registration->first_minor == 0);

    struct storage_node node;
    CHECK(usb_printer_devfs_lookup("lp0", &node) == 0);
    CHECK(usb_printer_devfs_lookup("lp00", NULL) == -ENOENT);
    CHECK(node.type == RELIEFOS_FS_TYPE_DEVICE &&
          node.first_cluster == STORAGE_DEV_KIND_USB_PRINTER && node.volume_id == 0);
    struct linux_stat_abi status = {.st_mode = LINUX_S_IFCHR};
    devfs_stat_identity(&status, &node);
    CHECK(status.st_rdev == ((uint64_t)180u << 8));
    struct reliefos_dir_entry entry;
    uint64_t cursor = 0;
    CHECK(usb_printer_devfs_readdir(&cursor, &entry) == 1);
    CHECK(!strcmp(entry.name, "lp0") && entry.type == RELIEFOS_FS_TYPE_DEVICE);
    CHECK(usb_printer_devfs_readdir(&cursor, &entry) == 0);

    struct task_file file = {0};
    file.node = node;
    file.flags = LINUX_O_WRONLY;
    CHECK(registration->operations->open(NULL, &file) == 0);
    unsigned char input[40000];
    for (size_t i = 0; i < sizeof(input); ++i) input[i] = (unsigned char)i;
    CHECK(registration->operations->write(NULL, &file, input, sizeof(input)) == sizeof(input));
    CHECK(printed_length == sizeof(input) && !memcmp(printed, input, sizeof(input)));
    CHECK(transfers == 3 && releases == 3);
    CHECK(registration->operations->poll(&file, POLLOUT) == POLLOUT);

    printed_length = 0;
    short_write_once = true;
    CHECK(registration->operations->write(NULL, &file, input, 64) == 32);
    CHECK(printed_length == 32 && !memcmp(printed, input, 32));

    file.flags = LINUX_O_RDONLY;
    CHECK(registration->operations->poll(&file, POLLOUT) == 0);
    unsigned char received[16] = {0};
    CHECK(registration->operations->read(NULL, &file, received, sizeof(received)) == 4);
    CHECK(received[0] == 0x5a && received[3] == 0x5a);
    stall_once = true;
    CHECK(registration->operations->read(NULL, &file, received, sizeof(received)) == 4);
    CHECK(clears == 1 && received[0] == 0x5a);
    acquire_result = -EAGAIN;
    file.flags |= LINUX_O_NONBLOCK;
    CHECK(registration->operations->read(NULL, &file, received, sizeof(received)) == -EAGAIN);
    CHECK(releases == 6);
    acquire_result = 0;

    printed_length = 0;
    stall_once = true;
    file.flags = LINUX_O_WRONLY;
    CHECK(registration->operations->write(NULL, &file, input, 64) == 64);
    CHECK(clears == 2 && printed_length == 64);
    CHECK(!memcmp(printed, input, 64));

    acquire_result = -EAGAIN;
    file.flags |= LINUX_O_NONBLOCK;
    CHECK(registration->operations->write(NULL, &file, input, 1) == -EAGAIN);
    CHECK(releases == 7);
    acquire_result = 0;
    file.flags = LINUX_O_WRONLY;

    block_next_write = true;
    struct concurrent_write concurrent = {.file = &file, .buffer = input};
    pthread_t writer;
    unsigned notifications_before_write = readiness_notifications;
    CHECK(pthread_create(&writer, NULL, run_concurrent_write, &concurrent) == 0);
    while (!__atomic_load_n(&transfer_started, __ATOMIC_ACQUIRE)) sched_yield();
    CHECK(registration->operations->poll(&file, POLLOUT) == 0);
    file.flags |= LINUX_O_NONBLOCK;
    CHECK(registration->operations->write(NULL, &file, input, 1) == -EAGAIN);
    file.flags = LINUX_O_WRONLY;
    __atomic_store_n(&allow_transfer, true, __ATOMIC_RELEASE);
    CHECK(pthread_join(writer, NULL) == 0);
    CHECK(concurrent.result == 64);
    CHECK(readiness_notifications == notifications_before_write + 1);
    CHECK(registration->operations->poll(&file, POLLOUT) == POLLOUT);

    unsigned notifications_before_disconnect = readiness_notifications;
    fake_open = true;
    CHECK(usb_printer_disconnect(printer) == -EBUSY);
    CHECK(readiness_notifications == notifications_before_disconnect + 1);
    CHECK(usb_printer_devfs_lookup("lp0", NULL) == -ENOENT);
    CHECK(registration->operations->open(NULL, &file) == -ENODEV);
    CHECK(registration->operations->poll(&file, POLLOUT) == (POLLERR | POLLHUP));
    fake_open = false;
    CHECK(usb_printer_disconnect(printer) == 0 && !registration);
    CHECK(readiness_notifications == notifications_before_disconnect + 1);
    usb_printer_release(printer);
    CHECK(usb_printer_devfs_readdir(&cursor, &entry) == 0);

    struct usb_printer *unidirectional = NULL;
    struct usb_device unidirectional_device = {.operations = &usb_operations};
    CHECK(usb_printer_probe(&unidirectional_device, 4, (struct usb_endpoint){0}, out,
                            &unidirectional) == 0);
    file.node.volume_id = 0;
    CHECK(registration->operations->read(NULL, &file, received, sizeof(received)) == -EINVAL);
    CHECK(usb_printer_disconnect(unidirectional) == 0);
    usb_printer_release(unidirectional);
    puts("USB printer class write, discovery and disconnect tests passed");
    return 0;
}
