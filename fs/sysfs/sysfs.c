/* Linux sysfs inventory and descriptor-authorized module parameter files. */
#include <reliefos/fs_abi.h>
#include <reliefnt/framebuffer.h>
#include <reliefnt/blkdev.h>
#include <reliefnt/graphics_service.h>
#include <reliefnt/inventory.h>
#include <reliefnt/pci.h>
#include <reliefnt/platform.h>
#include <reliefnt/power.h>
#include <reliefnt/pty.h>
#include <reliefnt/smp.h>
#include <reliefnt/storage.h>
#include <reliefnt/text_stream.h>
#include <reliefnt/module.h>
#include <reliefnt/moduleparam.h>
#include <reliefnt/sched.h>
#include "internal.h"

#define SYSFS_PCI_MAX 256u
static struct pci_device pci_devices[SYSFS_PCI_MAX];
static uint32_t pci_count;
static int pci_initialized;
static int pci_error;
static const char *dmi_fields[] = {"bios_vendor",   "bios_version",    "bios_date",      "sys_vendor",
                                   "product_name",  "product_version", "product_serial", "product_uuid",
                                   "product_sku",   "product_family",  "board_vendor",   "board_name",
                                   "board_version", "board_serial",    "chassis_vendor"};
/** @brief Cache PCI identities once, under the caller's kernel execution lock. */
static int sys_pci_init(void)
{
    if (pci_initialized)
        return pci_error;
    pci_initialized = 1;
    for (uint32_t bus = 0; bus < 256; ++bus)
        for (uint32_t slot = 0; slot < 32; ++slot) {
            struct pci_device device;
            if (pci_read_device(bus, slot, 0, &device) < 0)
                continue;
            uint32_t functions = (pci_config_read32(bus, slot, 0, 0x0c) & 0x00800000) ? 8 : 1;
            for (uint32_t fn = 0; fn < functions; ++fn) {
                if (pci_read_device(bus, slot, fn, &device) < 0)
                    continue;
                if (pci_count == SYSFS_PCI_MAX)
                    return pci_error = -28;
                pci_devices[pci_count++] = device;
            }
        }
    return 0;
}
/** @brief Build a bounded path from a prefix, optional decimal index and suffix. */
static void sys_path(char out[RELIEFOS_FS_PATH_LEN], const char *prefix, int index, const char *suffix)
{
    struct text_stream s = {.buffer = out, .capacity = RELIEFOS_FS_PATH_LEN - 1};
    text_string(&s, prefix);
    if (index >= 0)
        text_unsigned(&s, (uint32_t)index);
    text_string(&s, suffix);
    out[s.written] = 0;
}
/** @brief Format the Linux domain:bus:slot.function identity of an enumerated device. */
static void sys_pci_path(char out[RELIEFOS_FS_PATH_LEN], const char *prefix, uint32_t index,
                         const char *suffix)
{
    const struct pci_device *p = &pci_devices[index];
    struct text_stream s = {.buffer = out, .capacity = RELIEFOS_FS_PATH_LEN - 1};
    text_string(&s, prefix);
    text_string(&s, "0000:");
    text_hex(&s, p->bus, 2);
    text_string(&s, ":");
    text_hex(&s, p->slot, 2);
    text_string(&s, ".");
    text_hex(&s, p->function, 1);
    text_string(&s, suffix);
    out[s.written] = 0;
}
static void sys_hex_upper(struct text_stream *s, uint64_t value, uint32_t digits)
{
    static const char hex[] = "0123456789ABCDEF";
    while (digits) {
        char c = hex[(value >> (--digits * 4)) & 15];
        text_bytes(s, &c, 1);
    }
}
/** @brief Visit one generated node, propagating an early match or visitor error. */
static int sys_emit(sys_visit visit, void *ctx, const char *path, enum attribute attr, uint32_t index,
                    const char *target)
{
    struct sys_node n = {.path=path, .attr=attr, .index=index, .target=target};
    return visit(&n, ctx);
}

static int sys_acpi_tables(sys_visit visit, void *ctx)
{
    for (uint32_t i = 0; i < power_acpi_resource_count(); ++i) {
        char path[RELIEFOS_FS_PATH_LEN] = SYSFS_ACPI_TABLES "/";
        const size_t prefix = sizeof(SYSFS_ACPI_TABLES);
        uint32_t instance, bytes;
        const void *table = power_acpi_table(i, path + prefix, &instance, &bytes);
        if (!table) continue;
        struct text_stream name = {.buffer = path + prefix + 4,
                                   .capacity = sizeof(path) - prefix - 5};
        if (instance) text_unsigned(&name, instance);
        path[prefix + 4 + name.written] = 0;
        struct sys_node node = {.path = path, .attr = A_ACPI_TABLE,
                                .target = table, .value = bytes};
        int rc = visit(&node, ctx);
        if (rc) return rc;
    }
    return 0;
}
/** @brief Enumerate each provider connector with its Linux connector name.
 * @param visit Visitor. @param ctx Visitor context. @param pci PCI index.
 * @return Visitor result; execution-owned, only copied provider data escapes.
 */
static int sys_drm_connectors(sys_visit visit,void *ctx,uint32_t pci)
{
    static const char *suffixes[]={"","/status","/enabled","/modes","/edid"};
    static const enum attribute attrs[]={A_DIR,A_CONNECTED,A_ENABLED,A_DRM_MODES,A_DRM_EDID};
    for(uint32_t output=0;output<16;++output) {
        struct graphics_connector_info info;
        if(graphics_service_connector_info(output,&info))break;
        const char *device_name = info.edp ? "/drm/card0/card0-eDP-" : "/drm/card0/card0-Virtual-";
        const char *class_name = info.edp ? "/sys/class/drm/card0-eDP-" : "/sys/class/drm/card0-Virtual-";
        char path[RELIEFOS_FS_PATH_LEN],suffix[RELIEFOS_FS_PATH_LEN],target[RELIEFOS_FS_PATH_LEN];
        for(unsigned j=0;j<sizeof(attrs)/sizeof(attrs[0]);++j) {
            sys_path(suffix,device_name,output+1,suffixes[j]);
            sys_pci_path(path,"/sys/devices/pci0000:00/",pci,suffix);
            int rc=sys_emit(visit,ctx,path,attrs[j],output,NULL);if(rc)return rc;
        }
        sys_path(suffix,device_name,output+1,"");
        sys_pci_path(target,"../../devices/pci0000:00/",pci,suffix);
        sys_path(path,class_name,output+1,"");
        int rc=sys_emit(visit,ctx,path,A_LINK,output,target);if(rc)return rc;
    }
    return 0;
}
static int sys_block_name(char *out, uint32_t disk, int32_t part)
{
    return storage_disk_device_name(disk, part, out, RELIEFOS_FS_PATH_LEN);
}

