/* Execute the real inventory parsers and namespace against hardware fixtures. */
#define TEST_REAL_INVENTORY
#include <reliefnt/graphics_service.h>
#include <reliefnt/console.h>
#include "../../arch/x86_64/cpu/cpuinfo.c"
#include "../../arch/x86_64/platform/platform.c"
#include "../../fs/sysfs/sysfs.c"
#define main proc_fixture_main
#include "procfs_directories_test.c"
#undef main
#include <stdarg.h>
#include <stdlib.h>
#include <linux/errno.h>
#include <reliefnt/blkdev.h>
#include <reliefnt/net_device.h>
#include <reliefnt/netlink.h>
#include <reliefnt/input.h>

/* This fixture supplies neither firmware ACPI tables nor configured nexthops. */
uint32_t power_acpi_resource_count(void) { return 0; }
const void *power_acpi_table(uint32_t index, char signature[4], uint32_t *instance, uint32_t *bytes)
{
    (void)index; (void)signature; (void)instance; (void)bytes;
    return NULL;
}
/** @brief Keep ACPI sleep controls outside this hardware-inventory fixture. */
int sysfs_power_walk(sys_visit visit, void *context)
{
    (void)visit; (void)context;
    return 0;
}
bool power_sysfs_key(const char *path)
{
    (void)path;
    return false;
}
int power_sysfs_read(const char *path, uint64_t offset, void *buffer, uint32_t capacity,
                      uint32_t *written)
{
    (void)path; (void)offset; (void)buffer; (void)capacity;
    *written = 0;
    return -ENOENT;
}
int power_sysfs_write(const char *path, uint64_t offset, const void *buffer, uint32_t length,
                       uint32_t *written)
{
    (void)path; (void)offset; (void)buffer; (void)length;
    *written = 0;
    return -ENOENT;
}
int power_sysfs_permissions(const char *path, struct reliefos_permissions *value)
{
    (void)path; (void)value;
    return -ENOENT;
}
void net_nexthops_remove_interface(struct net_namespace *ns, uint32_t ifindex)
{
    (void)ns; (void)ifindex;
}

static unsigned network_events;
static struct net_namespace *event_scope;
static char event_action[8], event_path[NET_IF_DEVICE_PATH_LEN], event_properties[2048];
static uint32_t event_length;
static unsigned device_events;
static char event_subsystem[16];

/** @brief Capture global device publication below the real sysfs provider. */
void netlink_uevent_device(const char *action, const char *path, const char *subsystem,
                          const char *properties, uint32_t length)
{
    assert(length <= sizeof(event_properties));
    ++device_events;
    snprintf(event_action, sizeof(event_action), "%s", action);
    snprintf(event_path, sizeof(event_path), "%s", path);
    snprintf(event_subsystem, sizeof(event_subsystem), "%s", subsystem);
    memcpy(event_properties, properties, length);
    event_length = length;
}

/** @brief Model the hardware identity copied by the real interface registry. */
void netdev_get_info(uint32_t index, struct e1000_info *out)
{
    *out = (struct e1000_info){0};
    if (index == 2)
        *out = (struct e1000_info){.present = 1, .active = 1,
            .vendor_id = 0x8086, .device_id = 0x100e, .slot = 4,
            .mac = {2, 0, 0, 0, 0, 2}};
}

int netdev_is_ready(uint32_t index) { return index == 2; }

/** @brief Record copied network events at the netlink boundary. */
void netlink_uevent_network(struct net_namespace *ns, const char *action,
                          const char *path, const char *subsystem,
                          const char *properties, uint32_t length)
{
    assert(!strcmp(subsystem, "net") && length <= sizeof(event_properties));
    ++network_events;
    event_scope = ns;
    snprintf(event_subsystem, sizeof(event_subsystem), "%s", subsystem);
    snprintf(event_action, sizeof(event_action), "%s", action);
    snprintf(event_path, sizeof(event_path), "%s", path);
    memcpy(event_properties, properties, length);
    event_length = length;
}

/** @brief IPv4 route removal and IPv6 setup are outside this inventory fixture. */
void net_ipv4_routes_remove_interface(struct net_namespace *ns, uint32_t index)
{ assert(!ns && index == 2); }

int net_ipv6_link_changed_on(struct net_namespace *ns, uint32_t index, bool up)
{ (void)ns; (void)index; (void)up; return 0; }

/** @brief Route subscribers are exercised by the dedicated real netlink fixture. */
void netlink_network_changed(struct net_namespace *ns) { (void)ns; }

static unsigned fixture_cpus=1;
static uint32_t fixture_foreground;
static uint64_t fixture_foreground_generation;

/** @brief Supply the foreground VT exposed by the fixture's display driver. */
uint32_t pty_vt_active(void)
{
    return fixture_foreground;
}

/** @brief Supply the fixture display driver's committed-switch generation. */
uint64_t pty_vt_foreground_generation(void)
{
    return fixture_foreground_generation;
}
static bool fixture_drm_present;
static bool fixture_render_present;
static bool fixture_kms_enabled;
static bool fixture_ram;
static uint32_t fixture_extra_ram;
static bool fixture_block_pci;
static bool fixture_second_pci;
static uint32_t fixture_transport=BLOCK_TRANSPORT_AHCI;
static uint8_t fixture_slot=3;
static unsigned fixture_refs;
int storage_disk_block_get(uint32_t disk,struct block_device_ref *out)
{
    if (disk && !(disk == 1 && fixture_second_pci) && !(fixture_ram && disk >= 7 && disk <= 7 + fixture_extra_ram))
        return -LINUX_ENODEV;
    out->device=(void *)(uintptr_t)(disk + 1);++fixture_refs;return 0;
}
int block_device_info(const struct block_device_ref *ref,struct block_device_info *out)
{
    assert(ref && ref->device);
    *out=(struct block_device_info){.transport=fixture_block_pci &&
                                    (uintptr_t)ref->device < 8 ? fixture_transport : 0,
                                    .bus=0,.slot=fixture_slot,.function=0,
                                    .blocks=(uintptr_t)ref->device == 1 ? 131072 : 65536,.block_size=512,
                                    .flags=BLOCK_DEVICE_SWAP_SAFE};
    return 0;
}
/** @brief Supply a nonzero registration sequence for each fixture disk. */
uint64_t block_device_sequence(const struct block_device_ref *ref)
{ assert(ref && ref->device); return (uintptr_t)ref->device + 15; }
void block_device_put(struct block_device_ref *ref)
{ assert(ref && ref->device && fixture_refs);ref->device=NULL;--fixture_refs; }
int storage_disk_next(uint32_t *cursor, uint32_t *disk_id)
{
    while (*cursor <= 7 + fixture_extra_ram) {
        uint32_t id = (*cursor)++;
        if (id == 0 || (id == 1 && fixture_second_pci) || (id >= 7 && fixture_ram)) {
            *disk_id = id;
            return 1;
        }
    }
    return 0;
}
/* The fixture supplies one major-259 disk and its GPT partition. */
uint64_t storage_block_rdev(uint32_t value)
{ return STORAGE_BLOCK_DISK_ID(value)>=7 ? block_device_make_number(1,STORAGE_BLOCK_DISK_ID(value)-7) :
    STORAGE_BLOCK_DISK_ID(value)==1 ? block_device_make_number(259,128+STORAGE_BLOCK_PARTITION(value)+1) :
    block_device_make_number(259,STORAGE_BLOCK_MINOR(value)); }
