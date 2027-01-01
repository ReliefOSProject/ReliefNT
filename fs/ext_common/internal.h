/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_EXT4_INTERNAL_H
#define RELIEFNT_EXT4_INTERNAL_H

#include <linux/mount.h>
#include <reliefos/fs_abi.h>
#include <reliefnt/storage.h>

#include "storage_ext4_types.h"

/**
 * @file internal.h
 * @brief Private ext4 subsystem interfaces shared by ext4 translation units.
 */

struct storage_volume;
struct block_device;

int storage_ext4_journal_open(struct storage_volume *);
/**
 * @brief Open an operation savepoint in an ordered metadata group.
 * @param v Borrowed live ext-family instance under storage execution ownership.
 * @param credits Maximum distinct blocks edited by this operation.
 * @param h Required caller-owned handle, empty on admission failure.
 * @return Zero with an active handle requiring stop, or negative errno.
 * Nested handles share the outer operation. Complete the preceding group
 * only for capacity, an ordering barrier or an expired commit deadline.
 * Latch mutation before any disk I/O, which must not unwind for replay.
 */
int storage_ext4_journal_start(struct storage_volume *v, uint32_t credits, struct storage_ext4_handle *h);
int storage_ext4_journal_dirty(struct storage_ext4_handle *, uint64_t);
/**
 * @brief Close a handle, publishing or discarding the outer operation's edits.
 * @param h Active caller-owned handle, consumed by this call.
 * @return Zero or the operation/journal errno.
 * Earlier successful operations survive rollback; ordinary success is visible
 * in memory, not necessarily durable. Synchronous mount policy settles the
 * group before returning. Execution ownership required throughout.
 */
int storage_ext4_journal_stop(struct storage_ext4_handle *h);
void storage_ext4_journal_abort(struct storage_ext4_handle *, int);
int storage_ext4_journal_commit(struct storage_volume *, bool);
/**
 * @brief Settle a pending metadata group once its commit deadline expires.
 * @param v Borrowed live ext volume.
 * @param now Current boot tick, in the same time domain as journal admission.
 * @return Zero when clean, not yet due, or written; otherwise journal errno.
 * Idle worker holds storage execution ownership and synchronous I/O context.
 */
int storage_ext4_journal_writeback(struct storage_volume *v,uint64_t now);
/**
 * @brief Checkpoint committed metadata and mark a healthy empty journal clean.
 * @param v Live ext-family volume under storage execution ownership.
 * @return Zero or the journal/transport error. Explicit synchronization may
 * clear RECOVER only after the home metadata and empty log are durable.
 */
int storage_ext4_journal_checkpoint(struct storage_volume *v);
int storage_ext4_journal_replay(struct storage_volume *);
void storage_ext4_journal_close(struct storage_volume *);
/** @brief Save a block before exposing writable cache bytes.
 * @param v Live volume under storage execution ownership. @param block Block number.
 * @param data Original block bytes. @return Zero or operation/cache admission errno.
 */
int storage_ext4_journal_capture(struct storage_volume *v,uint64_t block,const uint8_t *data);
/** @brief Stage a captured block's latest explicit write in the active operation.
 * @param v Live volume under storage execution ownership. @param block Block number.
 * @param data Updated block bytes. @return Zero or operation errno; no disk I/O.
 */
int storage_ext4_journal_publish(struct storage_volume *v,uint64_t block,const uint8_t *data);
/** @brief Check if a journal group owns an image for a filesystem block.
 * @param v Borrowed volume, nullable. @param block Filesystem block number.
 * @return True for an overlay hit under storage execution ownership.
 */
bool storage_ext4_journal_owns(const struct storage_volume *v,uint64_t block);
/** @brief Read a pending journal image independently of shared cache eviction.
 * @param v Borrowed volume. @param block Filesystem block number.
 * @param out Writable block-sized output. @return True if copied.
 * Execution ownership required; excludes cache write edits not yet published.
 */
bool storage_ext4_journal_read(const struct storage_volume *v,uint64_t block,void *out);
void storage_ext4_cache_finish(struct storage_volume *, uint64_t, const uint8_t *);
/** @brief Evict clean sector-overlapping cache aliases of the same block identity.
 * @param writer Optional borrowed instance. @param device Optional exact identity;
 * at least one is present and neither is retained.
 * @param lba First sector. @param count Sector count.
 * Storage execution exclusion required; dirty/pinned journal data is preserved.
 */
void storage_ext4_cache_invalidate_write(const struct storage_volume *writer,const struct block_device *device,
                                         uint64_t lba,uint32_t count);
