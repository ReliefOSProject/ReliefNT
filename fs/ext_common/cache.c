#include "../../block/core/storage_internal.h"
#include <reliefnt/storage_context.h>
/* ext4 bounded block caches: fixed-capacity, generation-guarded, lazily
 * allocated.  This file only caches and performs bounded device I/O; it does
 * no on-disk format parsing (see ext_common/internal.h for the entry contract).
 * The four caches are the block / inode / dir / journal eviction domains;
 * this task drives the block domain through the five public functions and
 * manages the other three in lockstep (flush and invalidate), leaving their
 * routing to the later read/write tasks.  Host tests override the capacity
 * macros with -D to exercise eviction at small scale. */

#ifndef EXT4_BLOCK_CACHE_ENTRIES
#define EXT4_BLOCK_CACHE_ENTRIES 512u
#endif
#define EXT4_CACHE_SET_WAYS 64u
#ifndef EXT4_INODE_CACHE_ENTRIES
#define EXT4_INODE_CACHE_ENTRIES 64u
#endif
#ifndef EXT4_DIR_CACHE_ENTRIES
#define EXT4_DIR_CACHE_ENTRIES 32u
#endif
#ifndef EXT4_JOURNAL_CACHE_ENTRIES
#define EXT4_JOURNAL_CACHE_ENTRIES 32u
#endif

struct storage_ext4_cache_entry {
    struct storage_volume *volume;
    uint64_t block;
    uint64_t age;
    uint32_t volume_generation;
    uint8_t valid;
    uint8_t dirty;
    uint8_t pinned;
    uint8_t checksum_ok;
    uint8_t *data;
};

struct ext4_cache_table {
    struct storage_ext4_cache_entry *entries;
    uint64_t age_clock;
    uint32_t limit, capacity;
    uint64_t physical;
    uint32_t pages;
};

struct ext4_cache_set_range {
    uint32_t first, end;
};

static struct ext4_cache_table ext4_cache_tables[] = {
    {.limit = EXT4_BLOCK_CACHE_ENTRIES},
    {.limit = EXT4_INODE_CACHE_ENTRIES},
    {.limit = EXT4_DIR_CACHE_ENTRIES},
    {.limit = EXT4_JOURNAL_CACHE_ENTRIES},
};
#define EXT4_CACHE_TABLE_BLOCK 0
#define EXT4_CACHE_TABLE_COUNT \
    ((uint32_t)(sizeof(ext4_cache_tables) / sizeof(ext4_cache_tables[0])))

/* CPU-only bounded read workspace. Native transports own separate physical DMA
 * backing and copy completed bytes into this pointer, including module BSS.
 * Storage execution ownership keeps it stable across resumable reads. */
static uint8_t ext4_read_dma[EXT4_READAHEAD_BLOCKS * EXT4_MAX_BLOCK_SIZE]
    __attribute__((aligned(4096)));
/* CPU-only speculative bytes share the storage execution owner's lifetime.
 * Keep this separate from ext4_read_dma, whose contents change between runs. */
static uint8_t ext4_read_window[EXT4_READAHEAD_BLOCKS * EXT4_MAX_BLOCK_SIZE];

/* Translates a filesystem block to partition sectors, refusing anything
 * outside the volume's geometry or partition range before touching the
 * device ("bounded I/O"). */
int ext4_cache_block_range(const struct storage_volume *volume, uint64_t block,
                                  uint64_t *out_lba, uint32_t *out_sectors)
{
    uint32_t block_size;
    uint32_t sectors;
    uint64_t offset;

    if (!volume) {
        return -RELIEFOS_EINVAL;
    }
    block_size = volume->ext4.block_size;
    if (block_size < EXT4_MIN_BLOCK_SIZE || block_size > EXT4_MAX_BLOCK_SIZE ||
        (block_size % SECTOR_SIZE) != 0 || block >= volume->ext4.blocks_count) {
        return -RELIEFOS_EINVAL;
    }
    sectors = block_size / SECTOR_SIZE;
    offset = block * (uint64_t)sectors;
    if (offset / sectors != block || offset + sectors > volume->ext_sector_count ||
        volume->ext_start_lba + offset < volume->ext_start_lba) {
        return -RELIEFOS_EINVAL;
    }
    *out_lba = volume->ext_start_lba + offset;
    *out_sectors = sectors;
    return 0;
}