/** @brief Match a retained registered PCI block identity to its real PCI parent.
 * @param disk Stable inventory index. @return Enumerated PCI index or -1 when
 * the device is non-PCI, vanished, or has no matching parent. The temporary
 * device/code reference is released before returning; only scalar identity is
 * compared under the existing execution transaction.
 */
static int sys_block_pci_parent(uint32_t disk)
{
    struct block_device_ref ref={0};
    struct block_device_info info;
    if (storage_disk_block_get(disk,&ref)) return -1;
    int rc=block_device_info(&ref,&info);
    block_device_put(&ref);
    if (rc || (info.transport!=BLOCK_TRANSPORT_AHCI &&
               info.transport!=BLOCK_TRANSPORT_IDE_PIO &&
               info.transport!=BLOCK_TRANSPORT_NVME &&
               info.transport!=BLOCK_TRANSPORT_VIRTIO)) return -1;
    for (uint32_t i=0;i<pci_count;++i) {
        const struct pci_device *pci=&pci_devices[i];
        if (pci->bus!=info.bus || pci->slot!=info.slot || pci->function!=info.function) continue;
        /* Refuse an inconsistent registry/controller identity rather than
         * placing the disk under an unrelated PCI device. */
        if (info.transport==BLOCK_TRANSPORT_VIRTIO)
            return pci->vendor_id==0x1af4 && pci->device_id==0x1042 ? (int)i : -1;
        if (pci->class_code!=1) return -1;
        if (info.transport==BLOCK_TRANSPORT_AHCI && pci->subclass==6 && pci->prog_if==1) return (int)i;
        if (info.transport==BLOCK_TRANSPORT_IDE_PIO && pci->subclass==1) return (int)i;
        if (info.transport==BLOCK_TRANSPORT_NVME && pci->subclass==8 && pci->prog_if==2) return (int)i;
        return -1;
    }
    return -1;
}

/** @brief Visit block geometry, class membership and the same identity as devfs.
 * @param visit Borrowed synchronous attribute consumer. @param ctx Consumer context.
 * @return Zero or enumeration/consumer errno. Execution ownership stabilizes
 * inventory and native reads. Scalar metadata escapes only through the
 * visitor's borrowed node.
 */
static int sys_blocks(sys_visit visit, void *ctx)
{
    bool pci_block_emitted[SYSFS_PCI_MAX] = {0};
    uint32_t cursor = 0, disk_id;
    int next;
    while ((next = storage_disk_next(&cursor, &disk_id)) > 0) {
        int ret;
        char diskpath[RELIEFOS_FS_PATH_LEN];
        char diskname[RELIEFOS_FS_PATH_LEN];
        if (sys_block_name(diskname, disk_id, -1) < 0) return -2;
        struct block_device_ref reference = {0};
        struct block_device_info info;
        ret = storage_disk_block_get(disk_id, &reference);
        if (ret) return ret;
        ret = block_device_info(&reference, &info);
        uint64_t sequence = block_device_sequence(&reference);
        block_device_put(&reference);
        if (ret) return ret;
        int pci=sys_block_pci_parent(disk_id);
        if (pci>=0) {
            char prefix[RELIEFOS_FS_PATH_LEN];
            sys_pci_path(prefix,"/sys/devices/pci0000:00/",(uint32_t)pci,"/block");
            if (!pci_block_emitted[pci]) {
                if ((ret=sys_emit(visit,ctx,prefix,A_DIR,0,NULL))) return ret;
                pci_block_emitted[pci]=true;
            }
            char directory[RELIEFOS_FS_PATH_LEN];
            sys_path(directory,prefix,-1,"/");
            sys_path(diskpath,directory,-1,diskname+5);
        } else sys_path(diskpath, "/sys/devices/virtual/block/", -1, diskname + 5);
        for (int32_t part = -1; part < (int32_t)RELIEFOS_DISK_MAX_PARTITIONS; ++part) {
            uint64_t start = 0, sectors = info.blocks * (info.block_size / 512u);
            if (part >= 0) {
                ret = storage_disk_block_info(disk_id, part, &start, &sectors);
                if (ret == -2 || ret == -22) continue; /* No GPT entry/table. */
                if (ret < 0) return ret;
            }
            char name[RELIEFOS_FS_PATH_LEN], base[RELIEFOS_FS_PATH_LEN];
            char path[RELIEFOS_FS_PATH_LEN], target[RELIEFOS_FS_PATH_LEN], number[64], event[256];
            if (sys_block_name(name, disk_id, part) < 0) return -2;
            const char *devname = name + 5; /* Skip the /dev/ prefix. */
            sys_path(base, diskpath, -1, part < 0 ? "" : "/");
            if (part >= 0) {
                sys_path(path, base, -1, devname);
                sys_path(base, path, -1, "");
            }
            uint64_t device=storage_block_rdev(STORAGE_BLOCK_VOLUME_ID(disk_id,part));
            uint32_t major=(device>>8)&4095u;
            uint32_t minor=(device&255u)|((device>>12)&0xfffff00u);
            struct text_stream s = {.buffer=number, .capacity=sizeof(number)-1};
            text_unsigned(&s, major); text_string(&s, ":"); text_unsigned(&s, minor);
            number[s.written] = 0;
            s = (struct text_stream){.buffer=event, .capacity=sizeof(event)-1};
            text_string(&s, "MAJOR="); text_unsigned(&s, major);
            text_string(&s, "\nMINOR="); text_unsigned(&s, minor);
            text_string(&s, "\nDEVNAME="); text_string(&s, devname);
            text_string(&s, "\nDEVTYPE="); text_string(&s, part < 0 ? "disk" : "partition");
            text_string(&s, "\nDISKSEQ="); text_unsigned(&s, sequence);
            if (part >= 0) { text_string(&s, "\nPARTN="); text_unsigned(&s, part + 1); }
            event[s.written] = 0;
            const char *suffix[] = {"", "/holders", "/slaves", "/dev", "/size", "/uevent",
                                   "/start", "/partition", "/queue", "/queue/logical_block_size"};
            const enum attribute kind[] = {A_DIR,A_DIR,A_DIR,A_BLOCK_TEXT,A_BLOCK_NUMBER,A_BLOCK_TEXT,
                                           A_BLOCK_NUMBER,A_BLOCK_NUMBER,A_DIR,A_BLOCK_NUMBER};
            for (uint32_t j=0; j<sizeof(kind)/sizeof(kind[0]); ++j) {
                if ((part < 0 && (j == 6 || j == 7)) || (part >= 0 && (j == 8 || j == 9))) continue;
                sys_path(path, base, -1, suffix[j]);
                struct sys_node n = {.path=path,.attr=kind[j],
                    .target=j == 3 ? number : event,
                    .value=j == 4 ? sectors : j == 6 ? start :
                           j == 7 ? (uint32_t)part + 1 : info.block_size};
                if ((ret = visit(&n, ctx))) return ret;
            }
            /* Account for the depth of the disk or partition directory. */
            s = (struct text_stream){.buffer=target, .capacity=sizeof(target)-1};
            for (const char *p=base+sizeof("/sys")-1; *p; ++p)
                if (*p=='/') text_string(&s, "../");
            text_string(&s, "class/block");
            target[s.written] = 0;
            sys_path(path, base, -1, "/subsystem");
            if ((ret=sys_emit(visit,ctx,path,A_LINK,0,target))) return ret;
            sys_path(target, "../../", -1, base + 5);
            sys_path(path, "/sys/dev/block/", -1, number);
            if ((ret=sys_emit(visit,ctx,path,A_LINK,0,target))) return ret;
            sys_path(path, "/sys/class/block/", -1, devname);
            if ((ret=sys_emit(visit,ctx,path,A_LINK,0,target))) return ret;
            if (part < 0) {
                const char *attributes[] = {"/removable", "/ro", "/diskseq"};
                const uint64_t values[] = {!!(info.flags & BLOCK_DEVICE_REMOVABLE),
                                          !!(info.flags & BLOCK_DEVICE_READ_ONLY), sequence};
                for (uint32_t attribute = 0; attribute < 3; ++attribute) {
                    sys_path(path, base, -1, attributes[attribute]);
                    struct sys_node node = {.path=path, .attr=A_BLOCK_NUMBER, .value=values[attribute]};
                    if ((ret = visit(&node, ctx))) return ret;
                }
                sys_path(target, "../", -1, base + 5);
                sys_path(path, "/sys/block/", -1, devname);
                if ((ret=sys_emit(visit,ctx,path,A_LINK,0,target))) return ret;
            }
        }
    }
    return next;
}
/** @brief Enumerate the same namespace used by lookup/readlink/readdir. */
#define SYSFS_MODULE_PATH_LEN (MODULE_NAME_LEN+MODULE_PARAMETER_NAME_LEN+32)
/** @brief Build a bounded sysfs module path from copied registry names. */
static void sys_module_path(char out[SYSFS_MODULE_PATH_LEN],const char *name,const char *suffix)
{
    struct text_stream text={.buffer=out,.capacity=SYSFS_MODULE_PATH_LEN-1};
    text_string(&text,"/sys/module/"); text_string(&text,name); text_string(&text,suffix);
    out[text.written]=0;
}
/** @brief Visit visible descriptors without borrowing an unpinned runtime.
 * @param visit Synchronous visitor, retaining no passed string pointers.
 * @param context Borrowed visitor context.
 * @param name Stable module-name snapshot.
 * @return Visitor status or negative errno. Execution ownership serializes
 * registry changes; each descriptor snapshot balances its own image pin.
 */
