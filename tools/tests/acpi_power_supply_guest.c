/* SPDX-License-Identifier: Apache-2.0 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/netlink.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define CLASS "/sys/class/power_supply/"
#define DEVPATH "/devices/virtual/power_supply/"

static void fail(const char *operation)
{
    printf("POWER_SUPPLY_FAIL %s\n", operation);
    fflush(stdout);
    exit(1);
}

static int read_attribute(const char *name, char *buffer, size_t length)
{
    char path[128];
    snprintf(path, sizeof(path), CLASS "%s", name);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    /* Read each operation in small chunks to exercise offset handling. */
    size_t offset = 0;
    while (offset + 1 < length) {
        size_t count = length - offset - 1;
        ssize_t result = read(fd, buffer + offset, count > 7 ? 7 : count);
        if (result <= 0) {
            int error = errno;
            close(fd);
            buffer[offset] = 0;
            return result == 0 ? 0 : -error;
        }
        offset += result;
    }
    close(fd);
    buffer[offset] = 0;
    return 0;
}

static int equals(const char *name, const char *value)
{
    char text[1024];
    return read_attribute(name, text, sizeof(text)) == 0 && !strcmp(text, value);
}

static void expect_value(const char *name, const char *value)
{
    if (!equals(name, value))
        fail(name);
}

static void expect_error(const char *name, int expected)
{
    char text[16];
    if (read_attribute(name, text, sizeof(text)) != -expected)
        fail(name);
}

static void wait_value(const char *name, const char *value)
{
    const struct timespec pause = {.tv_nsec = 100000000};
    for (int i = 0; i < 160; ++i) {
        if (equals(name, value))
            return;
        nanosleep(&pause, NULL);
    }
    fail(name);
}

static int has_property(const char *message, size_t length, const char *property)
{
    size_t size = strlen(property);
    for (size_t i = 0; i < length;) {
        size_t field = strnlen(message + i, length - i);
        if (field == size && field < length - i && !memcmp(message + i, property, field))
            return 1;
        i += field + 1;
    }
    return 0;
}

static void event(int fd, const char *action, const char *device, const char *property)
{
    char expected[128];
    snprintf(expected, sizeof(expected), "%s@" DEVPATH "%s", action, device);
    struct pollfd pollfd = {.fd = fd, .events = POLLIN};
    for (unsigned i = 0; i < 32 && poll(&pollfd, 1, 16000) == 1; ++i) {
        char message[2048];
        ssize_t bytes = recv(fd, message, sizeof(message), 0);
        if (bytes > 0 && !strncmp(message, expected, (size_t)bytes) &&
            has_property(message, bytes, "SUBSYSTEM=power_supply") &&
            has_property(message, bytes, property))
            return;
    }
    fail(expected);
}

static void mark(const char *stage)
{
    printf("POWER_SUPPLY_%s\n", stage);
    fflush(stdout);
}

int main(void)
{
    if (getpid() == 1 && mount("sysfs", "/sys", "sysfs", 0, NULL) && errno != EBUSY)
        fail("mount sysfs");
    wait_value("BAT0/status", "Charging\n");
    expect_value("BAT0/type", "Battery\n");
    expect_value("BAT0/present", "1\n");
    expect_value("BAT0/energy_now", "39000000\n");
    expect_value("BAT0/power_now", "19500000\n");
    expect_value("BAT0/voltage_now", "11780000\n");
    expect_value("BAT0/capacity", "78\n");
    expect_error("BAT0/charge_now", ENOENT);
    expect_error("BAT1/type", ENOENT);
    expect_value("ACAD/type", "Mains\n");
    expect_value("ACAD/online", "1\n");
    char link[128];
    ssize_t length = readlink(CLASS "BAT0", link, sizeof(link) - 1);
    if (length < 0)
        fail("class symlink");
    link[length] = 0;
    if (strcmp(link, "../.." DEVPATH "BAT0"))
        fail("class symlink target");
    length = readlink("/sys" DEVPATH "BAT0/subsystem", link, sizeof(link) - 1);
    if (length < 0)
        fail("subsystem link");
    link[length] = 0;
    if (strcmp(link, "../../../../class/power_supply"))
        fail("subsystem link target");

    int fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
    struct sockaddr_nl address = {.nl_family = AF_NETLINK, .nl_groups = 1};
    if (fd < 0 || bind(fd, (struct sockaddr *)&address, sizeof(address)) < 0)
        fail("uevent bind");
    const char change[] = "change\n";
    int trigger = open(CLASS "BAT0/uevent", O_WRONLY | O_CLOEXEC);
    if (trigger < 0 || write(trigger, change, sizeof(change) - 1) != sizeof(change) - 1)
        fail("synthetic uevent");
    close(trigger);
    event(fd, "change", "BAT0", "SYNTH_UUID=0");
    mark("CHARGING");
    event(fd, "change", "BAT0", "POWER_SUPPLY_CAPACITY=63");
    expect_value("ACAD/online", "0\n");
    expect_value("BAT0/status", "Discharging\n");
    mark("DISCHARGING");
    event(fd, "change", "BAT0", "POWER_SUPPLY_STATUS=Full");
    expect_value("BAT0/capacity", "100\n");
    expect_value("BAT0/capacity_level", "Full\n");
    mark("FULL");
    event(fd, "remove", "BAT0", "POWER_SUPPLY_PRESENT=0");
    expect_error("BAT0/capacity", ENOENT);
    expect_value("ACAD/online", "1\n");
    mark("ABSENT");
    event(fd, "add", "BAT0", "POWER_SUPPLY_STATUS=Unknown");
    expect_error("BAT0/capacity", ENODEV);
    char values[1024];
    if (read_attribute("BAT0/uevent", values, sizeof(values)) || strstr(values, "POWER_SUPPLY_CAPACITY="))
        fail("unknown uevent capacity");
    mark("UNKNOWN");
    event(fd, "add", "BAT1", "POWER_SUPPLY_CAPACITY=20");
    expect_value("BAT1/charge_now", "400000\n");
    expect_value("BAT1/charge_full", "2000000\n");
    expect_value("BAT1/current_now", "800000\n");
    expect_value("BAT1/capacity_level", "Critical\n");
    expect_error("BAT1/energy_now", ENOENT);
    mark("TWO_PACKS");
    event(fd, "remove", "BAT1", "POWER_SUPPLY_PRESENT=0");
    expect_error("BAT1/present", ENOENT);
    expect_value("BAT0/status", "Charging\n");
    close(fd);
    mark("PASS");
    if (getpid() == 1) {
        reboot(RB_POWER_OFF);
        for (;;)
            pause();
    }
    return 0;
}