/** @brief Select one eviction set for an exact volume/block key.
 * @param table Allocated cache domain. @param volume Borrowed instance.
 * @param block Filesystem block. @return Half-open range of entry indices.
 */
static struct ext4_cache_set_range ext4_cache_set(const struct ext4_cache_table *table,
                                                 const struct storage_volume *volume, uint64_t block)
{
    uint32_t sets = (table->capacity + EXT4_CACHE_SET_WAYS - 1u) / EXT4_CACHE_SET_WAYS;
    uint64_t key = block ^ (block >> 7) ^ ((uintptr_t)volume >> 6);
    uint32_t first = (uint32_t)(key % sets) * EXT4_CACHE_SET_WAYS;
    uint32_t end = first + EXT4_CACHE_SET_WAYS;
    return (struct ext4_cache_set_range){first, end < table->capacity ? end : table->capacity};
}

static struct storage_ext4_cache_entry *ext4_cache_lookup(struct ext4_cache_table *table,
                                                          const struct storage_volume *volume,
                                                          uint64_t block)
{
    if (!table->entries) {
        return NULL;
    }
    struct ext4_cache_set_range set = ext4_cache_set(table, volume, block);
    for (uint32_t i = set.first; i < set.end; ++i) {
        struct storage_ext4_cache_entry *entry = &table->entries[i];
        if (entry->valid && entry->volume == volume && entry->block == block &&
            entry->volume_generation == volume->mount_generation) {
            return entry;
        }
    }
    return NULL;
}

/** @brief Allocate the selected cache domain's physical backing lazily.
 * @param table Exclusively owned shared cache domain, stable until module exit.
 * @return True when available, false after complete OOM/map rollback. Caller holds
 * storage exclusion; successful ownership is recorded independently of CPU alias.
 */
static bool ext4_cache_ensure(struct ext4_cache_table *table)
{
    if (table->entries) {
        return true;
    }
    /* Keep lookup/alias scans on compact headers and off the payload pages.
     * When contiguous storage is tight, retry with one original-size set. */
    uint32_t count = table->limit;
    for (;;) {
        size_t headers = sizeof(*table->entries) * count;
        size_t bytes = headers + (size_t)count * EXT4_MAX_BLOCK_SIZE;
        uint32_t pages = (uint32_t)((bytes + 4095u) / 4096u);
        uint64_t phys = mm_alloc_pages(pages);
        struct storage_ext4_cache_entry *entries = phys ? mm_phys_to_virt(phys) : NULL;
        if (entries) {
            storage_memzero(entries, headers);
            uint8_t *data = (uint8_t *)entries + headers;
            for (uint32_t i = 0; i < count; ++i)
                entries[i].data = data + (size_t)i * EXT4_MAX_BLOCK_SIZE;
            table->entries = entries;
            table->capacity = count;
            table->physical = phys;
            table->pages = pages;
            return true;
        }
        if (phys) mm_free_pages(phys, pages);
        if (count <= EXT4_CACHE_SET_WAYS) return false;
        count = EXT4_CACHE_SET_WAYS;
    }
}

static int ext4_cache_write_back(const struct storage_volume *volume,
                                 struct storage_ext4_cache_entry *entry)
{
    uint64_t lba;
    uint32_t sectors;
    int ret = ext4_cache_block_range(volume, entry->block, &lba, &sectors);
    if (ret < 0) {
        return ret;
    }
    return storage_write_device(volume, lba, sectors, entry->data);
}

/* Returns the entry holding (volume, block) with fresh device data, or NULL
 * with *err set.  for_write pins the entry until mark_dirty/flush/invalidate.
 * Eviction is LRU by age over unpinned entries; a dirty current-generation
 * victim is written back first, while entries stamped with an older
 * generation are discarded (a newer mount supersedes their contents). */