static int sys_module_parameters(sys_visit visit,void *context,const char *name)
{
    char path[SYSFS_MODULE_PATH_LEN];int rc;
    for(size_t i=0;;++i) {
        struct module_parameter_info info;rc=module_parameter_at(name,i,&info);
        if(rc==-2)break;
        if(rc)return rc;
        if(!i) {
            sys_module_path(path,name,"/parameters");
            if((rc=sys_emit(visit,context,path,A_DIR,0,NULL)))return rc;
        }
        sys_module_path(path,name,"/parameters/");
        size_t prefix=__builtin_strlen(path),length=__builtin_strlen(info.name);
        __builtin_memcpy(path+prefix,info.name,length+1);
        struct sys_node node={.path=path,.attr=A_MODULE_PARAMETER,.target=name,.parameter=info.name};
        if((rc=visit(&node,context)))return rc;
    }
    return 0;
}
/** @brief Visit real loaded-module attributes using snapshots, never borrowed image pointers. */
static int sys_modules_walk(sys_visit visit,void *context)
{
    int rc;
    if((rc=sys_emit(visit,context,"/sys/module",A_DIR,0,NULL))) return rc;
#ifdef CONFIG_MODULES
    for(size_t i=0;;++i) {
        struct module_status status;
        rc=module_status_at(i,&status);
        if(rc==-2) break;
        if(rc) return rc;
        char path[SYSFS_MODULE_PATH_LEN];
        sys_module_path(path,status.name,"");
        if((rc=sys_emit(visit,context,path,A_DIR,0,NULL))) return rc;
        if((rc=sys_module_parameters(visit,context,status.name)))return rc;
        const char *state=status.state==MODULE_LIVE ? "live" : status.state==MODULE_COMING ? "coming" : "going";
        static const char *const names[]={"/initstate","/refcnt","/coresize","/taint"};
        for(unsigned field=0;field<4;++field) {
            sys_module_path(path,status.name,names[field]);
            struct sys_node node={.path=path,.attr=field==0 || field==3 ? A_MODULE_TEXT : A_MODULE_NUMBER,
                .target=field==0 ? state : "",.value=field==1 ? status.references : status.size};
            if((rc=visit(&node,context))) return rc;
        }
        sys_module_path(path,status.name,"/holders");
        if((rc=sys_emit(visit,context,path,A_DIR,0,NULL))) return rc;
        for(size_t holder_index=0;;++holder_index) {
            char holder[MODULE_NAME_LEN];
            rc=module_holder_at(status.name,holder_index,holder);
            if(rc==-2) break;
            if(rc) return rc;
            struct text_stream text={.buffer=path,.capacity=SYSFS_MODULE_PATH_LEN-1};
            text_string(&text,"/sys/module/"); text_string(&text,status.name);
            text_string(&text,"/holders/"); text_string(&text,holder); path[text.written]=0;
            char target[MODULE_NAME_LEN+7];
            text=(struct text_stream){.buffer=target,.capacity=sizeof(target)-1};
            text_string(&text,"../../"); text_string(&text,holder); target[text.written]=0;
            if((rc=sys_emit(visit,context,path,A_LINK,0,target))) return rc;
        }
    }
#endif
    for(size_t i=0;;++i) {
        char name[MODULE_NAME_LEN],path[SYSFS_MODULE_PATH_LEN];
        rc=module_parameter_builtin_at(i,name);if(rc==-2)break;if(rc)return rc;
        sys_module_path(path,name,"");
        if((rc=sys_emit(visit,context,path,A_DIR,0,NULL)))return rc;
        if((rc=sys_module_parameters(visit,context,name)))return rc;
    }
    return 0;
}
/** @brief Publish the fixed virtual consoles under their Linux device identities.
 * @param visit Visitor. @param ctx Visitor context.
 * @return Visitor result, or zero before console initialization.
 */
