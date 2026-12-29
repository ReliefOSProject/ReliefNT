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
    if(disk->transport==STORAGE_TRANSPORT_MAPPER) {
        if(partition_index!=-1)return -ENOENT;
        if(storage_path_append_text(out,capacity,&position,"/dev/dm-"))return -EINVAL;
        return storage_path_append_u32(out,capacity,&position,disk->name_index);
    }
    if (disk->disk_name[0]) {
        if (storage_path_append_text(out,capacity,&position,"/dev/") ||
            storage_path_append_text(out,capacity,&position,disk->disk_name)) return -EINVAL;
    } else if(disk->transport==STORAGE_TRANSPORT_MEMORY) {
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
        if (position && out[position - 1] >= '0' && out[position - 1] <= '9' &&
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
 * @param disk_id Resolved inventory index. @param partition Resolved partition index.
 * @return Zero for a ready native root, or negative partition/filesystem errno.
 * BSP boot-only, before concurrent I/O. Restores active selection on failure;
 * success retains native filesystem state, never a namespace pathname.
 */
static int storage_try_mount_root(uint32_t disk_id, int32_t partition)
{
    struct storage_volume *root = &g_volumes[STORAGE_VOLUME_ROOT];
    struct storage_volume *old = g_active_volume;
    uint64_t first_lba, sectors;
    int ret = storage_disk_block_info(disk_id, partition, &first_lba, &sectors);
    if (ret) return ret;
    struct install_disk_state *disk = &g_install_disks[disk_id];
    storage_destroy_volume(root);
    storage_memzero(root, sizeof(*root));
    root->volume_id = STORAGE_VOLUME_ROOT;
    ret=storage_volume_from_install_disk(root,disk);
    if(ret)return ret;
    if (disk->flags & BLOCK_DEVICE_READ_ONLY) root->mount_flags |= MS_RDONLY;
    g_active_volume = root;
    root->source_partition_index = (uint32_t)partition;
    root->ext2_start_lba = first_lba;
    root->ext2_sector_count = sectors;
    root->ext_device = storage_block_rdev(STORAGE_BLOCK_VOLUME_ID(disk_id, partition));
    ret = storage_mount_ext_family(root);
    if (!ret) {
        root->ready = true;
        disk->boot_root = 1;
        console_info("[reliefnt] storage ready transport=%s pci=%u:%u.%u unit=%u root=%s\n",
                       storage_transport_name(disk->transport),
                       disk->bus, disk->slot, disk->function,
                       disk->transport == STORAGE_TRANSPORT_NVME ? disk->nvme_nsid : disk->port,
                       storage_root_filesystem_name());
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

/** @brief Mount the GPT partition selected by the boot command line. */
void storage_mount_boot_root(const struct boot_info *boot)
{
    storage_boot_reset();
    uint32_t disk;
    int32_t partition;
    int rc = storage_boot_root_select(boot ? boot->cmdline : NULL, &disk, &partition);
    if (!rc) rc = storage_try_mount_root(disk, partition);
    if (rc) console_error("[reliefnt] root=PARTUUID mount failed status=%d\n", rc);
}