static struct storage_ext4_cache_entry *ext4_cache_fill(struct ext4_cache_table *table,
                                                        struct storage_volume *volume,
                                                        uint64_t block, bool for_write,
                                                        int *err)
{
    struct storage_ext4_cache_entry *victim = NULL;
    uint64_t lba;
    uint32_t sectors;
    int ret;

    *err = ext4_cache_block_range(volume, block, &lba, &sectors);
    if (*err < 0) {
        return NULL;
    }
    {
        struct storage_ext4_cache_entry *entry = ext4_cache_lookup(table, volume, block);
        if (entry) {
            entry->pinned = entry->pinned || for_write;
            entry->age = ++table->age_clock;
            return entry;
        }
    }
    struct ext4_cache_set_range set = ext4_cache_set(table, volume, block);
    for (uint32_t i = set.first; i < set.end; ++i) {
        struct storage_ext4_cache_entry *entry = &table->entries[i];
        if (!entry->valid) {
            victim = entry;
            break;
        }
        if (!entry->pinned && (!victim || entry->age < victim->age))
            victim = entry;
    }
    if (!victim) {
        /* Capacity is full and every entry is pinned. */

        *err = -RELIEFOS_ENOMEM;
        return NULL;
    }
    if (victim->valid && victim->dirty &&
        victim->volume_generation == victim->volume->mount_generation) {
        ret = ext4_cache_write_back(victim->volume, victim);
        if (ret < 0) {
            *err = ret;
            return NULL;
        }
    }
    ret = storage_ext4_journal_read(volume,block,victim->data) ? 0 :
        storage_read_device(volume, lba, sectors, victim->data);
    if (ret < 0) {
        victim->valid = 0;
        victim->dirty = 0;
        *err = ret;
        return NULL;
    }
    victim->volume = volume;
    victim->block = block;
    victim->volume_generation = volume->mount_generation;
    victim->age = ++table->age_clock;
    victim->valid = 1;
    victim->dirty = 0;
    victim->pinned = for_write ? 1 : 0;
    victim->checksum_ok = 0;
    return victim;
}

int storage_ext4_cache_read(struct storage_volume *volume, uint64_t block, void *out)
{
    struct ext4_cache_table *table = &ext4_cache_tables[EXT4_CACHE_TABLE_BLOCK];
    struct storage_ext4_cache_entry *entry;
    uint64_t lba;
    uint32_t sectors;
    int err;

    if (!out) {
        return -RELIEFOS_EINVAL;
    }
    if (!ext4_cache_ensure(table)) {
        /* ext2_cache convention: allocation failure only disables caching
         * for this I/O. */
        err = ext4_cache_block_range(volume, block, &lba, &sectors);
        if (err < 0) {
            return err;
        }
        if (storage_ext4_journal_read(volume,block,out)) return 0;
        err = storage_read_device(volume, lba, sectors, ext4_read_dma);
        if (!err) storage_memcpy(out, ext4_read_dma, volume->ext4.block_size);
        return err;
    }
    entry = ext4_cache_fill(table, volume, block, false, &err);
    if (!entry) {
        return err;
    }
    storage_memcpy(out, entry->data, volume->ext4.block_size);
    return 0;
}

/* Batch adjacent cache misses, splitting at every cached block so dirty data
 * is never replaced by stale device bytes. Read fill never evicts dirty or
 * pinned entries: pressure only disables read caching for that block. */
static int ext4_cache_read_blocks(struct storage_volume *v, uint64_t first,
                                   uint32_t count, void *out, bool caching)
{
    struct ext4_cache_table *table = &ext4_cache_tables[EXT4_CACHE_TABLE_BLOCK];
    uint64_t lba;
    uint32_t sectors;
    if (!out || !count || !v || first >= v->ext4.blocks_count ||
        count > v->ext4.blocks_count - first) return -RELIEFOS_EINVAL;
    int ret = ext4_cache_block_range(v, first + count - 1, &lba, &sectors);
    if (ret < 0) return ret;
    uint32_t bs = v->ext4.block_size;
    for (uint32_t done = 0; done < count;) {
        struct storage_ext4_cache_entry *entry = ext4_cache_lookup(table, v, first + done);
        if (entry) {
            storage_memcpy((uint8_t *)out + (size_t)done * bs, entry->data, bs);
            entry->age = ++table->age_clock; ++v->ext4.read_cache_hits; ++done;
            continue;
        }
        if (storage_ext4_journal_read(v,first+done,(uint8_t *)out+(size_t)done*bs)) {
            ++v->ext4.read_cache_hits; ++done;
            continue;
        }
        uint32_t run = 1;
        while (run < count - done && run < EXT4_READAHEAD_BLOCKS &&
               !ext4_cache_lookup(table, v, first + done + run) &&
               !storage_ext4_journal_owns(v,first+done+run)) ++run;
        ret = ext4_cache_block_range(v, first + done, &lba, &sectors);
        if (ret < 0) return ret;
        ret = storage_read_device(v, lba, run * sectors, ext4_read_dma);
        if (ret < 0) return ret;
        storage_memcpy((uint8_t *)out + (size_t)done * bs, ext4_read_dma, (size_t)run * bs);
        ++v->ext4.read_commands; v->ext4.read_blocks += run;
        for (uint32_t j = 0; caching && j < run; ++j) {
            struct storage_ext4_cache_entry *victim = NULL;
            struct ext4_cache_set_range set = ext4_cache_set(table, v, first + done + j);
            for (uint32_t i = set.first; i < set.end; ++i) {
                struct storage_ext4_cache_entry *candidate = &table->entries[i];
                if (!candidate->valid) { victim = candidate; break; }
                if (!candidate->pinned && !candidate->dirty &&
                    (!victim || candidate->age < victim->age)) victim = candidate;
            }
            if (!victim) continue;
            victim->volume = v; victim->block = first + done + j;
            victim->volume_generation = v->mount_generation;
            victim->valid = 1; victim->dirty = 0; victim->pinned = 0; victim->checksum_ok = 0;
            victim->age = ++table->age_clock;
            storage_memcpy(victim->data, (uint8_t *)out + (size_t)(done + j) * bs, bs);
        }
        done += run;
    }
    return 0;
}