int storage_disk_block_info(uint32_t disk, int32_t part, uint64_t *start, uint64_t *count)
{
    if (disk==1 && part>=0) return -2;
    if (disk>1 || part > 0) return -2;
    *start = part < 0 ? 0 : 2048;
    *count = part < 0 ? 131072 : 32768;
    return 0;
}
/* This fixture has partition geometry but no filesystem sector contents. */
int storage_disk_block_read(uint32_t disk, int32_t part, uint64_t offset,
                           void *buffer, uint32_t length, uint32_t *got)
{
    (void)disk; (void)part; (void)offset; (void)buffer; (void)length;
    *got = 0;
    return -2;
}
/* sysfs.c is compiled as a standalone host fixture, so provide the same
 * deterministic spelling that the real storage mount module exports. */
int storage_disk_device_name(uint32_t disk, int32_t part, char *out, uint32_t capacity)
{
    int written;
    if (disk >= 7 && part == -1) {
        written = snprintf(out, capacity, "/dev/ram%u", disk - 7);
        return written < 0 || (uint32_t)written >= capacity ? -22 : 0;
    }
    if(disk==1 && part==-1 && capacity>=9){memcpy(out,"/dev/sdb",9);return 0;}
    if (!out || capacity == 0 || disk != 0 || part < -1 || part >= 128) return -2;
    written = snprintf(out, capacity, "/dev/sda%s", part < 0 ? "" : "1");
    return written < 0 || (uint32_t)written >= capacity ? -22 : 0;
}
uint32_t smp_cpu_count(void) { return fixture_cpus; }
bool smp_cpu_online(uint32_t cpu)
{
    return cpu == 0 || (fixture_cpus > 2 && cpu == 2);
}
void console_printf(const char *format, ...)
{
    (void)format;
}

void console_log(enum console_log_level level, const char *format, ...)
{
    (void)level;
    (void)format;

}
static struct framebuffer fixture_fb = {
    .available = true, .width = 1280, .height = 720, .pitch = 5120, .bpp = 32};
const struct framebuffer *framebuffer_get(void)
{
    return &fixture_fb;
}
int pci_read_device(uint8_t bus, uint8_t slot, uint8_t fn, struct pci_device *out)
{
    if (bus || (slot != 2 && slot != 3 && slot != 4) || fn)
        return -1;
    if (slot == 4) {
        *out = (struct pci_device){.slot = 4, .vendor_id = 0x8086,
            .device_id = 0x100e, .class_code = 2};
        return 0;
    }
    if (slot==3) {
        *out=(struct pci_device){.bus=bus,.slot=slot,.function=fn,
                                  .class_code=1,.subclass=6,.prog_if=1};
        return 0;
    }
    *out = (struct pci_device){.bus = bus,
                               .slot = slot,
                               .function = fn,
                               .vendor_id = 0x1234,
                               .device_id = 0x1111,
                               .class_code = 3};
    return 0;
}
uint32_t pci_config_read32(uint8_t b, uint8_t s, uint8_t f, uint8_t o)
{
    assert(!b && (s == 2 || s == 3 || s == 4) && !f);
    return o == 0x2c ? 0x11001af4 : 0;
}
int graphics_service_pci_identity(struct pci_device *out)
{
    if (!fixture_drm_present) return -LINUX_ENODEV;
    *out = (struct pci_device){.bus = 0, .slot = 2, .function = 0,
                               .vendor_id = 0x1234, .device_id = 0x1111,
                               .class_code = 3};
    return 0;
}
bool graphics_service_render_node_ready(void)
{
    return fixture_drm_present && fixture_render_present;
}
bool graphics_service_kms_scanout_active(void)
{
    return fixture_kms_enabled;
}
/** @brief Provide one virtual connector while the fixture GPU is registered. */
int graphics_service_connector_info(uint32_t index, struct graphics_connector_info *out)
{
    if (index || !fixture_drm_present)
        return -LINUX_ENODEV;
    *out = (struct graphics_connector_info){
        .connected = true, .enabled = fixture_kms_enabled, .mode_count = 1,
        .widths = {fixture_fb.width}, .heights = {fixture_fb.height},
    };
    return 0;
}
static void read_value(const char *path, char *out, size_t capacity)
{
    uint32_t total = 0, got;
    do {
        int ret = proc_read(path, total, out + total,
                            capacity - total > 7 ? 7 : capacity - total, &got);
        if (ret != 0) {
            fprintf(stderr, "proc_read failed path=%s offset=%u ret=%d\n",
                    path, total, ret);
            abort();
        }
        total += got;
    } while (got && total + 1 < capacity);
    out[total] = 0;
}
static void walk(const char *path, unsigned depth)
{
    assert(depth < 12);
    uint64_t offset = 0;
    struct reliefos_dir_entry entry;
    int ret;
    while ((ret = proc_readdir(path, &offset, &entry)) > 0) {
        char child[256], value[16384];
        struct storage_node node;
        snprintf(child, sizeof(child), "%s/%s", path, entry.name);
        assert(proc_lookup(child, &node) == 0 && node.type == entry.type);
        if (node.type == RELIEFOS_FS_TYPE_DIR)
            walk(child, depth + 1);
        else if (node.type == RELIEFOS_FS_TYPE_FILE)
            read_value(child, value, sizeof(value));
        else
            assert(proc_readlink(child, value, sizeof(value)) > 0);
    }
    assert(ret == 0);
}