static int sys_virtual_ttys(sys_visit visit, void *ctx)
{
    uint32_t foreground = pty_vt_active();
    if (!foreground)
        return 0;

    const char *device = "/sys/devices/virtual/tty/tty";
    int rc = sys_emit(visit, ctx, "/sys/class/tty", A_DIR, 0, NULL);
    if (rc)
        return rc;
    rc = sys_emit(visit, ctx, "/sys/devices/virtual/tty", A_DIR, 0, NULL);
    if (rc)
        return rc;

    for (uint32_t vt = 0; vt <= VT_COUNT; ++vt) {
        char path[RELIEFOS_FS_PATH_LEN], target[RELIEFOS_FS_PATH_LEN];
        sys_path(path, device, vt, "");
        rc = sys_emit(visit, ctx, path, A_DIR, vt, NULL);
        if (rc)
            return rc;
        sys_path(path, device, vt, "/dev");
        rc = sys_emit(visit, ctx, path, A_TTY_DEV, vt, NULL);
        if (rc)
            return rc;
        sys_path(path, device, vt, "/uevent");
        rc = sys_emit(visit, ctx, path, A_TTY_UEVENT, vt, NULL);
        if (rc)
            return rc;
        sys_path(path, device, vt, "/subsystem");
        rc = sys_emit(visit, ctx, path, A_LINK, vt, "../../../../class/tty");
        if (rc)
            return rc;
        sys_path(target, "../../devices/virtual/tty/tty", vt, "");
        sys_path(path, "/sys/class/tty/tty", vt, "");
        rc = sys_emit(visit, ctx, path, A_LINK, vt, target);
        if (rc)
            return rc;
        sys_path(path, "/sys/dev/char/4:", vt, "");
        rc = sys_emit(visit, ctx, path, A_LINK, vt, target);
        if (rc)
            return rc;
    }
    return sys_emit(visit, ctx, SYSFS_TTY0_ACTIVE, A_TTY_ACTIVE, foreground, NULL);
}

/** @brief Walk sysfs nodes, including the empty cgroup2 mountpoint. */
static int sys_walk(struct net_namespace *ns, const char *key, sys_visit visit, void *ctx)
{
    static const char *dirs[] = {"/sys",
                                 "/sys/fs",
                                 "/sys/fs/cgroup",
#ifdef CONFIG_PSTORE
                                 "/sys/fs/pstore",
#endif
                                 "/sys/dev",
                                 "/sys/dev/char",
                                 "/sys/dev/block",
                                 "/sys/block",
                                 "/sys/class/block",
                                 "/sys/devices",
                                 "/sys/devices/platform",
                                 "/sys/devices/system",
                                 "/sys/devices/system/cpu",
                                 "/sys/devices/virtual",
                                 "/sys/devices/virtual/block",
                                 "/sys/devices/virtual/dmi",
                                 "/sys/devices/virtual/dmi/id",
                                 "/sys/devices/pci0000:00",
                                 "/sys/bus",
                                 "/sys/bus/pci",
                                 "/sys/bus/pci/devices",
                                 "/sys/class",
                                 "/sys/class/dmi",
                                 "/sys/class/graphics",
                                 "/sys/class/drm",
                                 "/sys/power",
                                 "/sys/firmware",
                                 "/sys/firmware/acpi",
                                 SYSFS_ACPI_TABLES};
    int ret;
    if (!__builtin_strncmp(key, "/sys/class/tty", sizeof("/sys/class/tty") - 1) ||
        !__builtin_strncmp(key, "/sys/devices/virtual/tty", sizeof("/sys/devices/virtual/tty") - 1) ||
        !__builtin_strncmp(key, "/sys/dev/char/4:", sizeof("/sys/dev/char/4:") - 1))
        return sys_virtual_ttys(visit, ctx);
    if (sysfs_input_key(key))
        return sysfs_input_walk(visit, ctx);
    for (uint32_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); ++i)
        if ((ret = sys_emit(visit, ctx, dirs[i], A_DIR, 0, 0)))
            return ret;
    if ((ret = sys_acpi_tables(visit, ctx)))
        return ret;
    if ((ret = sysfs_power_walk(visit, ctx)))
        return ret;
#ifdef CONFIG_ACPI_LAPTOP_POWER
    if ((ret = sysfs_power_supplies(visit, ctx)))
        return ret;