/** @brief Flush ext-family backing through the registered provider even during mount.
 * @param volume Borrowed instance with a live device reference; ready may be false.
 * @return Zero or negative transport errno. Takes transport exclusion only.
 */
int storage_ext4_device_flush(const struct storage_volume *volume);
int storage_ext4_parse_inode(const uint8_t *, uint32_t,
                             const struct storage_ext4_super_view *, struct ext4_inode_view *);
int storage_ext4_read_inode(struct storage_volume *, uint64_t, struct ext4_inode_view *);
int storage_ext4_write_inode(struct storage_volume *, uint64_t, const struct ext4_inode_view *);
/** @brief Encode a native ext inode timestamp and its optional extra word.
 * @param low Required on-disk seconds word. @param extra Optional epoch/nanosecond word.
 * @param time Borrowed normalized timestamp stored at the inode's native resolution.
 */
void storage_ext4_encode_time(uint8_t *low,uint8_t *extra,const struct linux_timespec *time);
/** @brief Stamp a native inode mutation with realtime.
 * @param inode Writable inode view. @param data Also update modification time.
 */
void storage_ext4_touch_inode(struct ext4_inode_view *inode,bool data);
int storage_ext4_write_file_range(struct storage_volume *, uint64_t, uint64_t,
                                  const void *, uint32_t, uint32_t *);
int storage_ext4_truncate(struct storage_volume *, uint64_t, uint64_t);
int storage_ext4_destroy_inode(struct storage_volume *, uint64_t);
int storage_ext4_getxattr(struct storage_volume *,uint64_t,const char *,void *,uint32_t,uint32_t *);
int storage_ext4_setxattr(struct storage_volume *,uint64_t,const char *,const void *,uint32_t,uint32_t);
int storage_ext4_removexattr(struct storage_volume *,uint64_t,const char *);
/** @brief List exposed user and ACL names, or report their byte count. */
int storage_ext4_listxattr(struct storage_volume *,uint64_t,void *,uint32_t,uint32_t *);
/** @brief Allocate the compact on-disk ACL for a known inode, or return ENODATA. */
int storage_ext4_read_acl(struct storage_volume *,uint64_t,const struct ext4_inode_view *,
                          bool,void **,uint32_t *);
/** @brief Commit a compact ACL (or remove it) together with an optional new inode mode. */
int storage_ext4_write_acl(struct storage_volume *,uint64_t,bool,const void *,uint32_t,const uint16_t *);
/** @brief Read a native ACL and export it in Linux's userspace xattr format. */
int storage_ext4_get_acl(struct storage_volume *,uint64_t,const struct ext4_inode_view *,
                         bool,void *,uint32_t,uint32_t *);
/** @brief Validate and store a Linux ACL; update mode atomically for access ACLs. */
int storage_ext4_set_acl(struct storage_volume *,uint64_t,const struct ext4_inode_view *,
                         bool,const void *,uint32_t,bool);
/** @brief Adjust an existing access ACL for chmod, or return ENODATA if absent. */
int storage_ext4_chmod_acl(struct storage_volume *,uint64_t,const struct ext4_inode_view *,uint16_t);
/** @brief Store a new inode using a default ACL or umask in its creation transaction. */
int storage_ext4_init_acl(struct storage_volume *,uint64_t,const struct ext4_inode_view *,
                          uint64_t,struct ext4_inode_view *,uint32_t);
int storage_ext4_drop_xattrs(struct storage_volume *,uint64_t,struct ext4_inode_view *);
int storage_ext4_recover_orphans(struct storage_volume *);
int storage_ext4_fallocate(struct storage_volume *, uint64_t, uint32_t, uint64_t, uint64_t);
/** @brief Observe bytes known to have become zero through a native mutation.
 * @param context Borrowed caller state. @param offset First committed byte.
 * @param length Nonzero committed byte count. Called synchronously under storage
 * execution ownership, possibly before a later provider error is returned.
 */
typedef void (*storage_ext4_zero_observer)(void *context,uint64_t offset,uint64_t length);
/** @brief Apply fallocate and report each known committed zero/punch range.
 * @param v Borrowed instance. @param ino Inode number. @param mode Native mode.
 * @param offset First requested byte. @param len Requested byte count.
 * @param observe Optional synchronous observer. @param context Borrowed state.
 * @return Zero or native errno; successful reports remain committed after errors.
 * Direct-data writes are reported after transport success, mapping changes only
 * after successful transaction completion. No general writeback is performed.
 */