/** @brief Exercise the actual sysfs VFS provider with logind-style polls. */
static void check_foreground_sysfs(void)
{
    struct storage_node node;
    assert(sysfs_lookup("/sys/devices/virtual/tty/tty0/active", &node) == -ENOENT);
    fixture_foreground = 1;
    fixture_foreground_generation = 1;

    struct vfs_mount *mount = NULL;
    struct vfs_namespace ns = {0};
    struct vfs_path root = {0}, active = {0}, canonical = {0};
    assert(!sysfs_create_vfs_mount(&mount));
    assert(!vfs_namespace_init(&ns, mount));
    vfs_mount_put(mount);
    assert(!vfs_namespace_root(&ns, &root));
    for (uint32_t vt = 0; vt <= VT_COUNT; ++vt) {
        char name[64], expected[64], data[64];
        struct vfs_path dev = {0};
        snprintf(name, sizeof(name), "class/tty/tty%u/dev", vt);
        assert(!vfs_path_lookup(&ns, &root, &root, name, VFS_LOOKUP_FOLLOW, &dev));
        uint32_t bytes;
        int length = snprintf(expected, sizeof(expected), "4:%u\n", vt);
        assert(!vfs_path_read(&dev, 0, data, sizeof(data), &bytes));
        assert(bytes == (uint32_t)length && !memcmp(data, expected, bytes));
        vfs_path_put(&dev);

        snprintf(name, sizeof(name), "dev/char/4:%u/uevent", vt);
        assert(!vfs_path_lookup(&ns, &root, &root, name, VFS_LOOKUP_FOLLOW, &dev));
        length = snprintf(expected, sizeof(expected), "MAJOR=4\nMINOR=%u\nDEVNAME=tty%u\n", vt, vt);
        assert(!vfs_path_read(&dev, 0, data, sizeof(data), &bytes));
        assert(bytes == (uint32_t)length && !memcmp(data, expected, bytes));
        vfs_path_put(&dev);
    }
    /* Use the actual sysfs provider to check shared readonly reconfiguration. */
    assert(!vfs_path_remount_options(&root, MS_RDONLY, ""));
    assert(vfs_path_mount_flags(&root) & MS_RDONLY);
    assert(vfs_path_remount_options(&root, 0, "unknown=1") == -EOPNOTSUPP);
    assert(vfs_path_mount_flags(&root) & MS_RDONLY);
    assert(!vfs_path_remount_options(&root, 0, ""));
    assert(!(vfs_path_mount_flags(&root) & MS_RDONLY));

    assert(!vfs_path_lookup(&ns, &root, &root, "class/tty/tty0/active",
                            VFS_LOOKUP_FOLLOW, &active));
    assert(!vfs_path_lookup(&ns, &root, &root, "devices/virtual/tty/tty0/active",
                            VFS_LOOKUP_FOLLOW, &canonical));
    assert(vfs_path_same_inode(&active, &canonical));
    struct reliefos_permissions mode;
    assert(!vfs_path_permissions(&active, &mode, false) && mode.mode == 0444);

    struct vfs_open_file *first = NULL, *second = NULL;
    assert(!vfs_file_open(&active, 0, &first) && first);
    assert(!vfs_file_open(&canonical, 0, &second) && second);
    char buf[8];
    uint32_t got;
    short ready;
    assert(vfs_file_poll(first, POLLPRI, true, NULL, &ready) && ready == (POLLERR | POLLPRI));
    assert(!vfs_file_read(first, 0, buf, 0, &got) && !got);
    assert(vfs_file_poll(first, 0, false, NULL, &ready) && ready == POLLERR);
    assert(!vfs_file_read(first, 0, buf, 3, &got) && got == 3 && !memcmp(buf, "tty", 3));
    assert(vfs_file_poll(first, POLLIN, false, NULL, &ready) && ready == POLLIN);
    assert(vfs_file_poll(second, 0, false, NULL, &ready) && ready == POLLERR);

    fixture_foreground = 2;
    ++fixture_foreground_generation;
    assert(vfs_file_poll(first, 0, true, NULL, &ready) && ready == POLLERR);
    assert(!vfs_file_read(first, 3, buf, sizeof(buf), &got) && got == 2 && !memcmp(buf, "1\n", 2));
    assert(vfs_file_poll(first, 0, false, NULL, &ready) && ready == POLLERR);
    assert(!vfs_file_read(first, 0, buf, sizeof(buf), &got) && got == 5 && !memcmp(buf, "tty2\n", 5));
    assert(vfs_file_poll(first, 0, false, NULL, &ready) && !ready);
    assert(vfs_file_poll(second, POLLPRI, false, NULL, &ready) && ready == (POLLERR | POLLPRI));

    /* Switching away and back without a poll must not hide the update. */
    fixture_foreground = 3;
    ++fixture_foreground_generation;
    fixture_foreground = 2;
    ++fixture_foreground_generation;
    assert(vfs_file_poll(first, 0, false, NULL, &ready) && ready == POLLERR);
    assert(!vfs_file_read(first, 0, buf, sizeof(buf), &got) && got == 5 && !memcmp(buf, "tty2\n", 5));
    assert(vfs_file_poll(first, 0, false, NULL, &ready) && !ready);
    assert(vfs_file_poll(second, 0, false, NULL, &ready) && ready == POLLERR);

    vfs_file_close(second);
    vfs_file_close(first);
    vfs_path_put(&canonical);
    vfs_path_put(&active);
    vfs_path_put(&root);
    assert(!vfs_namespace_destroy(&ns));
    puts("PASS sysfs foreground VT: class alias, per-open reads and zero-mask notifications");
}

/** @brief Resolve a block identity from its rdev and classify its subsystem. */
static void check_block_subsystem(const char *device, const char *expected)
{
    struct vfs_mount *mount = NULL;
    struct vfs_namespace ns = {0};
    struct vfs_path root = {0}, block = {0}, actual = {0}, class = {0};
    assert(!sysfs_create_vfs_mount(&mount));
    assert(!vfs_namespace_init(&ns, mount));
    vfs_mount_put(mount);
    assert(!vfs_namespace_root(&ns, &root));
    assert(!vfs_path_lookup(&ns, &root, &root, device, VFS_LOOKUP_FOLLOW, &block));
    char canonical[RELIEFOS_FS_PATH_LEN];
    assert(!vfs_path_backend_name(&block, canonical, sizeof(canonical)));
    assert(!strcmp(canonical, expected));
    assert(!vfs_path_lookup(&ns, &root, &block, "subsystem", VFS_LOOKUP_FOLLOW, &actual));
    assert(!vfs_path_lookup(&ns, &root, &root, "class/block", VFS_LOOKUP_FOLLOW, &class));
    assert(vfs_path_same_inode(&actual, &class));
    vfs_path_put(&class);
    vfs_path_put(&actual);
    vfs_path_put(&block);
    vfs_path_put(&root);
    assert(!vfs_namespace_destroy(&ns));
}

/** @brief Exercise systemd 263 triggers through live VFS controls with atomic failure.
 * @param control Writable generated uevent inode. @param native Expected native properties.
 * @param length Native property bytes. @param scope Expected network scope, or global delivery.
 */