/** @brief Read filesystem blocks with replay-safe native request boundaries.
 * @param v Mounted volume retaining its exact device reference.
 * @param first First physical filesystem block. @param count Nonzero block count.
 * @param out Writable count*block_size bytes valid during this call only.
 * @param cache_misses Populate the native data cache on a media read. Existing
 * cached and journal data are visible either way.
 * @return Zero or native errno, including -EAGAIN with no retained caller pointer.
 * Storage execution ownership required. An asynchronous miss is one command
 * covering the complete range. Multi-command or mixed cached/uncached ranges
 * temporarily use synchronous context, so an unwind cannot lose a completed
 * prefix or change the pending command's identity after metadata cache churn.
 */
int storage_ext4_read_blocks(struct storage_volume *v, uint64_t first,
                            uint32_t count, void *out, bool cache_misses)
{
    if (!out || !count || !v || first >= v->ext4.blocks_count ||
        count > v->ext4.blocks_count - first) return -RELIEFOS_EINVAL;
    uint64_t lba;
    uint32_t sectors;
    int ret = ext4_cache_block_range(v, first + count - 1, &lba, &sectors);
    if (ret < 0) return ret;
    struct block_device_info info;
    ret = block_device_info(&v->device_ref, &info);
    if (ret < 0) return ret;
    if (info.block_size < SECTOR_SIZE || info.block_size > STORAGE_MAX_LOGICAL_BLOCK ||
        !info.max_blocks) return -RELIEFOS_EOPNOTSUPP;
    struct ext4_cache_table *table = &ext4_cache_tables[EXT4_CACHE_TABLE_BLOCK];
    bool caching = cache_misses && ext4_cache_ensure(table);
    /* A replay restarts at first, potentially after inode/extent lookups evict
     * earlier data. Cache capacity alone cannot guarantee prefix residency.
     * Only an entirely uncached single command has a stable retry identity. */
    uint32_t factor = info.block_size / SECTOR_SIZE;
    uint64_t first_lba = lba - (uint64_t)(count - 1) * sectors;
    uint64_t total = (uint64_t)count * sectors;
    bool synchronous = first_lba % factor || total % factor || total / factor > info.max_blocks ||
        count > EXT4_READAHEAD_BLOCKS;
    if (!synchronous && count > 1) {
        bool first_cached = ext4_cache_lookup(table, v, first) || storage_ext4_journal_owns(v, first);
        for (uint32_t i = 1; !synchronous && i < count; ++i) {
            bool cached = ext4_cache_lookup(table, v, first + i) || storage_ext4_journal_owns(v, first + i);
            synchronous = cached != first_cached;
        }
    }
    struct storage_io_context saved;
    if (synchronous) storage_kernel_context_enter(&saved);
    ret = ext4_cache_read_blocks(v, first, count, out, caching);
    if (synchronous) storage_kernel_context_leave(&saved);
    return ret;
}

/** @brief Read filesystem blocks and retain clean misses in the native cache. */
int storage_ext4_cache_read_blocks(struct storage_volume *v, uint64_t first,
                                   uint32_t count, void *out)
{ return storage_ext4_read_blocks(v, first, count, out, true); }