#endif
    if ((ret = sys_emit(visit, ctx, "/sys/class/dmi/id", A_LINK, 0, "../../devices/virtual/dmi/id")))
        return ret;
    if ((!__builtin_strcmp(key, "/sys/class") ||
         !__builtin_strcmp(key, "/sys/dev/char") ||
         !__builtin_strcmp(key, "/sys/devices/virtual")) &&
        ((ret = sys_virtual_ttys(visit, ctx)) || (ret = sysfs_input_walk(visit, ctx))))
        return ret;
    if((ret=sysfs_network_walk(ns,visit,ctx))) return ret;
    if((ret=sys_modules_walk(visit,ctx))) return ret;
    const struct platform_dmi_info *dmi = platform_dmi();
    char path[RELIEFOS_FS_PATH_LEN], target[RELIEFOS_FS_PATH_LEN];
    for (uint32_t i = 0; i < PLATFORM_DMI_FIELDS; ++i)
        if (dmi->values[i][0]) {
            sys_path(path, "/sys/devices/virtual/dmi/id/", -1, dmi_fields[i]);
            if ((ret = sys_emit(visit, ctx, path, A_DMI, i, 0)))
                return ret;
        }
    const char *sets[] = {"online", "offline", "present", "possible"};
    for (uint32_t i = 0; i < 4; ++i) {
        sys_path(path, "/sys/devices/system/cpu/", -1, sets[i]);
        if ((ret = sys_emit(visit, ctx, path, A_CPUSET, i, 0)))
            return ret;
    }
    for (uint32_t cpu = 0; cpu < smp_cpu_count(); ++cpu) {
        const char *suffixes[] = {"",
                                  "/online",
                                  "/topology",
                                  "/topology/physical_package_id",
                                  "/topology/core_id",
                                  "/topology/thread_siblings_list",
                                  "/topology/core_cpus_list",
                                  "/topology/core_siblings_list",
                                  "/topology/package_cpus_list"};
        const enum attribute attrs[] = {A_DIR,      A_CPU_ONLINE, A_DIR,          A_PACKAGE,     A_CORE,
                                        A_SIBLINGS, A_SIBLINGS,   A_PACKAGE_LIST, A_PACKAGE_LIST};
        for (uint32_t j = 0; j < sizeof(attrs) / sizeof(attrs[0]); ++j) {
            if (j >= 3 && !cpu_inventory_get(cpu))
                continue;
            sys_path(path, "/sys/devices/system/cpu/cpu", cpu, suffixes[j]);
            if ((ret = sys_emit(visit, ctx, path, attrs[j], cpu, 0)))
                return ret;
        }
    }
    ret = sys_pci_init();
    if (ret < 0)
        return ret;
    static const char *attrs[] = {"",
                                  "/vendor",
                                  "/device",
                                  "/class",
                                  "/revision",
                                  "/subsystem_vendor",
                                  "/subsystem_device",
                                  "/modalias",
                                  "/config",
                                  "/uevent"};
    static const enum attribute kinds[] = {A_DIR,        A_PCI_VENDOR,    A_PCI_DEVICE,    A_PCI_CLASS,
                                           A_PCI_REV,    A_PCI_SUBVENDOR, A_PCI_SUBDEVICE, A_PCI_ALIAS,
                                           A_PCI_CONFIG, A_PCI_UEVENT};
    for (uint32_t i = 0; i < pci_count; ++i) {
        sys_pci_path(path, "/sys/bus/pci/devices/", i, "");
        sys_pci_path(target, "../../../devices/pci0000:00/", i, "");
        if ((ret = sys_emit(visit, ctx, path, A_LINK, i, target)))
            return ret;
        /* Linux gives each PCI function a bus-class link. libdrm's PCI bus
         * detection reads <device>/subsystem and recognizes its final
         * component as "pci". */
        sys_pci_path(path, "/sys/devices/pci0000:00/", i, "/subsystem");
        if ((ret = sys_emit(visit, ctx, path, A_LINK, i, "../../../bus/pci")))
            return ret;
        for (uint32_t j = 0; j < sizeof(kinds) / sizeof(kinds[0]); ++j) {
            sys_pci_path(path, "/sys/devices/pci0000:00/", i, attrs[j]);
            if ((ret = sys_emit(visit, ctx, path, kinds[j], i, 0)))
                return ret;
        }
    }
    struct pci_device drm_pci;
    if (graphics_service_pci_identity(&drm_pci) == 0) {
        for (uint32_t i = 0; i < pci_count; ++i) {
            if (pci_devices[i].bus != drm_pci.bus ||
                pci_devices[i].slot != drm_pci.slot ||
                pci_devices[i].function != drm_pci.function ||
                pci_devices[i].vendor_id != drm_pci.vendor_id ||
                pci_devices[i].device_id != drm_pci.device_id)
                continue;
            sys_pci_path(path, "/sys/devices/pci0000:00/", i, "/drm");
            if ((ret = sys_emit(visit, ctx, path, A_DIR, i, 0))) return ret;
            sys_pci_path(path, "/sys/devices/pci0000:00/", i, "/drm/card0");
            if ((ret = sys_emit(visit, ctx, path, A_DIR, i, 0))) return ret;
            sys_pci_path(path, "/sys/devices/pci0000:00/", i, "/drm/card0/dev");
            if ((ret = sys_emit(visit, ctx, path, A_DRM_DEV, i, 0))) return ret;
            sys_pci_path(path, "/sys/devices/pci0000:00/", i, "/drm/card0/uevent");
            if ((ret = sys_emit(visit, ctx, path, A_DRM_UEVENT, i, 0))) return ret;
            sys_pci_path(path, "/sys/devices/pci0000:00/", i, "/drm/card0/device");
            if ((ret = sys_emit(visit, ctx, path, A_LINK, i, "../.."))) return ret;
            sys_pci_path(path, "/sys/devices/pci0000:00/", i, "/drm/card0/subsystem");
            if ((ret = sys_emit(visit, ctx, path, A_LINK, i, "../../../../../class/drm"))) return ret;
            sys_pci_path(target, "../../devices/pci0000:00/", i, "/drm/card0");
            if ((ret = sys_emit(visit, ctx, "/sys/class/drm/card0", A_LINK, i, target)))
                return ret;
            if ((ret = sys_emit(visit, ctx, "/sys/dev/char/226:0", A_LINK, i, target)))
                return ret;
            if((ret=sys_drm_connectors(visit,ctx,i)))return ret;
            if (graphics_service_render_node_ready()) {
                sys_pci_path(path, "/sys/devices/pci0000:00/", i,
                             "/drm/renderD128");
                if ((ret = sys_emit(visit, ctx, path, A_DIR, i, 0))) return ret;
                sys_pci_path(path, "/sys/devices/pci0000:00/", i,
                             "/drm/renderD128/dev");
                if ((ret = sys_emit(visit, ctx, path, A_DRM_RENDER_DEV, i, 0)))
                    return ret;
                sys_pci_path(path, "/sys/devices/pci0000:00/", i,
                             "/drm/renderD128/uevent");
                if ((ret = sys_emit(visit, ctx, path,
                                    A_DRM_RENDER_UEVENT, i, 0))) return ret;
                sys_pci_path(path, "/sys/devices/pci0000:00/", i,
                             "/drm/renderD128/device");
                if ((ret = sys_emit(visit, ctx, path, A_LINK, i, "../..")))
                    return ret;
                sys_pci_path(path, "/sys/devices/pci0000:00/", i,
                             "/drm/renderD128/subsystem");
                if ((ret = sys_emit(visit, ctx, path, A_LINK, i, "../../../../../class/drm")))
                    return ret;
                sys_pci_path(target, "../../devices/pci0000:00/", i,
                             "/drm/renderD128");
                if ((ret = sys_emit(visit, ctx, "/sys/class/drm/renderD128",
                                    A_LINK, i, target))) return ret;
                if ((ret = sys_emit(visit, ctx, "/sys/dev/char/226:128",
                                    A_LINK, i, target))) return ret;
            }
            break;
        }
    }
    const struct framebuffer *fb = framebuffer_get();
    if (fb && fb->available) {
        /* A firmware/native scanout is a real display object. Expose its one
         * known current mode; never fabricate EDID, refresh or physical size. */
        const char *paths[] = {"/sys/devices/virtual/graphics",
                               "/sys/devices/virtual/graphics/fb0",
                               "/sys/devices/virtual/graphics/fb0/name",
                               "/sys/devices/virtual/graphics/fb0/virtual_size",
                               "/sys/devices/virtual/graphics/fb0/bits_per_pixel",
                               "/sys/devices/virtual/graphics/fb0/stride",
                               "/sys/devices/virtual/graphics/fb0/dev",
                               "/sys/devices/virtual/graphics/fb0/uevent"};
        const enum attribute kinds2[] = {A_DIR, A_DIR, A_FB_NAME, A_FB_SIZE,
                                         A_FB_BPP, A_FB_STRIDE, A_FB_DEV, A_FB_UEVENT};
        for (uint32_t i = 0; i < sizeof(kinds2) / sizeof(kinds2[0]); ++i)
            if ((ret = sys_emit(visit, ctx, paths[i], kinds2[i], 0, 0)))
                return ret;
        if ((ret = sys_emit(visit, ctx, "/sys/class/graphics/fb0", A_LINK, 0,
                            "../../devices/virtual/graphics/fb0")))
            return ret;
        if ((ret = sys_emit(visit, ctx, "/sys/dev/char/29:0", A_LINK, 0,
                            "../../devices/virtual/graphics/fb0")))
            return ret;
        if ((ret = sys_emit(visit, ctx, "/sys/devices/virtual/graphics/fb0/subsystem",
                            A_LINK, 0, "../../../../class/graphics")))
            return ret;
        /* The standard Linux PCI graphics mapping: fbdev helpers resolve the
         * framebuffer through its owning display controller. */
        for (uint32_t i = 0; i < pci_count; ++i) {
            if (pci_devices[i].class_code != 0x03) continue;
            sys_pci_path(path, "/sys/devices/pci0000:00/", i, "/graphics");
            if ((ret = sys_emit(visit, ctx, path, A_DIR, i, 0))) return ret;
            sys_pci_path(path, "/sys/devices/pci0000:00/", i, "/graphics/fb0");
            if ((ret = sys_emit(visit, ctx, path, A_LINK, 0, "../../../virtual/graphics/fb0")))
                return ret;
            sys_pci_path(path, "/sys/bus/pci/devices/", i, "/graphics");
            if ((ret = sys_emit(visit, ctx, path, A_DIR, i, 0))) return ret;
            sys_pci_path(path, "/sys/bus/pci/devices/", i, "/graphics/fb0");
            if ((ret = sys_emit(visit, ctx, path, A_LINK, 0, "../../../../virtual/graphics/fb0")))
                return ret;
            sys_pci_path(path, "/sys/bus/pci/devices/", i, "/graphics:fb0");
            if ((ret = sys_emit(visit, ctx, path, A_LINK, 0, "../../../../virtual/graphics/fb0")))
                return ret;
            sys_pci_path(path, "../../devices/pci0000:00/", i, "");
            if ((ret = sys_emit(visit, ctx, "/sys/class/graphics/fb0/device", A_LINK, i, path)))
                return ret;
            if ((ret = sys_emit(visit, ctx, "/sys/class/graphics/fb0/device/subsystem", A_LINK, 0,
                                "../../../../bus/pci")))
                return ret;
            break;
        }
    }
    return sys_blocks(visit, ctx);
}
/** @brief Read a PCI config register for a known node. */
static uint32_t sys_pci_config(const struct sys_node *n, uint8_t offset)
{
    const struct pci_device *p = &pci_devices[n->index];
    return pci_config_read32(p->bus, p->slot, p->function, offset);
}
/** @brief Read subsystem IDs from the correct PCI header or bridge SSVID capability. */
static uint32_t sys_pci_subsystem(const struct sys_node *n)
{
    uint32_t header = (sys_pci_config(n, 0x0c) >> 16) & 0x7f;
    if (header == 0)
        return sys_pci_config(n, 0x2c);
    if (header == 2)
        return sys_pci_config(n, 0x40);
    if (header == 1 && (sys_pci_config(n, 4) & 0x00100000)) {
        uint8_t next = sys_pci_config(n, 0x34) & 0xfc;
        for (unsigned count = 0; next >= 0x40 && next <= 0xf8 && count < 48; ++count) {
            uint32_t cap = sys_pci_config(n, next);
            if ((cap & 255) == 0x0d)
                return sys_pci_config(n, next + 4);
            next = (cap >> 8) & 0xfc;
        }
    }
    return 0;
}
/**
 * @brief Stream one generated attribute from actual hardware/kernel state.
 * @param n Borrowed resolved node with stable inventory selector.
 * @param s Caller-owned bounded text stream tracking the requested byte range.
 * Task context under namespace/execution ownership; no ownership transfer or
 * fixed whole-file buffer. PCI modalias fields use Linux uppercase hexadecimal
 * consistently with the uevent MODALIAS, while ordinary numeric attributes and
 * BDF paths retain their standard lowercase representations.
 */