static void check_synthetic_uevents(struct vfs_path *control, const char *native,
                                    uint32_t length, struct net_namespace *scope)
{
    const char uuid[] = "12345678-1234-ABCD-1234-123456789abc";
    const char trigger[] = "add 12345678-1234-ABCD-1234-123456789abc PID=144 PIDFDID=32 "
        "InvocationID=1234567890abcdef1234567890abcdef Comm=udevadm "
        "TimestampRealtime=1798236818000000 TimestampMonotonic=133350359 TimestampBoottime=133350359";
    const char synthetic[] = "SYNTH_UUID=12345678-1234-ABCD-1234-123456789abc\0"
        "SYNTH_ARG_PID=144\0SYNTH_ARG_PIDFDID=32\0"
        "SYNTH_ARG_InvocationID=1234567890abcdef1234567890abcdef\0SYNTH_ARG_Comm=udevadm\0"
        "SYNTH_ARG_TimestampRealtime=1798236818000000\0SYNTH_ARG_TimestampMonotonic=133350359\0"
        "SYNTH_ARG_TimestampBoottime=133350359\0";
    unsigned events = network_events + device_events;
    uint32_t written = 0;
    for (unsigned ending = 0; ending < 3; ++ending) {
        char input[sizeof(trigger)];
        memcpy(input, trigger, sizeof(trigger));
        uint32_t size = sizeof(trigger) - 1;
        if (ending) input[size++] = ending == 1 ? '\n' : '\0';
        assert(!vfs_path_write(control, 0, input, size, &written) && written == size);
        assert(network_events + device_events == ++events && !strcmp(event_action, "add"));
        if (scope) assert(event_scope == scope && !strcmp(event_subsystem, "net"));
        assert(event_length == length + sizeof(synthetic) - 1);
        assert(!memcmp(event_properties, native, length));
        assert(!memcmp(event_properties + length, synthetic, sizeof(synthetic) - 1));
    }
    const char *invalid[] = {
        "", " ", "PID=1", "add ", "add 123", "add PID=1",
        "add 12345678-1234-ABCD-1234-123456789abz PID=1",
        "add 12345678-1234-ABCD-1234-123456789abcPID=1",
        "add 12345678-1234-ABCD-1234-123456789abc ",
        "add 12345678-1234-ABCD-1234-123456789abc  PID=1",
        "add 12345678-1234-ABCD-1234-123456789abc PID",
        "add 12345678-1234-ABCD-1234-123456789abc =1",
        "add 12345678-1234-ABCD-1234-123456789abc PID=",
        "add 12345678-1234-ABCD-1234-123456789abc PID=1 ",
        "add 12345678-1234-ABCD-1234-123456789abc PID=1 BAD=x_y",
        "add 12345678-1234-ABCD-1234-123456789abc P_ID=1",
        "add 12345678-1234-ABCD-1234-123456789abc PID=1=2",
        "add 12345678-1234-ABCD-1234-123456789abc PID=1\tComm=udevadm",
    };
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        assert(vfs_path_write(control, 0, invalid[i], strlen(invalid[i]), &written) == -EINVAL);
        assert(!written && network_events + device_events == events);
    }
    char input[2304];
    int prefix = snprintf(input, sizeof(input), "add %s VALUE=", uuid);
    memset(input + prefix, 'a', sizeof(input) - prefix);
    assert(vfs_path_write(control, 0, input, sizeof(input), &written) == -EINVAL);
    assert(!written && network_events + device_events == events);
    unsigned native_variables = 0;
    for (uint32_t i = 0; i < length; ++i)
        if (!native[i]) ++native_variables;
    prefix = snprintf(input, sizeof(input), "add %s", uuid);
    /* 63 properties include four envelope fields and SYNTH_UUID. */
    for (unsigned i = native_variables; i < 58; ++i) {
        memcpy(input + prefix, " K=V", 4);
        prefix += 4;
    }
    assert(!vfs_path_write(control, 0, input, prefix, &written) && written == (uint32_t)prefix);
    assert(network_events + device_events == ++events);
    memcpy(input + prefix, " K=V", 4);
    assert(vfs_path_write(control, 0, input, prefix + 4, &written) == -E2BIG);
    assert(!written && network_events + device_events == events);
    prefix = snprintf(input, sizeof(input), "add %s", uuid);
    for (unsigned i = 0; i < 63; ++i) {
        memcpy(input + prefix, " K=V", 4);
        prefix += 4;
    }
    assert(vfs_path_write(control, 0, input, prefix, &written) == -EINVAL);
    assert(!written && network_events + device_events == events);
    assert(vfs_path_write(control, 0, input, prefix - 4, &written) == -E2BIG);
    assert(!written && network_events + device_events == events);
    input[10] = 0;
    assert(vfs_path_write(control, 0, input, prefix, &written) == -EINVAL);
    assert(!written && network_events + device_events == events);
}

/** @brief Exercise retained network views through the real sysfs VFS provider. */
static void check_network_sysfs(void)
{
    unsigned baseline = proc_allocations;
    struct net_namespace *net = NULL;
    assert(!net_namespace_create(NULL, &net));
    assert(net->references == 1);
    /* Every failed mount allocation must release its captured network. */
    bool mounted = false;
    for (int budget = 0; budget < 32; ++budget) {
        unsigned allocated = proc_allocations;
        struct vfs_mount *attempt = NULL;
        proc_allocation_budget = budget;
        int rc = sysfs_create_vfs_mount_in_net(net, &attempt);
        proc_allocation_budget = -1;
        if (!rc) {
            vfs_mount_put(attempt);
            mounted = true;
        } else {
            assert(rc == -ENOMEM && !attempt);
        }
        assert(net->references == 1 && proc_allocations == allocated);
        if (mounted) break;
    }
    assert(mounted);
    assert(!net_interface_register(2));
    struct vfs_mount *mount = NULL;
    struct vfs_namespace initial = {0}, isolated = {0};
    struct vfs_path root = {0}, other = {0}, alias = {0}, canonical = {0};
    struct vfs_path lo = {0}, event = {0}, stale = {0}, device = {0}, pci = {0};
    assert(!sysfs_create_vfs_mount_in_net(NULL, &mount));
    assert(!vfs_namespace_init(&initial, mount));
    vfs_mount_put(mount);
    assert(!vfs_namespace_root(&initial, &root));
    assert(!sysfs_create_vfs_mount_in_net(net, &mount));
    assert(net->references == 2);
    assert(!vfs_namespace_init(&isolated, mount));
    vfs_mount_put(mount);
    assert(!vfs_namespace_root(&isolated, &other));
    unsigned failed = 0, passed = 0;
    for (int budget = 0; budget < 64; ++budget) {
        struct vfs_path attempt = {0};
        proc_allocation_budget = budget;
        int rc = vfs_path_lookup(&isolated, &other, &other,
                                 "class/net/lo/ifindex", VFS_LOOKUP_FOLLOW, &attempt);
        proc_allocation_budget = -1;
        if (rc) {
            assert(rc == -ENOMEM && !attempt.mount);
            ++failed;
        } else {
            vfs_path_put(&attempt);
            ++passed;
        }
        assert(net->references == 2);
    }
    assert(failed && passed);
    assert(!vfs_path_lookup(&initial, &root, &root, "class/net/eth0",
                            VFS_LOOKUP_FOLLOW, &alias));
    assert(!vfs_path_lookup(&initial, &root, &root,
        "devices/pci0000:00/0000:00:04.0/net/eth0", VFS_LOOKUP_FOLLOW, &canonical));
    assert(vfs_path_same_inode(&alias, &canonical));
    assert(!vfs_path_lookup(&initial, &root, &canonical, "device", VFS_LOOKUP_FOLLOW, &device));
    assert(!vfs_path_lookup(&initial, &root, &root, "devices/pci0000:00/0000:00:04.0",
                            VFS_LOOKUP_FOLLOW, &pci));
    assert(vfs_path_same_inode(&device, &pci));
    assert(!vfs_path_lookup(&isolated, &other, &other, "class/net/lo/flags",
                            VFS_LOOKUP_FOLLOW, &lo));
    char value[128];
    uint32_t got = 0, written = 0;
    assert(!vfs_path_read(&lo, 0, value, sizeof(value), &got));
    assert(got == 7 && !memcmp(value, "0x0008\n", 7));
    struct vfs_path missing = {0};
    assert(vfs_path_lookup(&isolated, &other, &other, "class/net/eth0",
                           VFS_LOOKUP_FOLLOW, &missing) == -ENOENT);
    current.net_ns = net;
    struct storage_node node;
    assert(sysfs_lookup("/sys/class/net/eth0", &node) == -ENOENT);
    assert(vfs_path_read(&canonical, 0, value, sizeof(value), &got) == -EISDIR);
    assert(!vfs_path_lookup(&initial, &root, &canonical, "ifindex", VFS_LOOKUP_FOLLOW, &stale));
    assert(!vfs_path_read(&stale, 0, value, sizeof(value), &got));
    assert(got == 2 && !memcmp(value, "2\n", 2));
    current.net_ns = NULL;
    assert(!vfs_path_lookup(&isolated, &other, &other, "class/net/lo/uevent",
                            VFS_LOOKUP_FOLLOW, &event));
    struct reliefos_permissions mode;
    assert(!vfs_path_permissions(&event, &mode, false) && mode.mode == 0644);
    uint32_t saved_fsuid = current.fsuid;
    current.fsuid = 1000;
    assert(fs_permissions_check_path(&current, &event, FS_ACCESS_WRITE, false) == -EACCES);
    assert(!network_events);
    current.fsuid = 0;
    assert(!fs_permissions_check_path(&current, &event, FS_ACCESS_WRITE, false));
    assert(!vfs_path_write(&event, 0, "add\n", 4, &written) && written == 4);
    assert(network_events == 1 && event_scope == net && !strcmp(event_action, "add"));
    assert(!strcmp(event_path, "/devices/virtual/net/lo"));
    const char expected[] = "INTERFACE=lo\0IFINDEX=1\0SYNTH_UUID=0\0";
    assert(event_length == sizeof(expected) - 1 && !memcmp(event_properties, expected, event_length));
    const char trigger[] = "change 12345678-1234-ABCD-1234-123456789abc\n";
    assert(!vfs_path_write(&event, 0, trigger, sizeof(trigger) - 1, &written));
    assert(network_events == 2 && !strcmp(event_action, "change"));
    const char uuid_properties[] = "INTERFACE=lo\0IFINDEX=1\0SYNTH_UUID=12345678-1234-ABCD-1234-123456789abc\0";
    assert(event_length == sizeof(uuid_properties) - 1 &&
           !memcmp(event_properties, uuid_properties, event_length));
    const char *invalid[] = {"bad", "add broken", "add\0x", "change 12345678-1234-ABCD-1234-123456789abz"};
    const uint32_t lengths[] = {3, 10, 5, 43};
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        assert(vfs_path_write(&event, 0, invalid[i], lengths[i], &written) == -EINVAL && !written);
        assert(network_events == 2);
    }
    const char native[] = "INTERFACE=lo\0IFINDEX=1\0";
    check_synthetic_uevents(&event, native, sizeof(native) - 1, net);
    unsigned events = network_events;
    assert(!vfs_path_remount_options(&other, MS_RDONLY, ""));
    assert(vfs_path_write(&event, 0, "add", 3, &written) == -EROFS && !written);
    current.fsuid = saved_fsuid;
    assert(!net_interface_rename(NULL, 2, "enp0s3"));
    assert(network_events == events + 1 && !event_scope && !strcmp(event_action, "move"));
    assert(!strcmp(event_path, "/devices/pci0000:00/0000:00:04.0/net/enp0s3"));
    const char renamed[] = "INTERFACE=enp0s3\0IFINDEX=2\0"
        "DEVPATH_OLD=/devices/pci0000:00/0000:00:04.0/net/eth0\0";
    assert(event_length == sizeof(renamed) - 1 && !memcmp(event_properties, renamed, event_length));
    assert(vfs_path_lookup(&initial, &root, &root, "class/net/eth0",
                           VFS_LOOKUP_FOLLOW, &missing) == -ENOENT);
    struct vfs_path renamed_type = {0};
    assert(!vfs_path_lookup(&initial, &root, &root, "class/net/enp0s3/name_assign_type",
                            VFS_LOOKUP_FOLLOW, &renamed_type));
    assert(!vfs_path_read(&renamed_type, 0, value, sizeof(value), &got));
    assert(got == 2 && !memcmp(value, "4\n", 2));
    vfs_path_put(&renamed_type);
    net_interface_remove(2);
    assert(vfs_path_read(&stale, 0, value, sizeof(value), &got) == -ENOENT);
    struct vfs_open_file *opened = NULL;
    assert(vfs_file_open(&stale, 0, &opened) == -ENOENT && !opened);
    vfs_path_put(&pci);
    vfs_path_put(&device);
    vfs_path_put(&stale);
    vfs_path_put(&event);
    vfs_path_put(&lo);
    vfs_path_put(&canonical);
    vfs_path_put(&alias);
    vfs_path_put(&other);
    vfs_path_put(&root);
    assert(!vfs_namespace_destroy(&isolated));
    assert(!vfs_namespace_destroy(&initial));
    assert(net->references == 1);
    net_namespace_put(net);
    assert(proc_allocations == baseline);
    puts("PASS sysfs network alias, PCI identity, retained scope, uevents, removal and OOM cleanup");
}