int storage_ext4_fallocate_observed(struct storage_volume *v,uint64_t ino,uint32_t mode,
                                    uint64_t offset,uint64_t len,
                                    storage_ext4_zero_observer observe,void *context);
int storage_ext4_change_mapping(struct storage_volume *, uint64_t, struct ext4_inode_view *,
                                uint64_t, uint64_t, uint32_t, bool, bool);
int storage_ext4_map_block(struct storage_volume *, uint64_t, const struct ext4_inode_view *,
                           uint64_t, bool, struct storage_ext4_map_result *);
int storage_ext4_insert_extent(struct storage_volume *, uint64_t, uint64_t, uint64_t,
                               uint32_t, bool);
int storage_ext4_remove_range(struct storage_volume *, uint64_t, uint64_t, uint64_t);
/** @brief Remove blocks and report each successfully completed transaction.
 * @param v Borrowed instance. @param ino Inode. @param start First logical block.
 * @param end Exclusive block end. @param observe Optional byte-range observer.
 * @param context Borrowed observer state. @return Zero or native errno; earlier
 * observed transactions remain committed after a later failure.
 */
int storage_ext4_remove_range_observed(struct storage_volume *v,uint64_t ino,uint64_t start,
                                       uint64_t end,storage_ext4_zero_observer observe,void *context);
/* FIEMAP start/len are bytes. capacity=0 counts mappings without storing them.
 * A full output array reports the stored count; LAST is set only if iteration
 * reached EOF, not merely because the output capacity was exhausted. */
int storage_ext4_fiemap(struct storage_volume *, uint64_t, uint64_t, uint64_t,
                        struct storage_ext4_fiemap_extent *, uint32_t, uint32_t *);
/** @brief Copy a file range using its validated inode and extent mappings.
 * @param v Borrowed mounted volume held under storage execution ownership.
 * @param ino File inode number used to validate block mappings.
 * @param in Borrowed inode view, stable throughout this synchronous call.
 * @param offset First requested byte in the file.
 * @param buffer Caller-owned writable storage for len bytes, nullable for zero len.
 * @param len Requested byte count, clamped to the inode's EOF.
 * @param out_read Optional output for bytes copied, including a prefix on error.
 * @return Zero at EOF or after success, otherwise a negative validation or I/O
 * errno. Holes and unwritten extents yield zeros. Small complete-block reads
 * can populate a bounded initialized extent window during synchronous I/O.
 * Optional read-ahead failures retry the required range. No caller pointer is
 * retained and asynchronous request identity follows only required blocks.
 */
int storage_ext4_read_file_range(struct storage_volume *v, uint64_t ino,
                                const struct ext4_inode_view *in, uint64_t offset,
                                void *buffer, uint32_t len, uint32_t *out_read);
int storage_ext4_read_file_data(struct storage_volume *v, uint64_t ino,
                               const struct ext4_inode_view *in, uint64_t offset,
                               void *buffer, uint32_t len, uint32_t *out_read, bool buffered);
int storage_ext4_read_blocks(struct storage_volume *, uint64_t, uint32_t, void *, bool);
int storage_ext4_cache_read_blocks(struct storage_volume *, uint64_t, uint32_t, void *);
/** @brief Read required blocks and optionally cache a bounded initialized file window.
 * @param v Borrowed volume under storage execution ownership.
 * @param first First mapped physical block.
 * @param count Required blocks fitting out.
 * @param window Initialized blocks before EOF, up to EXT4_READAHEAD_BLOCKS.
 * @param out Writable count times block_size bytes.
 * @return Zero or the required read's errno. Speculation is synchronous only,
 * initially bounded to 16 KiB and extended for a cached predecessor.
 * Cache pressure can disable it. Tail failures retry the required range.
 * No caller buffer is retained and asynchronous request identity is unchanged.
 */
int storage_ext4_cache_read_window(struct storage_volume *v, uint64_t first,
                                   uint32_t count, uint32_t window, void *out);
int storage_ext4_dir_iterate(struct storage_volume *,uint64_t,uint64_t *,struct storage_ext4_dirent *);
int storage_ext4_dir_lookup(struct storage_volume *,uint64_t,const char *,uint64_t *,uint8_t *);
/** @brief Search one directory using a preallocated three-block workspace.
 * @param v Retained volume. @param ino Directory inode. @param name Component.
 * @param found Required inode result. @param type Optional directory type.
 * @param buffer Caller-owned workspace of at least three filesystem blocks.
 * @return Zero or negative validation, inode or directory I/O errno. Buffer
 * ownership remains with the caller, including on error; no pathname is held.
 */
