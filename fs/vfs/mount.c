#include "../../block/core/storage_internal.h"
#include <reliefnt/mm.h>
#include <reliefnt/paging.h>

/** @brief Retire unpublished discovery instances before a boot-only reset.
 * @return None. BSP boot setup only, before namespace/inode users; no callback
 * lock is held and every native destructor runs before its code pin drops.
 */
static void storage_boot_drop_instances(void)
{
    for(uint32_t i=0;i<STORAGE_MAX_VOLUMES;++i)storage_destroy_volume(&g_volumes[i]);
}

static int storage_path_append_u32(char *path, uint32_t capacity, uint32_t *position,
                                   uint32_t value)
{
    char digits[10];
    uint32_t count = 0;
    if (!path || !position || *position >= capacity) {
        return -22;
    }
    do {
        digits[count++] = (char)('0' + value % 10u);
        value /= 10u;
    } while (value && count < sizeof(digits));
    while (count) {
        if (*position + 1 >= capacity) {
            return -22;
        }
        path[(*position)++] = digits[--count];
    }
    path[*position] = 0;
    return 0;
}

static int storage_path_append_text(char *path, uint32_t capacity, uint32_t *position,
                                    const char *text)
{
    if (!path || !position || !text) return -22;
    while (*text) {
        if (*position + 1u >= capacity) return -22;
        path[(*position)++] = *text++;
    }
    path[*position] = 0;
    return 0;
}

static int storage_append_disk_suffix(char *out, uint32_t capacity, uint32_t *position,
                                    uint32_t index)
{
    char letters[8];
    uint32_t count = 0;
    for (;;) {
        if (count >= sizeof(letters)) return -22;
        letters[count++] = (char)('a' + (index % 26u));
        if (index < 26u) break;
        index = index / 26u - 1u;
    }
    while (count) {
        if (*position + 1u >= capacity) return -22;
        out[(*position)++] = letters[--count];
    }
    out[*position] = 0;
    return 0;
}

/** @brief Format a standard name from immutable core disk/optical identity.
 * @param disk_id Reserved disk slot or flagged optical minor.
 * @param partition_index GPT slot, or -1 for a whole device (required for sr).
 * @param out Writable capacity-byte output. @param capacity Nonzero bytes.
 * @return Zero or -ENOENT/-EINVAL. Execution ownership; observes scalar records
 * without allocation, provider callback, hardware access or code reference.
 * Legacy endpoint hints may reuse unused names; USB replug receives a new
 * dynamic name, while old inode dev_t stays unchanged.
 */
int storage_disk_device_name(uint32_t disk_id, int32_t partition_index,
                             char *out, uint32_t capacity)
{
    const struct install_disk_state *disk;
    uint32_t position = 0;
    if(disk_id&STORAGE_BLOCK_OPTICAL_BIT) {
        if(partition_index!=-1 || !out || !capacity)return -2;
        out[0]=0;
        if(storage_path_append_text(out,capacity,&position,"/dev/sr"))return -22;
        return storage_path_append_u32(out,capacity,&position,disk_id&~STORAGE_BLOCK_OPTICAL_BIT);
    }
    if (!out || capacity == 0 || disk_id >= g_install_disk_count ||
        partition_index < -1 || partition_index >= (int32_t)RELIEFOS_DISK_MAX_PARTITIONS ||
        !g_install_disks[disk_id].present) return -2;
    disk = &g_install_disks[disk_id];
    out[0] = 0;
    if(disk->transport==STORAGE_TRANSPORT_MEMORY) {
        if(partition_index!=-1)return -2;
        if(storage_path_append_text(out,capacity,&position,"/dev/ram") ||
           storage_path_append_u32(out,capacity,&position,disk->name_index))return -22;
    } else if (disk->transport == STORAGE_TRANSPORT_NVME) {
        if (storage_path_append_text(out, capacity, &position, "/dev/nvme") < 0 ||
            storage_path_append_u32(out, capacity, &position,
                                    disk->nvme_controller_index) < 0 ||
            storage_path_append_text(out, capacity, &position, "n") < 0 ||
            storage_path_append_u32(out, capacity, &position, disk->nvme_nsid) < 0)
            return -22;
    } else {
        const char *prefix = disk->transport == STORAGE_TRANSPORT_VIRTIO ? "/dev/vd" : "/dev/sd";
        if (storage_path_append_text(out, capacity, &position, prefix) < 0 ||
            storage_append_disk_suffix(out, capacity, &position,
                                     disk->name_index) < 0)
            return -22;
    }
    if (partition_index >= 0) {
        if (disk->transport == STORAGE_TRANSPORT_NVME &&
            storage_path_append_text(out, capacity, &position, "p") < 0)
            return -22;
        if (storage_path_append_u32(out, capacity, &position,
                                    (uint32_t)partition_index + 1u) < 0)
            return -22;
    }
    return 0;
}