/** @brief Trigger real generated device controls with atomic input validation. */
static void check_device_uevent(const char *path, const char *subsystem,
                                const char *properties, uint32_t length)
{
    unsigned baseline = proc_allocations, events = device_events;
    struct vfs_mount *mount = NULL;
    struct vfs_namespace ns = {0};
    struct vfs_path root = {0}, control = {0};
    assert(!sysfs_create_vfs_mount(&mount));
    assert(!vfs_namespace_init(&ns, mount));
    vfs_mount_put(mount);
    assert(!vfs_namespace_root(&ns, &root));
    assert(!vfs_path_lookup(&ns, &root, &root, path, VFS_LOOKUP_FOLLOW, &control));
    assert(!vfs_path_truncate(&control, 0));
    assert(vfs_path_truncate(&control, 1) == -EINVAL);
    struct reliefos_permissions mode;
    assert(!vfs_path_permissions(&control, &mode, false));
    assert(mode.mode == 0644 && !mode.uid && !mode.gid);
    uint32_t saved_fsuid = current.fsuid;
    current.fsuid = 1000;
    assert(fs_permissions_check_path(&current, &control, FS_ACCESS_WRITE, false) == -EACCES);
    current.fsuid = 0;
    assert(!fs_permissions_check_path(&current, &control, FS_ACCESS_WRITE, false));
    uint32_t written = 0;
    assert(!vfs_path_write(&control, 0, "add\n", 4, &written) && written == 4);
    assert(!vfs_path_sync_after_write(&control, false));
    assert(device_events == ++events && !strcmp(event_action, "add"));
    assert(!strcmp(event_subsystem, subsystem));
    char canonical[RELIEFOS_FS_PATH_LEN];
    assert(!vfs_path_backend_name(&control, canonical, sizeof(canonical)));
    canonical[strlen(canonical) - strlen("/uevent")] = 0;
    assert(!strcmp(event_path, canonical));
    assert(event_length == length + sizeof("SYNTH_UUID=0"));
    assert(!memcmp(event_properties, properties, length));
    assert(!memcmp(event_properties + length, "SYNTH_UUID=0", sizeof("SYNTH_UUID=0")));
    const char trigger[] = "change 12345678-1234-ABCD-1234-123456789abc\n";
    assert(!vfs_path_write(&control, 19, trigger, sizeof(trigger) - 1, &written));
    assert(device_events == ++events && !strcmp(event_action, "change"));
    const char uuid[] = "SYNTH_UUID=12345678-1234-ABCD-1234-123456789abc";
    assert(event_length == length + sizeof(uuid));
    assert(!memcmp(event_properties + length, uuid, sizeof(uuid)));
    const char *invalid[] = {"", "bad", "add broken", "add\0x"};
    const uint32_t sizes[] = {0, 3, 10, 5};
    for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        assert(vfs_path_write(&control, 0, invalid[i], sizes[i], &written) == -EINVAL);
        assert(!written && device_events == events);
    }
    check_synthetic_uevents(&control, properties, length, NULL);
    events = device_events;
    assert(!vfs_path_remount_options(&root, MS_RDONLY, ""));
    assert(vfs_path_write(&control, 0, "add", 3, &written) == -EROFS && !written);
    assert(vfs_path_truncate(&control, 0) == -EROFS);
    assert(device_events == events);
    current.fsuid = saved_fsuid;
    vfs_path_put(&control);
    vfs_path_put(&root);
    assert(!vfs_namespace_destroy(&ns));
    assert(proc_allocations == baseline);
}