int storage_ext4_dir_lookup_prepared(struct storage_volume *v,uint64_t ino,const char *name,
                                     uint64_t *found,uint8_t *type,uint8_t *buffer);
int storage_ext4_dir_insert(struct storage_volume *,uint64_t,const char *,uint64_t,uint8_t);
int storage_ext4_dir_remove(struct storage_volume *,uint64_t,const char *,uint64_t *);
int storage_ext4_create(struct storage_volume *,uint64_t,const char *,uint16_t,uint32_t,uint32_t,const char *,uint64_t *);
int storage_ext4_create_node(struct storage_volume *,uint64_t,const char *,uint16_t,uint32_t,uint32_t,const char *,uint32_t,uint32_t,struct storage_node *);
int storage_ext4_create_tmpfile(struct storage_volume *,uint64_t,uint16_t,uint32_t,uint32_t,uint32_t,
                                struct storage_node *);
int storage_ext4_link(struct storage_volume *,uint64_t,const char *,uint64_t);
int storage_ext4_link_tmpfile(struct storage_volume *,uint64_t,const char *,uint64_t);
int storage_ext4_unlink(struct storage_volume *,uint64_t,const char *,bool);
int storage_ext4_rename(struct storage_volume *,uint64_t,const char *,uint64_t,const char *);
int storage_ext4_orphan_add(struct storage_volume *,uint64_t,struct ext4_inode_view *);
int storage_ext4_orphan_del(struct storage_volume *,uint64_t,struct ext4_inode_view *);
/** @brief Remove one directory member and report completed terminal cleanup.
 * @param v Borrowed volume. @param parent Parent inode. @param name Member name.
 * @param directory Require a directory. @param held Keep an unlinked pinned inode.
 * @param destroyed Optional result, true only after terminal cleanup succeeds.
 * @return Zero or negative provider errno; caller holds execution ownership.
 */
int storage_ext4_unlink_held(struct storage_volume *v,uint64_t parent,const char *name,
                              bool directory,bool held,bool *destroyed);
/** @brief Rename a member and report completed cleanup of the replaced inode.
 * @param v Borrowed volume. @param oldparent Source directory. @param oldname Source name.
 * @param newparent Target directory. @param newname Target name. @param held Keep a pinned target.
 * @param destroyed Optional result, true only after terminal cleanup succeeds.
 * @return Zero or negative provider errno; caller holds execution ownership.
 */
int storage_ext4_rename_held(struct storage_volume *v,uint64_t oldparent,const char *oldname,
                              uint64_t newparent,const char *newname,bool held,bool *destroyed);
void storage_ext4_invalidate_groups(struct storage_volume *);
int storage_ext4_check_node(struct storage_volume *,const struct storage_node *,struct ext4_inode_view *);
int storage_ext4_replace(struct storage_volume *,const char *,const void *,uint32_t);
int storage_ext4_mark_special(struct storage_volume *,const char *,const struct storage_node *,uint32_t);
struct storage_ext4_operations {
    int (*lookup)(struct storage_volume *,const char *,struct storage_node *);
    int (*read)(struct storage_volume *,const struct storage_node *,uint64_t,void *,uint32_t,uint32_t *,bool);
    int (*write)(struct storage_volume *,const struct storage_node *,uint64_t,const void *,uint32_t,uint32_t *);
    int (*readdir)(struct storage_volume *,const struct storage_node *,uint64_t *,struct reliefos_dir_entry *);
    int (*create)(struct storage_volume *,const char *,uint16_t,uint32_t,uint32_t,struct storage_node *);
    int (*mkdir)(struct storage_volume *,const char *);
    int (*link)(struct storage_volume *,const char *,const char *);
    int (*unlink)(struct storage_volume *,const char *);
    int (*rmdir)(struct storage_volume *,const char *);
    int (*rename)(struct storage_volume *,const char *,const char *);
    int (*truncate)(struct storage_volume *,const struct storage_node *,uint64_t);
    int (*symlink)(struct storage_volume *,const char *,const char *);
    int (*readlink)(struct storage_volume *,const struct storage_node *,char *,uint32_t,uint32_t *);
    int (*fsync)(struct storage_volume *);
    int (*fallocate)(struct storage_volume *,uint64_t,uint32_t,uint64_t,uint64_t);
    int (*fiemap)(struct storage_volume *,uint64_t,uint64_t,uint64_t,struct storage_ext4_fiemap_extent *,uint32_t,uint32_t *);
    int (*getxattr)(struct storage_volume *,uint64_t,const char *,void *,uint32_t,uint32_t *);
    int (*setxattr)(struct storage_volume *,uint64_t,const char *,const void *,uint32_t,uint32_t);
    int (*statfs)(struct storage_volume *,struct linux_statfs_abi *);
};
extern const struct storage_ext4_operations storage_ext4_ops;
/** @brief Commit/checkpoint native journal data before flushing its dirty cache.
 * @param volume Borrowed pinned ext-family instance with parsed geometry.
 * @return Zero or first journal/cache error. Execution ownership and synchronous
 * I/O required; precedes physical device flush without transport/module locks.
 */