/** @brief Resolve a standard device basename to its current admitted identity.
 * @param name Borrowed NUL-terminated basename without /dev prefix.
 * @param disk_id Required stable inventory/optical ID output, valid on success.
 * @param partition_index Required GPT index/whole-device selector output.
 * @return Zero or negative input/metadata allocation/registry errno. Execution
 * ownership; refresh may grow core metadata outside registry locks, never does
 * native I/O or leaves a provider pointer/reference in the returned identity.
 */
int storage_parse_block_name(const char *name, uint32_t *disk_id,
                             int32_t *partition_index)
{
    char candidate[RELIEFOS_FS_PATH_LEN];
    if (!name || !disk_id || !partition_index) return -22;
    int refreshed=storage_refresh_disks();
    for (uint32_t i = 0; i < g_install_disk_count; ++i) {
        for (int32_t part = -1; part < (int32_t)RELIEFOS_DISK_MAX_PARTITIONS; ++part) {
            if (storage_disk_device_name(i, part, candidate, sizeof(candidate)) < 0) continue;
            if (!storage_text_eq(name, candidate + 5)) continue;
            *disk_id = i;
            *partition_index = part;
            return 0;
        }
    }
    uint64_t cursor=0;uint32_t optical;int rc;
    while((rc=storage_optical_next(&cursor,&optical))>0) {
        if(!storage_disk_device_name(optical,-1,candidate,sizeof(candidate)) && storage_text_eq(name,candidate+5)) {
            *disk_id=optical;*partition_index=-1;return 0;
        }
    }
    if(rc<0)return rc;
    return refreshed ? refreshed : -22;
}

/**
 * @brief Discover the reserved ESP instance using the runtime root's transport.
 * @return Zero with a ready native FAT instance or negative discovery/mount errno.
 * Boot-only, before concurrent I/O; restores active-volume selection. Copies
 * geometry, never journal ownership. The initial VFS graph attaches /boot later.
 */
static int storage_mount_runtime_boot(void)
{
    struct storage_volume *root = &g_volumes[STORAGE_VOLUME_ROOT];
    struct storage_volume *boot = &g_volumes[STORAGE_VOLUME_BOOT];
    struct storage_volume *old = g_active_volume;
    int ret;
    if (!root->ready || root->transport == 0 || root->esp_sector_count == 0) {
        return -2;
    }
    storage_destroy_volume(boot);
    storage_memzero(boot, sizeof(*boot));
    ret=storage_volume_from_install_disk(boot,&g_install_disks[root->source_disk_id]);
    if(ret)return ret;
    boot->esp_start_lba=root->esp_start_lba;boot->esp_sector_count=root->esp_sector_count;
    boot->esp_device=root->esp_device;
    boot->mount_flags = root->mount_flags & MS_RDONLY;
    __builtin_memcpy(boot->esp_unique_guid,root->esp_unique_guid,sizeof(boot->esp_unique_guid));
    /* Copy transport geometry, never ownership of the root journal. */
    storage_memzero(&boot->ext4, sizeof(boot->ext4));
    boot->read_only_reason = STORAGE_EXT4_READ_ONLY_NONE;
    boot->volume_id = STORAGE_VOLUME_BOOT;
    boot->ready = false;
    boot->filesystem = STORAGE_FILESYSTEM_NONE;
    boot->data_partition_mount = 0;
    g_active_volume = boot;
    ret = storage_mount_filesystem(boot,"vfat");
    if (ret == 0) {
        boot->ready = true;
    } else {
        storage_destroy_volume(boot);
        storage_memzero(boot, sizeof(*boot));
    }
    g_active_volume = old;
    storage_cache_invalidate();
    return ret;
}