/** @brief Match evdev sysfs discovery and coldplug data to the real input inventory. */
static void check_input_inventory(void)
{
    char value[128];
    struct storage_node node;
    assert(sysfs_lookup("/sys/dev/char/13:64", &node) == -ENOENT);
    input_init();
    assert(!sysfs_lookup("/sys/class/input", &node) && node.type == RELIEFOS_FS_TYPE_DIR);
    const uint32_t kinds[] = {
        STORAGE_DEV_KIND_KEYBOARD, STORAGE_DEV_KIND_MOUSE, STORAGE_DEV_KIND_MOUSE_ABSOLUTE,
    };
    for (unsigned int i = 0; i < sizeof(kinds) / sizeof(kinds[0]); ++i) {
        char path[RELIEFOS_FS_PATH_LEN], link[128], expected[128];
        snprintf(expected, sizeof(expected), "../../devices/virtual/input/input%u/event%u", i, i);
        snprintf(path, sizeof(path), "/sys/class/input/event%u", i);
        int n = sysfs_readlink(path, link, sizeof(link));
        assert(n == (int)strlen(expected) && !memcmp(link, expected, n));
        snprintf(path, sizeof(path), "/sys/dev/char/13:%u", 64 + i);
        assert(sysfs_readlink(path, link, sizeof(link)) == n && !memcmp(link, expected, n));
        snprintf(path, sizeof(path), "/sys/devices/virtual/input/input%u/name", i);
        read_value(path, value, sizeof(value));
        snprintf(expected, sizeof(expected), "%s\n", input_evdev_identity(kinds[i])->name);
        assert(!strcmp(value, expected));
        snprintf(path, sizeof(path), "/sys/devices/virtual/input/input%u/capabilities/ev", i);
        read_value(path, value, sizeof(value));
        unsigned long ev;
        input_evdev_capabilities(kinds[i], 0, &ev, sizeof(ev));
        snprintf(expected, sizeof(expected), "%lx\n", ev);
        assert(!strcmp(value, expected));
    }
    read_value("/sys/devices/virtual/input/input1/capabilities/key", value, sizeof(value));
    assert(!strcmp(value, "70000 0 0 0 0\n"));
    read_value("/sys/devices/virtual/input/input2/capabilities/abs", value, sizeof(value));
    assert(!strcmp(value, "3\n"));
    assert(sysfs_lookup("/sys/dev/char/13:67", &node) == -ENOENT);
    const char event_properties[] = "MAJOR=13\0MINOR=64\0DEVNAME=input/event0\0";
    check_device_uevent("class/input/event0/uevent", "input",
                        event_properties, sizeof(event_properties) - 1);
    puts("PASS evdev sysfs identity, capabilities and coldplug controls");
}