int storage_ext4_sync(struct storage_volume *volume);

int storage_ext4_feature_policy(const struct storage_ext4_super_view *view,
                                struct storage_ext4_feature_decision *out);
int storage_ext4_mount(struct storage_volume *volume);
/* Drops the volume's ext4 cache entries and clears ext4 state,
 * read_only_reason and the filesystem kind (mount failure and ext2
 * fallback cleanup). */
void storage_ext4_state_reset(struct storage_volume *volume);

/* ---- ext4 bounded caches (fs/ext_common/cache.c) ---------------------------
 * Four fixed-capacity caches (block / inode / dir / journal eviction
 * domains; capacity macros may be overridden with -D in host tests).  Each
 * entry is stamped valid/dirty/pinned/block/age/checksum_ok/volume_generation
 * and holds one filesystem block; entries are lazily allocated with
 * mm_alloc_pages like ext2_cache.  Eviction is LRU by age and never touches
 * pinned entries; when the capacity is full and every entry is pinned the
 * insert paths return -RELIEFOS_ENOMEM.  I/O is bounded by the volume's
 * ext4 geometry and partition range and never runs under the transport
 * spinlock.  The cache does no format parsing: checksum_ok is set by the
 * caller (storage_ext4_mount stamps blocks whose checksums it verified) and
 * cleared when a block is modified.
 *
 * Pin lifecycle: storage_ext4_cache_get(..., for_write=true) pins the entry
 * until storage_ext4_cache_mark_dirty() publishes the change and releases
 * the pin, or until flush/invalidate.  Reads never pin.
 * storage_ext4_cache_read() falls back to uncached device I/O when the table
 * cannot be allocated (ext2_cache convention: allocation failure only
 * disables caching for that I/O) but propagates -RELIEFOS_ENOMEM when the
 * capacity is full of pinned entries.
 *
 * Calling convention: a caller that remounts a volume (which increments
 * mount_generation and makes every cached block of the previous mount stale,
 * discarded without write-back) must storage_ext4_cache_flush() its dirty
 * blocks first.  Skipping the flush would silently drop uncommitted writes
 * once the write paths start publishing through this cache. */
int storage_ext4_cache_read(struct storage_volume *volume, uint64_t block, void *out);
/* Journal-owned entries stay pinned after mark_dirty and cache_flush never
 * writes them home. Only journal checkpoint/rollback releases that ownership. */
int storage_ext4_cache_get(struct storage_volume *volume, uint64_t block, uint8_t **data,
                           bool for_write);
int storage_ext4_cache_mark_dirty(struct storage_volume *volume, uint64_t block);
/* Weak: tools/tests/storage_sync_test.c compiles storage_sync.c without
 * linking this cache layer, and the NULL check there keeps that binary
 * linkable; the storage facade always links the real implementation. */
__attribute__((weak)) int storage_ext4_cache_flush(struct storage_volume *volume);
/** @brief Forget a retired volume after the caller settled native journal state.
 * @param volume Quiescent instance or NULL, storage exclusion held. Clears cache
 * flags and borrowed identities; no I/O, page free or independent flush decision.
 */
void storage_ext4_cache_invalidate(struct storage_volume *volume);
/** @brief Check native cache retirement obligations without freeing backing.
 * @return Zero or -EBUSY for dirty/pinned entries, state unchanged. Caller closes
 * provider admission and holds storage execution; no I/O or module callbacks.
 */
int storage_ext4_cache_quiesce(void);
/** @brief Reclaim all shared ext cache domains after all provider users drain.
 * @return Zero, or -EBUSY for any dirty/pinned entry with every allocation
 * retained. Caller holds storage exclusion; no disk I/O, callbacks or module lock.
 */
int storage_ext4_cache_release(void);