/** @brief Select an ext-family root provider from bounded feature metadata.
 * @param root Exclusive unpublished native context with ext partition geometry.
 * @return Zero with an instance-owned provider reference or negative errno.
 * BSP boot execution only; the caller retains its block provider before the
 * bounded probe. Filesystem admission precedes full parsing and journal I/O.
 */
static int storage_mount_ext_family(struct storage_volume *root)
{
    if (!root || root->ext_sector_count <= 2 || root->ext_start_lba > UINT64_MAX - 2)
        return -EINVAL;
    uint8_t super[512];
    int rc = storage_read_device(root, root->ext_start_lba + 2, 1, super);
    if (rc) return rc;
    if (super[56] != 0x53 || super[57] != 0xef) return -EINVAL;
    uint32_t features[3];
    storage_memcpy(features, super + 92, sizeof(features));
    enum storage_ext_format format = storage_ext_detect_format(features[0], features[1], features[2]);
    const char *name = format == STORAGE_EXT_FORMAT_EXT3 ? "ext3" :
        format == STORAGE_EXT_FORMAT_EXT2 ? "ext2" : "ext4";
    rc = storage_mount_filesystem(root, name);
    if ((rc == -ENOENT || rc == -ENODEV) && format != STORAGE_EXT_FORMAT_EXT4)
        rc = storage_mount_filesystem(root, "ext4");
    return rc;
}

/**
 * @brief Probe one borrowed discovered disk as the reserved runtime-root instance.
 * @param disk Required persistent transport record; remains owned by discovery.
 * @return Zero for a ready native root, or negative partition/filesystem errno.
 * BSP boot-only, before concurrent I/O. Restores active selection on failure;
 * success retains native filesystem state, never a namespace pathname.
 */
static int storage_try_mount_root_disk(struct install_disk_state *disk)
{
    struct storage_volume *root = &g_volumes[STORAGE_VOLUME_ROOT];
    struct storage_volume *old = g_active_volume;
    int ret;
    if (!disk || !disk->present) {
        return -22;
    }
    storage_destroy_volume(root);
    storage_memzero(root, sizeof(*root));
    root->volume_id = STORAGE_VOLUME_ROOT;
    ret=storage_volume_from_install_disk(root,disk);
    if(ret)return ret;
    if (disk->flags & BLOCK_DEVICE_READ_ONLY) root->mount_flags |= MS_RDONLY;
    g_active_volume = root;
    ret = gpt_find_esp();
    if (ret == 0) {
        if (root->exfat_start_lba) {
            /* A named exFAT root is authoritative. Never silently mount the
             * ESP as / when its metadata is corrupt: that hides the real
             * failure and starts an incomplete system. */
            console_info("[reliefnt] attempting exFAT mount lba=%llu sectors=%u\n",
                           (unsigned long long)root->exfat_start_lba,
                           (unsigned int)root->exfat_sector_count);
            ret = storage_mount_filesystem(root,"exfat");
            console_log(ret < 0 ? CONSOLE_LOG_WARN : CONSOLE_LOG_INFO,
                        "[reliefnt] exfat_mount returned %d\n", ret);
            if (ret < 0 && root->ext_start_lba) {
                ret = storage_mount_ext_family(root);
            }
        } else if (root->ext_start_lba) {
            ret = storage_mount_ext_family(root);
        } else {
            /* A GPT disk with an ESP but no recognized root must fail
             * explicitly. Mounting the ESP as / leaves a seemingly bootable
             * system with no /system tree and hides the real storage error. */
            console_warn("[reliefnt] GPT root filesystem not identified; refusing ESP fallback\n");
            ret = -2;
        }
    }
    if (ret == 0) {
        root->ready = true;
        if (storage_mount_runtime_boot() < 0) {
            console_warn("[reliefnt] storage boot ESP mount unavailable\n");
        }
        disk->boot_root = 1;
        console_info("[reliefnt] storage ready transport=%s pci=%u:%u.%u unit=%u root=%s\n",
                       storage_transport_name(disk->transport),
                       disk->bus, disk->slot, disk->function,
                       disk->transport == STORAGE_TRANSPORT_NVME ? disk->nvme_nsid : disk->port,
                       root->filesystem == STORAGE_FILESYSTEM_EXFAT ? "exfat" :
                       (root->filesystem == STORAGE_FILESYSTEM_EXT4 ? "ext4" :
                        root->filesystem == STORAGE_FILESYSTEM_EXT3 ? "ext3" :
                        (root->filesystem == STORAGE_FILESYSTEM_EXT2 ? "ext2" : "fat32")));
    } else {
        /* Failed root mount: release the ext4 state and its caches before
         * the volume slot is reused; g_active_volume is restored below. */
        storage_destroy_volume(root);
        storage_memzero(root, sizeof(*root));
    }
    g_active_volume = old;
    storage_cache_invalidate();
    return ret;
}