int main(void)
{
    check_input_inventory();
    cpu_inventory_capture(0);
    check_foreground_sysfs();
    check_network_sysfs();
    char value[16384];
    struct storage_node node;
    assert(!sysfs_lookup("/sys/class/net", &node) && node.type == RELIEFOS_FS_TYPE_DIR);
    read_value("/sys/devices/virtual/net/lo/ifindex", value, sizeof(value));
    assert(!strcmp(value, "1\n"));
    assert(proc_lookup("/sys/dev/block", &node) == 0 && node.type == RELIEFOS_FS_TYPE_DIR);
    read_value("/sys/devices/virtual/block/sda/dev", value, sizeof(value));
    assert(!strcmp(value, "259:0\n"));
    assert(sysfs_lookup("/sys/devices/virtual/block/sda/fs_type", &node) == -ENOENT);
    read_value("/sys/devices/virtual/block/sda/sda1/partition", value, sizeof(value));
    assert(!strcmp(value, "1\n"));
    read_value("/sys/devices/virtual/block/sda/sda1/size", value, sizeof(value));
    assert(!strcmp(value, "32768\n"));
    read_value("/sys/devices/virtual/block/sda/uevent", value, sizeof(value));
    assert(!strcmp(value, "MAJOR=259\nMINOR=0\nDEVNAME=sda\nDEVTYPE=disk\nDISKSEQ=16\n"));
    const char disk_properties[] = "MAJOR=259\0MINOR=0\0DEVNAME=sda\0DEVTYPE=disk\0DISKSEQ=16\0";
    check_device_uevent("class/block/sda/uevent", "block", disk_properties, sizeof(disk_properties) - 1);
    assert(proc_readlink("/sys/dev/block/259:1", value, sizeof(value)) > 0);
    check_block_subsystem("dev/block/259:0", "/devices/virtual/block/sda");
    check_block_subsystem("dev/block/259:1", "/devices/virtual/block/sda/sda1");
    fixture_block_pci=true;
    read_value("/sys/devices/pci0000:00/0000:00:03.0/block/sda/dev",value,sizeof(value));
    assert(!strcmp(value,"259:0\n"));
    read_value("/sys/devices/pci0000:00/0000:00:03.0/block/sda/sda1/partition",value,sizeof(value));
    assert(!strcmp(value,"1\n"));
    const char *block_target="../../devices/pci0000:00/0000:00:03.0/block/sda";
    int block_len=proc_readlink("/sys/class/block/sda",value,sizeof(value));
    assert(block_len==(int)strlen(block_target));value[block_len]=0;
    assert(!strcmp(value,block_target));
    block_len=proc_readlink("/sys/dev/block/259:0",value,sizeof(value));
    assert(block_len==(int)strlen(block_target));value[block_len]=0;
    assert(!strcmp(value,block_target));
    check_block_subsystem("dev/block/259:0", "/devices/pci0000:00/0000:00:03.0/block/sda");
    check_block_subsystem("dev/block/259:1", "/devices/pci0000:00/0000:00:03.0/block/sda/sda1");
    puts("PASS block sysfs subsystem: rdev lookup and device-relative class resolution");
    fixture_second_pci=true;
    read_value("/sys/devices/pci0000:00/0000:00:03.0/block/sdb/dev",value,sizeof(value));
    assert(!strcmp(value,"259:128\n") && !fixture_refs);
    fixture_second_pci=false;
    fixture_slot=2;
    read_value("/sys/devices/virtual/block/sda/dev",value,sizeof(value));
    fixture_slot=9;
    read_value("/sys/devices/virtual/block/sda/dev",value,sizeof(value));
    fixture_slot=3;fixture_transport=BLOCK_TRANSPORT_NVME;
    read_value("/sys/devices/virtual/block/sda/dev",value,sizeof(value));
    assert(!fixture_refs);
    fixture_transport=BLOCK_TRANSPORT_AHCI;
    fixture_block_pci=false;
    read_value("/proc/sys/kernel/ostype", value, sizeof(value));
    assert(!strcmp(value, "ReliefNT\n"));
    /* Release interfaces must match the system-info record, including suffixes. */
    read_value("/proc/sys/kernel/osrelease", value, sizeof(value));
    assert(!strcmp(value, "9.8.7-0123\n"));
    read_value("/proc/sys/kernel/version", value, sizeof(value));
    assert(!strcmp(value, "2026-09-11 01:02:03\n"));
    read_value("/proc/version", value, sizeof(value));
    assert(!strcmp(value, "ReliefNT version 9.8.7-0123 (2026-09-11 01:02:03)\n"));
    read_value("/proc/cpuinfo", value, sizeof(value));
    assert(strstr(value, "processor\t: 0\n") && strstr(value, "model name\t:") &&
           strstr(value, "cpu cores\t: 1\n"));
    assert(proc_lookup("/proc/self/comm", &node) == 0);
    read_value("/proc/self/comm", value, sizeof(value));
    assert(!strcmp(value, "test\n"));
    read_value("/proc/self/stat", value, sizeof(value));
    assert(strstr(value, "42 (test) R 0 0 0 0 -1 "));
    char *fields = strrchr(value, ')') + 4;
    unsigned count = 0;
    for (char *part = strtok(fields, " \n"); part; part = strtok(NULL, " \n"))
        ++count;
    assert(count == 49); /* fields 4..52 */
    const char argv[] = "fastfetch\0--format\0json\0";
    memcpy(argument_pages + 4091, argv, sizeof(argv) - 1);
    current.as.cr3 = 4096;
    sched_task_mm(&current)->arg_start = 0x400ffb;
    sched_task_mm(&current)->arg_end = sched_task_mm(&current)->arg_start + sizeof(argv) - 1;
    uint32_t got;
    assert(proc_read("/proc/self/cmdline", 0, value, sizeof(value), &got) == 0 &&
           got == sizeof(argv) - 1 && !memcmp(value, argv, got));
    argument_pages[4091] = 'F';
    assert(proc_read("/proc/self/cmdline", 0, value, 3, &got) == 0 && got == 3 &&
           !memcmp(value, "Fas", 3));
    assert(proc_read("/proc/self/cmdline", 5, value, 9, &got) == 0 && got == 9 &&
           !memcmp(value, argv + 5, 9));
    uint8_t table[80] = {1, 27, 0, 0, 1, 2, 3, 4};
    for (unsigned i = 0; i < 16; ++i)
        table[8 + i] = i + 1;
    const char strings[] = "Vendor\0Product\0Version\0Serial\0\0";
    memcpy(table + 27, strings, sizeof(strings));
    assert(parse_smbios_table((uintptr_t)table, 27 + sizeof(strings), true) == 0);
    read_value("/sys/devices/virtual/dmi/id/product_name", value, sizeof(value));
    assert(!strcmp(value, "Product\n"));
    read_value("/sys/devices/virtual/dmi/id/product_uuid", value, sizeof(value));
    assert(!strcmp(value, "04030201-0605-0807-090a-0b0c0d0e0f10\n"));
    uint8_t broken[] = {1, 4, 0, 0, 'x'};
    assert(parse_smbios_table((uintptr_t)broken, sizeof(broken), true) < 0);
    assert(proc_lookup("/sys/devices/virtual/dmi/id/board_name", &node) == -2);
    read_value("/sys/devices/system/cpu/online", value, sizeof(value));
    assert(!strcmp(value, "0\n"));
    read_value("/sys/devices/pci0000:00/0000:00:02.0/modalias", value, sizeof(value));
    assert(!strcmp(value, "pci:v00001234d00001111sv00001AF4sd00001100bc03sc00i00\n"));
    read_value("/sys/devices/pci0000:00/0000:00:02.0/uevent", value, sizeof(value));
    assert(strstr(value, "PCI_SUBSYS_ID=1AF4:1100\n"));
    assert(strstr(value,"MODALIAS=pci:v00001234d00001111sv00001AF4sd00001100bc03sc00i00\n"));
    const char pci_properties[] = "PCI_CLASS=030000\0PCI_ID=1234:1111\0"
        "PCI_SUBSYS_ID=1AF4:1100\0PCI_SLOT_NAME=0000:00:02.0\0"
        "MODALIAS=pci:v00001234d00001111sv00001AF4sd00001100bc03sc00i00\0";
    check_device_uevent("bus/pci/devices/0000:00:02.0/uevent", "pci",
                        pci_properties, sizeof(pci_properties) - 1);
    assert(proc_lookup("/sys/class/drm/card0", &node) == -2);
    read_value("/sys/devices/virtual/graphics/fb0/virtual_size", value, sizeof(value));
    read_value("/sys/devices/virtual/graphics/fb0/dev", value, sizeof(value));
    assert(!strcmp(value, "29:0\n"));
    read_value("/sys/devices/virtual/graphics/fb0/uevent", value, sizeof(value));
    assert(!strcmp(value, "MAJOR=29\nMINOR=0\nDEVNAME=fb0\n"));
    const char framebuffer_properties[] = "MAJOR=29\0MINOR=0\0DEVNAME=fb0\0";
    check_device_uevent("class/graphics/fb0/uevent", "graphics",
                        framebuffer_properties, sizeof(framebuffer_properties) - 1);
    int framebuffer_link = proc_readlink("/sys/dev/char/29:0", value, sizeof(value));
    const char *framebuffer_target = "../../devices/virtual/graphics/fb0";
    assert(framebuffer_link == (int)strlen(framebuffer_target));
    assert(!memcmp(value, framebuffer_target, (size_t)framebuffer_link));
    read_value("/sys/devices/virtual/graphics/fb0/virtual_size", value, sizeof(value));
    assert(!strcmp(value, "1280,720\n"));
    fixture_fb.width = 1920;
    fixture_fb.height = 1080;
    read_value("/sys/devices/virtual/graphics/fb0/virtual_size", value, sizeof(value));
    assert(!strcmp(value, "1920,1080\n"));
    /* A real DRM card is associated with its enumerated PCI function. The
     * PCI subsystem link is required by pinned libdrm's drmGetDevice2(). */
    fixture_drm_present = true;
    fixture_render_present = false;
    assert(proc_lookup("/sys/class/drm/card0", &node) == 0);
    assert(proc_lookup("/sys/class/drm/renderD128", &node) == -2);
    int subsystem_length = proc_readlink(
        "/sys/devices/pci0000:00/0000:00:02.0/subsystem", value, sizeof(value));
    assert(subsystem_length == (int)strlen("../../../bus/pci"));
    value[subsystem_length] = 0;
    assert(!strcmp(value, "../../../bus/pci"));
    assert(proc_lookup("/sys/bus/pci", &node) == 0 &&
           node.type == RELIEFOS_FS_TYPE_DIR);
    assert(proc_lookup("/sys/class/drm/card0-Virtual-1", &node) == 0 &&
           node.type == RELIEFOS_FS_TYPE_SYMLINK);
    assert(proc_lookup("/sys/devices/pci0000:00/0000:00:02.0/drm/card0/card0-Unknown-1",
                       &node) == -2);
    read_value("/sys/devices/pci0000:00/0000:00:02.0/drm/card0/card0-Virtual-1/status",
               value, sizeof(value));
    assert(!strcmp(value, "connected\n"));
    read_value("/sys/devices/pci0000:00/0000:00:02.0/drm/card0/card0-Virtual-1/modes",
               value, sizeof(value));
    assert(!strcmp(value, "1920x1080\n"));
    read_value("/sys/devices/pci0000:00/0000:00:02.0/drm/card0/card0-Virtual-1/enabled",
               value, sizeof(value));
    assert(!strcmp(value, "disabled\n"));
    fixture_kms_enabled = true;
    read_value("/sys/devices/pci0000:00/0000:00:02.0/drm/card0/card0-Virtual-1/enabled",
               value, sizeof(value));
    assert(!strcmp(value, "enabled\n"));
    fixture_kms_enabled = false;
    fixture_fb.width = 1920;
    fixture_fb.height = 1080;
    read_value("/sys/devices/pci0000:00/0000:00:02.0/drm/card0/card0-Virtual-1/modes",
               value, sizeof(value));
    assert(!strcmp(value, "1920x1080\n"));

    /* Render inventory exists only with the real 3D readiness predicate and
     * shares card0's PCI function without impersonating the primary node. */
    fixture_render_present = true;
    assert(proc_lookup("/sys/devices/pci0000:00/0000:00:02.0/drm/renderD128",
                       &node) == 0 && node.type == RELIEFOS_FS_TYPE_DIR);
    read_value("/sys/devices/pci0000:00/0000:00:02.0/drm/renderD128/dev",
               value, sizeof(value));
    assert(!strcmp(value, "226:128\n"));
    read_value("/sys/devices/pci0000:00/0000:00:02.0/drm/renderD128/uevent",
               value, sizeof(value));
    assert(!strcmp(value,
                   "MAJOR=226\nMINOR=128\nDEVNAME=dri/renderD128\n"
                   "DEVTYPE=drm_minor\n"));
    const char *render_target =
        "../../devices/pci0000:00/0000:00:02.0/drm/renderD128";
    assert(proc_readlink("/sys/class/drm/renderD128", value,
                         sizeof(value)) == (int)strlen(render_target));
    value[strlen(render_target)] = 0;
    assert(!strcmp(value, render_target));
    assert(proc_readlink("/sys/dev/char/226:128", value,
                         sizeof(value)) == (int)strlen(render_target));
    value[strlen(render_target)] = 0;
    assert(!strcmp(value, render_target));
    assert(proc_readlink(
               "/sys/devices/pci0000:00/0000:00:02.0/drm/renderD128/device",
               value, sizeof(value)) == (int)strlen("../.."));
    value[strlen("../..")]=0;
    assert(!strcmp(value, "../.."));
    const char card_properties[] = "MAJOR=226\0MINOR=0\0DEVNAME=dri/card0\0DEVTYPE=drm_minor\0";
    check_device_uevent("class/drm/card0/uevent", "drm", card_properties, sizeof(card_properties) - 1);
    const char render_properties[] = "MAJOR=226\0MINOR=128\0DEVNAME=dri/renderD128\0DEVTYPE=drm_minor\0";
    check_device_uevent("class/drm/renderD128/uevent", "drm", render_properties, sizeof(render_properties) - 1);
    puts("PASS sysfs block, PCI and DRM coldplug: actions, properties, UUID, permissions and readonly");
    fixture_render_present = false;
    assert(proc_lookup("/sys/class/drm/renderD128", &node) == -2);
    fixture_drm_present = false;
    assert(proc_readlink("/sys/class/dmi/id", value, 3) == 3 && !memcmp(value, "../", 3));
    fixture_ram=true;
    read_value("/sys/devices/virtual/block/ram0/dev",value,sizeof(value));
    assert(!strcmp(value,"1:0\n"));
    read_value("/sys/devices/virtual/block/ram0/uevent",value,sizeof(value));
    assert(strstr(value,"MAJOR=1\nMINOR=0\nDEVNAME=ram0\n"));
    assert(proc_lookup("/sys/dev/block/1:0",&node)==0 && node.type==RELIEFOS_FS_TYPE_SYMLINK);
    fixture_extra_ram = 7; /* Nine whole disks exceed the former installer list capacity. */
    read_value("/sys/devices/virtual/block/ram7/dev", value, sizeof(value));
    assert(!strcmp(value, "1:7\n"));
    assert(proc_lookup("/sys/class/block/ram7", &node) == 0 && node.type == RELIEFOS_FS_TYPE_SYMLINK);
    fixture_extra_ram = 0;
    walk("/sys", 0);
    fixture_cpus=4;
    inventory[2]=inventory[0]; inventory[2].core_id=inventory[0].core_id+1;
    read_value("/proc/cpuinfo",value,sizeof(value));
    assert(strstr(value,"processor\t: 2\n") && !strstr(value,"processor\t: 1\n") && strstr(value,"cpu cores\t: 2\n"));
    read_value("/sys/devices/system/cpu/online",value,sizeof(value)); assert(!strcmp(value,"0,2\n"));
    struct vfs_mount *sys_mount=NULL;struct vfs_namespace namespace={0};
    struct vfs_path sys_root={0},sys_file={0};
    assert(!sysfs_create_vfs_mount(&sys_mount));
    assert(!vfs_namespace_init(&namespace,sys_mount));vfs_mount_put(sys_mount);
    assert(!vfs_namespace_root(&namespace,&sys_root));
    assert(!vfs_path_lookup(&namespace,&sys_root,&sys_root,"devices/system/cpu/online",VFS_LOOKUP_FOLLOW,&sys_file));
    assert(!vfs_path_read(&sys_file,0,value,sizeof(value),&got) && got==4 && !memcmp(value,"0,2\n",4));
    struct reliefos_permissions mode;
    assert(!vfs_path_permissions(&sys_file,&mode,false) && mode.mode==0444);
    assert(vfs_path_permissions(&sys_file,&mode,true)==-RELIEFOS_EROFS);
    vfs_path_put(&sys_file);
    assert(!vfs_path_lookup(&namespace,&sys_root,&sys_root,"class/dmi/id/product_name",VFS_LOOKUP_FOLLOW,&sys_file));
    assert(!vfs_path_read(&sys_file,0,value,sizeof(value),&got) && got==8 && !memcmp(value,"Product\n",8));
    /* Supply the MM's actual regular inode at the execution boundary. The
     * proc adapter must use that object rather than current.path diagnostics. */
    assert(!current.fs_paths.root.mount);
    vfs_path_get(&sys_root,&current.fs_paths.root);
    vfs_path_get(&sys_file,&sched_task_mm(&current)->executable_path);
    struct vfs_path executable={0};
    assert(!proc_mount_magic_target("/proc/self/exe",&executable));
    assert(vfs_path_same_inode(&executable,&sys_file));vfs_path_put(&executable);
    const char *actual_executable="/devices/virtual/dmi/id/product_name";
    int exe_length=proc_readlink("/proc/self/exe",value,sizeof(value));
    assert(exe_length==(int)strlen(actual_executable) && !memcmp(value,actual_executable,exe_length));
    struct task_identity *exe_identity=NULL;bool exe_magic=false;
    assert(!proc_mount_node_identity("/proc/self/exe",&exe_identity,&exe_magic) && exe_magic);
    sched_task_identity_put(exe_identity);
    vfs_path_put(&sched_task_mm(&current)->executable_path);vfs_path_put(&current.fs_paths.root);
    vfs_path_put(&sys_file);vfs_path_put(&sys_root);assert(!vfs_namespace_destroy(&namespace));
    read_value("/sys/devices/system/cpu/offline",value,sizeof(value)); assert(!strcmp(value,"1,3\n"));
    read_value("/sys/devices/system/cpu/present",value,sizeof(value)); assert(!strcmp(value,"0,1,2,3\n"));
    struct task other=current; other.pid=77; other.tgid=77; other.uid=other.euid=other.suid=1001;
    assert(!proc_stat_mm_visible(&current,&other));
    current.cap_effective=1ULL<<CAP_SYS_PTRACE;
    assert(proc_stat_mm_visible(&current,&other));
    fixture_fb.available = false;
    assert(proc_lookup("/sys/class/graphics/fb0", &node) == -2);
    puts("PASS inventory: CPUID, SMBIOS bounds/UUID, PCI, live display modes, proc stat/comm, chunked "
         "reads and namespace walk");
}