static void sys_value(const struct sys_node *n, struct text_stream *s)
{
    const struct cpu_inventory *cpu = cpu_inventory_get(n->index);
    const struct pci_device *pci = &pci_devices[n->index < SYSFS_PCI_MAX ? n->index : 0];
    const struct framebuffer *fb = framebuffer_get();
    switch (n->attr) {
    case A_MODULE_TEXT:
        text_string(s,n->target);
        break;
    case A_MODULE_NUMBER:
        text_unsigned(s,n->value);
        break;
    case A_TTY_ACTIVE:
        text_string(s, "tty");
        text_unsigned(s, n->index);
        break;
    case A_TTY_DEV:
        text_string(s, "4:");
        text_unsigned(s, n->index);
        break;
    case A_TTY_UEVENT:
        text_string(s, "MAJOR=4\nMINOR=");
        text_unsigned(s, n->index);
        text_string(s, "\nDEVNAME=tty");
        text_unsigned(s, n->index);
        break;
    case A_DMI:
        text_string(s, platform_dmi()->values[n->index]);
        break;
    case A_CPUSET: {
        bool first = true;
        for (uint32_t i = 0; i < smp_cpu_count(); ++i) {
            if (n->index < 2 && smp_cpu_online(i) != (n->index == 0))
                continue;
            if (!first)
                text_string(s, ",");
            text_unsigned(s, i);
            first = false;
        }
        break;
    }
    case A_CPU_ONLINE:
        text_unsigned(s, smp_cpu_online(n->index));
        break;
    case A_PACKAGE:
        text_unsigned(s, cpu->package_id);
        break;
    case A_CORE:
        text_unsigned(s, cpu->core_id);
        break;
    case A_SIBLINGS:
    case A_PACKAGE_LIST: {
        bool first = true;
        for (uint32_t i = 0; i < smp_cpu_count(); ++i) {
            const struct cpu_inventory *other = cpu_inventory_get(i);
            if (!other || !smp_cpu_online(i) || cpu->package_id != other->package_id ||
                (n->attr == A_SIBLINGS && cpu->core_id != other->core_id))
                continue;
            if (!first)
                text_string(s, ",");
            text_unsigned(s, i);
            first = false;
        }
        break;
    }
    case A_PCI_VENDOR:
        text_string(s, "0x");
        text_hex(s, pci->vendor_id, 4);
        break;
    case A_PCI_DEVICE:
        text_string(s, "0x");
        text_hex(s, pci->device_id, 4);
        break;
    case A_PCI_CLASS:
        text_string(s, "0x");
        text_hex(s, (pci->class_code << 16) | (pci->subclass << 8) | pci->prog_if, 6);
        break;
    case A_PCI_REV:
        text_string(s, "0x");
        text_hex(s, pci->revision, 2);
        break;
    case A_PCI_SUBVENDOR:
    case A_PCI_SUBDEVICE: {
        uint32_t v = sys_pci_subsystem(n);
        text_string(s, "0x");
        text_hex(s, n->attr == A_PCI_SUBVENDOR ? v & 65535 : v >> 16, 4);
        break;
    }
    case A_PCI_ALIAS: {
        uint32_t sub = sys_pci_subsystem(n);
        text_string(s, "pci:v");
        sys_hex_upper(s, pci->vendor_id, 8);
        text_string(s, "d");
        sys_hex_upper(s, pci->device_id, 8);
        text_string(s, "sv");
        sys_hex_upper(s, sub & 65535, 8);
        text_string(s, "sd");
        sys_hex_upper(s, sub >> 16, 8);
        text_string(s, "bc");
        sys_hex_upper(s, pci->class_code, 2);
        text_string(s, "sc");
        sys_hex_upper(s, pci->subclass, 2);
        text_string(s, "i");
        sys_hex_upper(s, pci->prog_if, 2);
        break;
    }
    case A_PCI_CONFIG:
        for (uint32_t i = 0; i < 256; i += 4) {
            uint32_t value = sys_pci_config(n, (uint8_t)i);
            text_bytes(s, &value, 4);
        }
        return;
    case A_PCI_UEVENT:
        text_string(s, "PCI_CLASS=");
        sys_hex_upper(s, (pci->class_code << 16) | (pci->subclass << 8) | pci->prog_if, 6);
        text_string(s, "\nPCI_ID=");
        sys_hex_upper(s, pci->vendor_id, 4);
        text_string(s, ":");
        sys_hex_upper(s, pci->device_id, 4);
        {
            uint32_t sub = sys_pci_subsystem(n);
            char slot[RELIEFOS_FS_PATH_LEN];
            text_string(s, "\nPCI_SUBSYS_ID=");
            sys_hex_upper(s, sub & 65535u, 4);
            text_string(s, ":");
            sys_hex_upper(s, sub >> 16, 4);
            text_string(s, "\nPCI_SLOT_NAME=");
            sys_pci_path(slot, "", n->index, "");
            text_string(s, slot);
            text_string(s, "\nMODALIAS=pci:v");
            sys_hex_upper(s, pci->vendor_id, 8);
            text_string(s, "d");
            sys_hex_upper(s, pci->device_id, 8);
            text_string(s, "sv");
            sys_hex_upper(s, sub & 65535u, 8);
            text_string(s, "sd");
            sys_hex_upper(s, sub >> 16, 8);
            text_string(s, "bc");
            sys_hex_upper(s, pci->class_code, 2);
            text_string(s, "sc");
            sys_hex_upper(s, pci->subclass, 2);
            text_string(s, "i");
            sys_hex_upper(s, pci->prog_if, 2);
        }
        break;
    case A_FB_NAME:
        text_string(s, fb->backend == FRAMEBUFFER_BACKEND_BOCHS_VBE ? "bochs-vbe"
                                                                  : "firmware-framebuffer");
        break;
    case A_FB_DEV:
        text_string(s, "29:0");
        break;
    case A_FB_UEVENT:
        text_string(s, "MAJOR=29\nMINOR=0\nDEVNAME=fb0");
        break;
    case A_FB_SIZE:
        text_unsigned(s, fb->width);
        text_string(s, ",");
        text_unsigned(s, fb->height);
        break;
    case A_FB_BPP:
        text_unsigned(s, fb->bpp);
        break;
    case A_FB_STRIDE:
        text_unsigned(s, fb->pitch);
        break;
    case A_FB_MODES:
        text_unsigned(s, fb->width);
        text_string(s, "x");
        text_unsigned(s, fb->height);
        break;
    case A_CONNECTED:
    case A_ENABLED:
    case A_DRM_MODES:
    case A_DRM_EDID: {
        struct graphics_connector_info info;
        if(graphics_service_connector_info(n->index,&info))return;
        if(n->attr==A_CONNECTED)text_string(s,info.connected ? "connected" : "disconnected");
        else if(n->attr==A_ENABLED)text_string(s,info.enabled ? "enabled" : "disabled");
        else if(n->attr==A_DRM_EDID){text_bytes(s,info.edid,info.edid_size);return;}
        else {
            for(unsigned i=0;i<info.mode_count;++i) {
                text_unsigned(s,info.widths[i]);text_string(s,"x");
                text_unsigned(s,info.heights[i]);text_string(s,"\n");
            }
            return;
        }
        break;
    }
    case A_BLOCK_NUMBER:
        text_unsigned(s, n->value);
        break;
    case A_BLOCK_TEXT:
        text_string(s, n->target);
        break;
    case A_DRM_DEV:
        text_string(s, "226:0");
        break;
    case A_DRM_UEVENT:
        text_string(s, "MAJOR=226\nMINOR=0\nDEVNAME=dri/card0\nDEVTYPE=drm_minor");
        break;
    case A_DRM_RENDER_DEV:
        text_string(s, "226:128");
        break;
    case A_DRM_RENDER_UEVENT:
        text_string(s,
                    "MAJOR=226\nMINOR=128\nDEVNAME=dri/renderD128\n"
                    "DEVTYPE=drm_minor");
        break;
    case A_INPUT:
        sysfs_input_value(n, s);
        return;
#ifdef CONFIG_ACPI_LAPTOP_POWER
    case A_POWER_SUPPLY:
        sysfs_power_supply_value(n, s);
        return;
#endif
    case A_POWER_CONTROL: {
        uint32_t read = 0;
        if (!power_sysfs_read(n->path, s->offset, s->buffer, s->capacity, &read))
            s->written += read;
        return;
    }
    default:
        return;
    }
    text_string(s, "\n");
}
struct sys_request {
    const char *path;
    struct storage_node *node;
    struct text_stream stream;
    bool read, link;
};
/** @brief Match a pathname and perform lookup/read/readlink on that exact object. */
static int sys_match(const struct sys_node *n, void *context)
{
    struct sys_request *r = context;
    if (__builtin_strcmp(n->path, r->path))
        return 0;
    uint32_t type = n->attr == A_DIR    ? RELIEFOS_FS_TYPE_DIR
                    : n->attr == A_LINK ? RELIEFOS_FS_TYPE_SYMLINK
                                        : RELIEFOS_FS_TYPE_FILE;
    if (r->node)
        *r->node = (struct storage_node){.type = type,
                                         .flags = STORAGE_NODE_FLAG_PROC | STORAGE_NODE_FLAG_SYSFS,
                                         .size = n->attr == A_ACPI_TABLE ? n->value
                                                 : n->attr == A_PCI_CONFIG ? 256
                                                 : type == RELIEFOS_FS_TYPE_FILE ? 4096
                                                 : n->attr == A_LINK ? __builtin_strlen(n->target)
                                                                     : 0};
    if (r->link) {
        if (n->attr != A_LINK)
            return -22;
        text_string(&r->stream, n->target);
    } else if (r->read) {
        if (n->attr == A_ERROR)
            return -(int)n->value;
        if (n->attr == A_DIR)
            return -21;
        if (n->attr == A_LINK)
            return -22;
        if(n->attr==A_MODULE_PARAMETER) {
            int rc=module_parameter_read(n->target,n->parameter,r->stream.offset,r->stream.buffer,r->stream.capacity,&r->stream.written);
            return rc ? rc : 1;
        }
        if (n->attr == A_ACPI_TABLE)
            text_bytes(&r->stream, n->target, n->value);
        else
            sys_value(n, &r->stream);
    }
    return 1;
}
/** @brief Resolve a generated sysfs node without following its final link. */
int sysfs_lookup_instance(void *instance, const char *path, struct storage_node *out)
{
    struct sys_request r = {.path = path, .node = out};
    int ret = sys_walk(((struct sysfs_instance *)instance)->net_ns, path, sys_match, &r);
    return ret == 1 ? 0 : ret < 0 ? ret : -2;
}
/** @brief Read a bounded attribute range; caller holds the kernel execution lock. */
int sysfs_read_instance(void *instance, const char *path, uint64_t offset, void *buffer, uint32_t length, uint32_t *out_read)
{
    if (out_read)
        *out_read = 0;
    if (!buffer && length)
        return -22;
    struct sys_request r = {
        .path = path, .read = true, .stream = {.offset = offset, .buffer = buffer, .capacity = length}};
    int ret = sys_walk(((struct sysfs_instance *)instance)->net_ns, path, sys_match, &r);
    if (out_read && ret == 1)
        *out_read = r.stream.written;
    return ret == 1 ? 0 : ret < 0 ? ret : -2;
}
/** @brief Return truncated symlink bytes, without terminating NUL. */
int sysfs_readlink_instance(void *instance, const char *path, char *buffer, uint32_t capacity)
{
    if (!buffer || !capacity)
        return -22;
    struct sys_request r = {
        .path = path, .link = true, .stream = {.buffer = buffer, .capacity = capacity}};
    int ret = sys_walk(((struct sysfs_instance *)instance)->net_ns, path, sys_match, &r);
    return ret == 1 ? (int)r.stream.written : ret < 0 ? ret : -2;
}
struct sys_directory {
    const char *path;
    uint32_t length;
    uint64_t skip;
    struct reliefos_dir_entry *entry;
};
/** @brief Select one immediate child, excluding grandchildren and the parent itself. */
static int sys_child(const struct sys_node *n, void *context)
{
    struct sys_directory *d = context;
    if (__builtin_strncmp(n->path, d->path, d->length) || n->path[d->length] != '/')
        return 0;
    const char *name = n->path + d->length + 1;
    if (!*name)
        return 0;
    for (const char *p = name; *p; ++p)
        if (*p == '/')
            return 0;
    if (d->skip) {
        --d->skip;
        return 0;
    }
    *d->entry = (struct reliefos_dir_entry){.type = n->attr == A_DIR    ? RELIEFOS_FS_TYPE_DIR
                                                  : n->attr == A_LINK ? RELIEFOS_FS_TYPE_SYMLINK
                                                                      : RELIEFOS_FS_TYPE_FILE};
    __builtin_memcpy(d->entry->name, name, __builtin_strlen(name) + 1);
    return 1;
}
/** @brief Enumerate exactly the same immediate children visible to lookup. */
int sysfs_readdir_instance(void *instance, const char *path, uint64_t *offset, struct reliefos_dir_entry *entry)
{
    if (!path || !offset || !entry)
        return -22;
    struct storage_node node;
    int ret = sysfs_lookup_instance(instance, path, &node);
    if (ret < 0)
        return ret;
    if (node.type != RELIEFOS_FS_TYPE_DIR)
        return -20;
    struct sys_directory d = {path, (uint32_t)__builtin_strlen(path), *offset, entry};
    ret = sys_walk(((struct sysfs_instance *)instance)->net_ns, path, sys_child, &d);
    if (ret == 1)
        ++*offset;
    return ret;
}