uint16_t ext4_get_le16(const uint8_t *p);
uint32_t ext4_get_le32(const uint8_t *p);
uint64_t ext4_get_le64(const uint8_t *p);
void ext4_put_le16(uint8_t *p, uint16_t value);
void ext4_put_le32(uint8_t *p, uint32_t value);
void ext4_put_le64(uint8_t *p, uint64_t value);
int ext4_range_ok(uint64_t raw_len, uint64_t offset, uint64_t size);

int storage_ext4_parse_super(const uint8_t *raw, uint32_t raw_len,
                             struct storage_ext4_super_view *out);
/* Callers must pass the desc_size produced by storage_ext4_parse_super; the
 * 64-bit fields are combined from the hi words iff desc_size >= 64. */
int storage_ext4_parse_group_desc(const uint8_t *raw, uint32_t raw_len,
                                  uint32_t desc_size, struct storage_ext4_group_view *out);
int storage_ext4_parse_extent_header(const uint8_t *raw, uint32_t raw_len,
                                     struct storage_ext4_extent_header_view *out);
uint32_t storage_ext4_crc32c(uint32_t seed, const uint8_t *data, uint32_t len);
uint16_t storage_ext4_crc16(uint16_t seed, const uint8_t *data, uint32_t len);
uint32_t storage_ext4_super_csum_seed(const struct storage_ext4_super_view *view);
int storage_ext4_verify_super_checksum(const uint8_t *sb_raw, uint32_t sb_len);
int storage_ext4_update_super_checksum(uint8_t *sb_raw, uint32_t sb_len);
int storage_ext4_verify_group_checksum(const uint8_t *gd_raw, uint32_t desc_size,
                                       uint32_t group,
                                       const struct storage_ext4_super_view *view);
int storage_ext4_update_group_checksum(uint8_t *gd_raw, uint32_t desc_size,
                                       uint32_t group,
                                       const struct storage_ext4_super_view *view);
int storage_ext4_verify_inode_checksum(const uint8_t *ino_raw,
                                       uint32_t inode_size, uint32_t ino,
                                       uint32_t generation,
                                       const struct storage_ext4_super_view *view);
int storage_ext4_update_inode_checksum(uint8_t *ino_raw, uint32_t inode_size,
                                       uint32_t ino, uint32_t generation,
                                       const struct storage_ext4_super_view *view);
int storage_ext4_read_group(struct storage_volume *volume, uint64_t group,
                            struct storage_ext4_group_view *out);
int storage_ext4_write_group(struct storage_volume *volume, uint64_t group,
                             const struct storage_ext4_group_view *view);
int storage_ext4_alloc_blocks(struct storage_volume *volume, uint64_t goal,
                              uint32_t count, uint64_t *first,
                              uint32_t *allocated);
int storage_ext4_free_blocks(struct storage_volume *volume, uint64_t first,
                             uint32_t count);
int storage_ext4_alloc_inode(struct storage_volume *volume, bool directory,
                             uint64_t *ino);
int storage_ext4_free_inode(struct storage_volume *volume, uint64_t ino,
                            bool directory);


/** @brief Write native ext2 metadata into an authorized unmounted extent.
 * @param disk Borrowed managed target. @param start_lba First validated sector.
 * @param sector_count Validated extent length in 512-byte sectors.
 * @return Zero or layout/I/O errno. Execution ownership and admitted provider
 * pin required across all writes; no graph/module lock or pointer retention.
 */
int install_format_ext2(struct install_disk_state *disk,uint64_t start_lba,uint64_t sector_count);
/** @brief Write ext3 metadata and its internal JBD journal to an unmounted extent.
 * @param disk Borrowed authorized target under storage execution ownership.
 * @param start_lba First validated sector of the filesystem.
 * @param sector_count Validated extent length in 512-byte sectors.
 * @return Zero or negative layout/I/O errno. The admitted provider remains pinned.
 */
int install_format_ext3(struct install_disk_state *disk,uint64_t start_lba,uint64_t sector_count);
/** @brief Write native ext4 metadata into an authorized unmounted extent.
 * @param disk Borrowed managed target. @param start_lba First validated sector.
 * @param sector_count Validated extent length in 512-byte sectors.
 * @return Zero or layout/I/O errno. Execution ownership and admitted provider
 * pin required across all writes; no graph/module lock or pointer retention.
 */
int install_format_ext4(struct install_disk_state *disk,uint64_t start_lba,uint64_t sector_count);
#endif /* RELIEFNT_EXT4_INTERNAL_H */