/** @brief Retire unpublished boot volumes and reset storage execution state.
 * @return None. BSP exclusive setup before namespace/inode/task users. Runs
 * each native destructor before releasing code/device ownership and refreshes
 * scalar inventory without selecting a root, probing hardware or resetting
 * controllers. No graph/module callback lock spans cleanup or allocation.
 */
void storage_boot_reset(void)
{
    storage_boot_drop_instances();
    storage_memzero(g_volumes,sizeof(g_volumes));
    storage_disk_block_cache_reset();storage_refresh_disks();
    g_devfs_enabled=1;
    storage_io_async_context=false;storage_io_write_started=false;
    g_active_volume=&g_volumes[0];storage_cache_invalidate();
}

/** @brief Discover a direct-boot root and optical mounts from registered devices.
 * @return None. BSP exclusive setup before namespace/inode users. Resets only
 * unpublished storage instances, never controllers. Every successful parser
 * retains independent code/device ownership, no registry lock spans disk I/O.
 */
void storage_init(void)
{
    storage_boot_reset();
    bool explicit_root=storage_boot_root_requested(),root_ready=false;
    if(explicit_root) {
        int selected=storage_boot_root_select();
        if(selected>=0) {
            storage_boot_root_filter_enable(true);
            root_ready=storage_try_mount_root_disk(&g_install_disks[selected])==0;
            storage_boot_root_filter_enable(false);
        }
        if(!root_ready)console_error("[reliefnt] explicit root selection failed status=%d; refusing automatic fallback\n",selected<0 ? selected : -2);
    } else for(uint32_t i=0;i<g_install_disk_count && !root_ready;++i)
        if(g_install_disks[i].present)root_ready=storage_try_mount_root_disk(&g_install_disks[i])==0;
    uint64_t cursor=0;struct block_device_ref ref={0};uint32_t slot=STORAGE_VOLUME_DYNAMIC_FIRST;
    while(slot<STORAGE_MAX_VOLUMES && !block_device_next(&cursor,&ref)) {
        struct block_device_info info;
        if(!block_device_info(&ref,&info) && (info.flags&BLOCK_DEVICE_OPTICAL)) {
            struct storage_volume *volume=&g_volumes[slot];
            struct install_disk_state disk={.present=true,.device=info.device};
            volume->volume_id=slot;
            volume->source_disk_id=STORAGE_BLOCK_OPTICAL_BIT|(info.device&255u)|((info.device>>12)&0xfffff00u);
            volume->source_partition_index=UINT32_MAX;
            int rc=storage_volume_from_install_disk(volume,&disk);
            if(!rc)rc=storage_mount_filesystem(volume,"iso9660");
            if(!rc){volume->ready=true;++slot;}
            else {storage_destroy_volume(volume);*volume=(struct storage_volume){0};}
        }
        block_device_put(&ref);
    }
    g_active_volume=&g_volumes[0];
    if(!root_ready)console_error("[reliefnt] no registered GPT root filesystem found\n");
}

bool storage_try_direct_root(const struct boot_info *boot)
{
    storage_boot_root_configure(boot ? boot->cmdline : NULL);
    if (!storage_boot_root_requested()) return false;
    storage_init();
    if (g_volumes[STORAGE_VOLUME_ROOT].ready &&
        g_volumes[STORAGE_VOLUME_ROOT].filesystem == STORAGE_FILESYSTEM_EXT4)
        return true;
    storage_boot_reset();
    return false;
}

/**
 * @brief Probe the physical root when neither initramfs nor direct root is selected.
 * @param boot Decoded Multiboot handoff, or NULL to use the default discovery.
 */
void storage_mount_boot_root(const struct boot_info *boot)
{
    storage_boot_root_configure(boot ? boot->cmdline : NULL);
    storage_init();
    console_info("[reliefnt] storage boot root from probed disks fs=%s\n",
                 storage_root_filesystem_name());
}