/** @copydoc storage_ext4_cache_read_window */
int storage_ext4_cache_read_window(struct storage_volume *v, uint64_t first,
                                   uint32_t count, uint32_t window, void *out)
{
    struct ext4_cache_table *table = &ext4_cache_tables[EXT4_CACHE_TABLE_BLOCK];
    if (!v || !v->ext4.block_size || !count || window < count ||
        window > sizeof(ext4_read_window) / v->ext4.block_size || !out)
        return -RELIEFOS_EINVAL;
    /* A hit consumes the previous window without advancing its tail. Only
     * misses start a window, bounding speculative I/O for sequential faults. */
    if (window > count && !storage_async_can_yield() && ext4_cache_ensure(table) &&
        table->capacity >= window && !ext4_cache_lookup(table, v, first) &&
        !storage_ext4_journal_owns(v, first)) {
        /* Keep random misses small. A preceding resident block suggests
         * sequential access, so allow the full validated extent window. */
        uint32_t initial = 16384u / v->ext4.block_size;
        if (window > initial && (!first || !ext4_cache_lookup(table, v, first - 1)))
            window = count > initial ? count : initial;
        int ret = storage_ext4_cache_read_blocks(v, first, window, ext4_read_window);
        if (!ret) {
            storage_memcpy(out, ext4_read_window, (size_t)count * v->ext4.block_size);
            return 0;
        }
    }
    return storage_ext4_cache_read_blocks(v, first, count, out);
}

int storage_ext4_cache_get(struct storage_volume *volume, uint64_t block, uint8_t **data,
                           bool for_write)
{
    struct ext4_cache_table *table = &ext4_cache_tables[EXT4_CACHE_TABLE_BLOCK];
    struct storage_ext4_cache_entry *entry;
    int err;

    if (!data) {
        return -RELIEFOS_EINVAL;
    }
    if (!ext4_cache_ensure(table)) {
        return -RELIEFOS_ENOMEM;
    }
    entry = ext4_cache_fill(table, volume, block, for_write, &err);
    if (!entry) {
        return err;
    }
    if (for_write) {
        err = storage_ext4_journal_capture(volume, block, entry->data);
        if (err < 0) {
            entry->pinned = storage_ext4_journal_owns(volume, block);
            return err;
        }
    }
    *data = entry->data;
    return 0;
}

int storage_ext4_cache_mark_dirty(struct storage_volume *volume, uint64_t block)
{
    struct ext4_cache_table *table = &ext4_cache_tables[EXT4_CACHE_TABLE_BLOCK];
    struct storage_ext4_cache_entry *entry = ext4_cache_lookup(table, volume, block);

    if (!entry) {
        uint64_t lba;
        uint32_t sectors;
        int ret = ext4_cache_block_range(volume, block, &lba, &sectors);
        return ret < 0 ? ret : -RELIEFOS_ENOENT;
    }
    int ret = storage_ext4_journal_publish(volume, block, entry->data);
    if (ret < 0) return ret;
    entry->dirty = 1;
    entry->checksum_ok = 0;
    entry->pinned = storage_ext4_journal_owns(volume, block);
    return 0;
}

int storage_ext4_cache_flush(struct storage_volume *volume)
{
    int result = 0;

    if (!volume) {
        return -RELIEFOS_EINVAL;
    }
    for (uint32_t t = 0; t < EXT4_CACHE_TABLE_COUNT; ++t) {
        struct ext4_cache_table *table = &ext4_cache_tables[t];
        if (!table->entries) {
            continue;
        }
        for (uint32_t i = 0; i < table->capacity; ++i) {
            struct storage_ext4_cache_entry *entry = &table->entries[i];
            if (entry->volume != volume || !entry->valid) {
                continue;
            }
            if (entry->volume_generation != volume->mount_generation) {
                /* Superseded mount: its blocks cannot be published back. */
                entry->valid = 0;
                entry->dirty = 0;
                entry->pinned = 0;
                continue;
            }
            if (storage_ext4_journal_owns(volume, entry->block)) continue;
            if (entry->dirty) {
                int ret = ext4_cache_write_back(volume, entry);
                if (ret < 0) {
                    if (!result) {
                        result = ret;
                    }
                    continue;
                }
                entry->dirty = 0;
            }
            entry->pinned = 0;
        }
    }
    return result;
}

void storage_ext4_cache_finish(struct storage_volume *volume, uint64_t block, const uint8_t *data)
{
    struct storage_ext4_cache_entry *entry =
        ext4_cache_lookup(&ext4_cache_tables[EXT4_CACHE_TABLE_BLOCK], volume, block);
    if (!entry) return;
    storage_memcpy(entry->data, data, volume->ext4.block_size);
    entry->dirty = 0; entry->pinned = 0; entry->checksum_ok = 0;
}

