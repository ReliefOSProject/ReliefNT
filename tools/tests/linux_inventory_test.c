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
static bool fixture_block_pci;
static bool fixture_second_pci;
static uint32_t fixture_transport=BLOCK_TRANSPORT_AHCI;
static uint8_t fixture_slot=3;
static unsigned fixture_refs;
int storage_disk_block_get(uint32_t disk,struct block_device_ref *out)
{
    if (disk && !(disk == 1 && fixture_second_pci) && !(disk == 7 && fixture_ram))
        return -LINUX_ENODEV;
    out->device=(void *)(uintptr_t)(disk + 1);++fixture_refs;return 0;
}
int block_device_info(const struct block_device_ref *ref,struct block_device_info *out)
{
    assert(ref && ref->device);
    *out=(struct block_device_info){.transport=fixture_block_pci &&
                                    (uintptr_t)ref->device != 8 ? fixture_transport : 0,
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
int storage_list_block_disks(struct reliefos_install_disk *disks, uint32_t capacity, uint32_t *count)
{
    *count = fixture_ram || fixture_second_pci ? 2 : 1;
    if (capacity) *disks = (struct reliefos_install_disk){.id=0, .sector_size=512, .sector_count=131072};
    if(fixture_ram && capacity>1)disks[1]=(struct reliefos_install_disk){.id=7,.sector_size=512,.sector_count=65536};
    if(fixture_second_pci && capacity>1)disks[1]=(struct reliefos_install_disk){.id=1,.sector_size=512,.sector_count=65536};
    return 0;
}
/* The fixture supplies one major-259 disk and its GPT partition. */
uint64_t storage_block_rdev(uint32_t value)
{ return STORAGE_BLOCK_DISK_ID(value)==7 ? block_device_make_number(1,0) :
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
    if(disk==7 && part==-1 && capacity>=10){memcpy(out,"/dev/ram0",10);return 0;}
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
    if (bus || (slot != 2 && slot != 3) || fn)
        return -1;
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
    assert(!b && (s == 2 || s == 3) && !f);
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

int main(void)
{
    cpu_inventory_capture(0);
    check_foreground_sysfs();
    char value[16384];
    struct storage_node node;
    assert(proc_lookup("/sys/dev/block", &node) == 0 && node.type == RELIEFOS_FS_TYPE_DIR);
    read_value("/sys/devices/platform/leonos-block/sda/dev", value, sizeof(value));
    assert(!strcmp(value, "259:0\n"));
    read_value("/sys/devices/platform/leonos-block/sda/sda1/partition", value, sizeof(value));
    assert(!strcmp(value, "1\n"));
    read_value("/sys/devices/platform/leonos-block/sda/sda1/size", value, sizeof(value));
    assert(!strcmp(value, "32768\n"));
    read_value("/sys/devices/platform/leonos-block/sda/uevent", value, sizeof(value));
    assert(!strcmp(value, "MAJOR=259\nMINOR=0\nDEVNAME=sda\nDEVTYPE=disk\nDISKSEQ=16\n"));
    assert(proc_readlink("/sys/dev/block/259:1", value, sizeof(value)) > 0);
    check_block_subsystem("dev/block/259:0", "/devices/platform/leonos-block/sda");
    check_block_subsystem("dev/block/259:1", "/devices/platform/leonos-block/sda/sda1");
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
    read_value("/sys/devices/platform/leonos-block/sda/dev",value,sizeof(value));
    fixture_slot=9;
    read_value("/sys/devices/platform/leonos-block/sda/dev",value,sizeof(value));
    fixture_slot=3;fixture_transport=BLOCK_TRANSPORT_NVME;
    read_value("/sys/devices/platform/leonos-block/sda/dev",value,sizeof(value));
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
    assert(proc_lookup("/sys/class/drm/card0", &node) == -2);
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
    fixture_render_present = false;
    assert(proc_lookup("/sys/class/drm/renderD128", &node) == -2);
    fixture_drm_present = false;
    assert(proc_readlink("/sys/class/dmi/id", value, 3) == 3 && !memcmp(value, "../", 3));
    fixture_ram=true;
    read_value("/sys/devices/platform/leonos-block/ram0/dev",value,sizeof(value));
    assert(!strcmp(value,"1:0\n"));
    read_value("/sys/devices/platform/leonos-block/ram0/uevent",value,sizeof(value));
    assert(strstr(value,"MAJOR=1\nMINOR=0\nDEVNAME=ram0\n"));
    assert(proc_lookup("/sys/dev/block/1:0",&node)==0 && node.type==RELIEFOS_FS_TYPE_SYMLINK);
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
