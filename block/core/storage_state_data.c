/* Shared storage state, defined exactly once.  block/core/storage_types.h
 * declares these extern so every storage module can be an independent
 * translation unit instead of sharing one copy per file. The in-memory
 * volume index has no dependency on block I/O, which host fixtures can fake. */
#include <reliefnt/export.h>
#include <linux/errno.h>
#include "storage_core_api.h"

struct storage_volume g_volumes[STORAGE_MAX_VOLUMES];
struct storage_volume g_shmem_volume;
struct storage_volume *g_active_volume = &g_volumes[0];

#define STORAGE_RUNTIME_TMPFS_BUCKETS 256u
static struct storage_volume *runtime_tmpfs[STORAGE_RUNTIME_TMPFS_BUCKETS];
/* All access is execution-owned. No ID below this hint is available. */
static uint32_t runtime_tmpfs_hint = STORAGE_RUNTIME_TMPFS_FIRST;
static uint32_t runtime_tmpfs_count;

/** @brief Locate the registry link for a valid runtime tmpfs ID.
 * @param id ID in the runtime tmpfs range.
 * @return Borrowed link containing the instance or the empty insertion point.
 * Execution ownership required, no I/O or allocation.
 */
static struct storage_volume **storage_runtime_tmpfs_link(uint32_t id)
{
    struct storage_volume **link = &runtime_tmpfs[id % STORAGE_RUNTIME_TMPFS_BUCKETS];
    while (*link && (*link)->volume_id != id)
        link = &(*link)->runtime_next;
    return link;
}

/** @copydoc storage_register_runtime_tmpfs */
int storage_register_runtime_tmpfs(struct storage_volume *volume)
{
    if (runtime_tmpfs_count == STORAGE_RUNTIME_TMPFS_LAST - STORAGE_RUNTIME_TMPFS_FIRST + 1)
        return -ENOSPC;
    for (uint32_t id = runtime_tmpfs_hint; id <= STORAGE_RUNTIME_TMPFS_LAST; ++id) {
        struct storage_volume **link = storage_runtime_tmpfs_link(id);
        if (*link) continue;
        volume->volume_id = id;
        volume->runtime_next = NULL;
        *link = volume;
        runtime_tmpfs_hint = id + 1;
        ++runtime_tmpfs_count;
        return 0;
    }
    return -ENOSPC;
}

/** @copydoc storage_unregister_runtime_tmpfs */
void storage_unregister_runtime_tmpfs(struct storage_volume *volume)
{
    uint32_t id = volume->volume_id;
    struct storage_volume **link = storage_runtime_tmpfs_link(id);
    if (*link != volume) return;
    *link = volume->runtime_next;
    --runtime_tmpfs_count;
    if (id < runtime_tmpfs_hint) runtime_tmpfs_hint = id;
}

/** @copydoc storage_mounted_volume */
struct storage_volume *storage_mounted_volume(uint32_t id)
{
    struct storage_volume *volume = NULL;
    if (id < STORAGE_MAX_VOLUMES)
        volume = &g_volumes[id];
    else if (id >= STORAGE_RUNTIME_TMPFS_FIRST && id <= STORAGE_RUNTIME_TMPFS_LAST)
        volume = *storage_runtime_tmpfs_link(id);
    return volume && volume->ready ? volume : NULL;
}

/** @copydoc storage_node_volume */
struct storage_volume *storage_node_volume(const struct storage_node *node)
{
    if (!node) return NULL;
    uint32_t id = node->volume_id;
    if (id >= STORAGE_MAX_VOLUMES && !(node->flags & STORAGE_NODE_FLAG_TMPFS))
        return NULL;
    if (id == STORAGE_SHMEM_VOLUME)
        return g_shmem_volume.ready ? &g_shmem_volume : NULL;
    return storage_mounted_volume(id);
}

bool storage_io_async_context;
bool storage_io_write_started;
uint32_t storage_task_io_owner;

static struct install_disk_state initial_disks[STORAGE_INSTALL_DISK_INITIAL_CAPACITY];
struct install_disk_state *g_install_disks=initial_disks;
uint32_t g_install_disk_capacity=STORAGE_INSTALL_DISK_INITIAL_CAPACITY;
uint32_t g_install_disk_count;
uint8_t g_devfs_enabled = 1;
uint8_t g_installer_root_active;

struct kernel_spinlock storage_transport_lock = KERNEL_SPINLOCK_INIT;

uint8_t storage_scratch[STORAGE_SCRATCH_SECTORS * SECTOR_SIZE]
    __attribute__((aligned(4096)));
uint8_t storage_cluster_buf[64 * SECTOR_SIZE] __attribute__((aligned(4096)));

uint8_t storage_fat_cache_data[STORAGE_FAT_CACHE_SECTORS * SECTOR_SIZE]
    __attribute__((aligned(4096)));
uint8_t storage_read_cache_data[STORAGE_READAHEAD_SECTORS * SECTOR_SIZE]
    __attribute__((aligned(4096)));
uint8_t storage_dir_lookup_cache_data[64 * SECTOR_SIZE]
    __attribute__((aligned(4096)));
uint32_t storage_old_chain[FAT32_MAX_FILE_CLUSTERS];
uint32_t storage_new_chain[FAT32_MAX_FILE_CLUSTERS];

struct storage_sector_cache storage_fat_cache;
struct storage_sector_cache storage_read_cache;
struct storage_cluster_cache storage_dir_lookup_cache;
struct storage_dir_index_entry storage_dir_index[STORAGE_DIR_INDEX_ENTRIES];
uint32_t storage_dir_index_next;
struct storage_write_chain_cache storage_write_chain_cache;
struct storage_dir_iter_cache storage_dir_iter_cache;

const uint8_t esp_guid[16] = {
    0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11,
    0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b,
};

const uint8_t linux_filesystem_guid[16] = {
    0xaf, 0x3d, 0xc6, 0x0f, 0x83, 0x84, 0x72, 0x47,
    0x8e, 0x79, 0x3d, 0x69, 0xd8, 0x47, 0x7d, 0xe4,
};

/* Microsoft Basic Data GUID in GPT's little-endian on-disk byte order. */
const uint8_t basic_data_guid[16] = {
    0xa2, 0xa0, 0xd0, 0xeb, 0xe5, 0xb9, 0x33, 0x44,
    0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7,
};

/* Native filesystem modules share this core-owned interface; CRC/release
 * checks bind it to the exact kernel, without a stable cross-release API. */
EXPORT_SYMBOL(g_active_volume);
EXPORT_SYMBOL(g_volumes);
EXPORT_SYMBOL(storage_cluster_buf);
EXPORT_SYMBOL(storage_dir_iter_cache);
EXPORT_SYMBOL(storage_dir_lookup_cache);
EXPORT_SYMBOL(storage_dir_lookup_cache_data);
EXPORT_SYMBOL(storage_fat_cache);
EXPORT_SYMBOL(storage_fat_cache_data);
EXPORT_SYMBOL(storage_io_async_context);
EXPORT_SYMBOL(storage_io_write_started);
EXPORT_SYMBOL(storage_new_chain);
EXPORT_SYMBOL(storage_old_chain);
EXPORT_SYMBOL(storage_read_cache);
EXPORT_SYMBOL(storage_read_cache_data);
EXPORT_SYMBOL(storage_scratch);