/** @brief Evict clean overlapping aliases of the exact referenced block device.
 * @param writer Optional borrowed instance. @param device Optional exact device;
 * at least one identity must be present and neither is retained.
 * @param lba First 512-byte sector. @param count Nonzero sectors, overflow ignored.
 * Dirty/pinned journal blocks remain owned by their transactions. Requires storage
 * execution exclusion; compares core identities without entering provider code.
 */
void storage_ext4_cache_invalidate_write(const struct storage_volume *writer,const struct block_device *device,
                                         uint64_t lba,uint32_t count)
{
    if ((!writer && !device) || !count || lba>UINT64_MAX-count) return;
    for (unsigned t=0;t<EXT4_CACHE_TABLE_COUNT;t++) {
        struct ext4_cache_table *table=&ext4_cache_tables[t]; if (!table->entries) continue;
        for (unsigned i=0;i<table->capacity;i++) {
            struct storage_ext4_cache_entry *e=&table->entries[i];
            if (!e->valid || e->dirty || e->pinned) continue;
            const struct storage_volume *v=e->volume;
            bool same=v==writer;
            if(device && v->device_ref.device==device)same=true;
            if (!same) continue;
            uint64_t first=v->ext_start_lba+e->block*(v->ext4.block_size/512);
            if (first<lba+count && lba<first+v->ext4.block_size/512) e->valid=0;
        }
    }
}

/** @brief Forget a retired native instance after the caller settled its journal.
 * @param volume Quiescent instance, NULL is ignored; storage exclusion required.
 * Caller decides successful flush/rollback policy before invalidation. Clears all
 * borrowed identities and dirty/pin state without performing I/O or freeing pages.
 */
void storage_ext4_cache_invalidate(struct storage_volume *volume)
{
    if (!volume) {
        return;
    }
    for (uint32_t t = 0; t < EXT4_CACHE_TABLE_COUNT; ++t) {
        struct ext4_cache_table *table = &ext4_cache_tables[t];
        if (!table->entries) {
            continue;
        }
        for (uint32_t i = 0; i < table->capacity; ++i) {
            struct storage_ext4_cache_entry *entry = &table->entries[i];
            if (entry->volume == volume) {
                entry->valid = 0;
                entry->dirty = 0;
                entry->pinned = 0;
                entry->volume = NULL;
            }
        }
    }
}

/** @brief Check that no native dirty or pinned cache obligation remains.
 * @return Zero or -EBUSY without changing any allocation/state. Storage execution
 * exclusion and closed provider admission required; no disk I/O or callback.
 */
int storage_ext4_cache_quiesce(void)
{
    for (uint32_t t = 0; t < EXT4_CACHE_TABLE_COUNT; ++t) {
        struct ext4_cache_table *table = &ext4_cache_tables[t];
        if (!table->entries) continue;
        for (uint32_t i = 0; i < table->capacity; ++i)
            if (table->entries[i].dirty || table->entries[i].pinned) return -RELIEFOS_EBUSY;
    }
    return 0;
}

/** @brief Atomically admit final cache teardown after native provider users drain.
 * @return Zero after reclaiming all domains, or -EBUSY while any dirty/pinned
 * entry remains, leaving every allocation intact. Storage execution exclusion
 * required; no disk I/O, journal callbacks or module lock, no partial free on error.
 */
int storage_ext4_cache_release(void)
{
    int error = storage_ext4_cache_quiesce();
    if (error) return error;

    for (uint32_t t = 0; t < EXT4_CACHE_TABLE_COUNT; ++t) {
        struct ext4_cache_table *table = &ext4_cache_tables[t];
        uint64_t physical = table->physical;
        uint32_t pages = table->pages;
        table->entries = NULL;
        table->physical = table->pages = table->age_clock = table->capacity = 0;
        if (physical) mm_free_pages(physical, pages);
    }
    return 0;
}

/* Called by the mount path once a cached block's metadata checksums have
 * been verified; the cache itself never parses formats. */
void ext4_cache_note_checksum_ok(struct storage_volume *volume, uint64_t block)
{
    struct storage_ext4_cache_entry *entry =
        ext4_cache_lookup(&ext4_cache_tables[EXT4_CACHE_TABLE_BLOCK], volume, block);
    if (entry) {
        entry->checksum_ok = 1;
    }
}