/** @brief Capture the caller's network for the legacy direct inventory API.
 * @return Borrowed current scope, or the permanent initial network before tasks.
 */
static struct sysfs_instance sysfs_current_view(void)
{
    const struct task *task=sched_current_task();
    return (struct sysfs_instance){.net_ns=task ? task->net_ns : NULL};
}

/** @copydoc sysfs_lookup */
int sysfs_lookup(const char *path,struct storage_node *out)
{
    struct sysfs_instance view=sysfs_current_view();
    return sysfs_lookup_instance(&view,path,out);
}

/** @copydoc sysfs_read */
int sysfs_read(const char *path,uint64_t offset,void *buffer,uint32_t capacity,uint32_t *read)
{
    struct sysfs_instance view=sysfs_current_view();
    return sysfs_read_instance(&view,path,offset,buffer,capacity,read);
}

/** @copydoc sysfs_readlink */
int sysfs_readlink(const char *path,char *buffer,uint32_t capacity)
{
    struct sysfs_instance view=sysfs_current_view();
    return sysfs_readlink_instance(&view,path,buffer,capacity);
}

/** @copydoc sysfs_readdir */
int sysfs_readdir(const char *path,uint64_t *cursor,struct reliefos_dir_entry *entry)
{
    struct sysfs_instance view=sysfs_current_view();
    return sysfs_readdir_instance(&view,path,cursor,entry);
}
