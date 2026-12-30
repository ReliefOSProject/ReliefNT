/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DEVFS_H
#define RELIEFNT_DEVFS_H
#include <reliefnt/mount.h>
/** @brief Apply Linux device identities to generated nodes after inode getattr.
 * @param out Required stat with actual type set, updated device/PTY fields.
 * @param node Borrowed held node, nullable for anonymous objects. Native RDEV
 * inodes retain their own st_rdev and are never interpreted as generated kinds.
 * No lookup/allocation/I/O/ownership transfer. Execution ownership stabilizes
 * admitted audio/card identities; no registry lock spans this query.
 */
void devfs_stat_identity(struct kstat *out,const struct storage_node *node);
/** @brief Find an admitted native device by Linux type and st_rdev.
 * @param type S_IFCHR or S_IFBLK, required.
 * @param device Linux stat-encoded device number, not an inode or pathname.
 * @param out Required canonical device metadata output, valid only on success.
 * @return Zero, -EINVAL, -ENXIO if no admitted matching device, or provider
 * enumeration errno. Uses only the device provider's intrinsic hierarchy,
 * independent of its mount location or the special inode's name. Caller owns
 * execution and obtains actual device/code ownership during open/mount; no
 * references transfer and no graph/module lock spans provider metadata I/O.
 */
int devfs_lookup_rdev(uint32_t type,uint64_t device,struct storage_node *out);
/** @brief Resolve a device-model path relative to the devtmpfs root. */
int devtmpfs_lookup_node(const char *path, struct storage_node *out);
/** @brief Resolve a special inode in the corresponding character or block number space. */
int devtmpfs_lookup_devt(uint32_t type, uint64_t rdev, struct storage_node *out);
struct block_device;
/** @brief Describe the registered disk or partition without scanning media. */
int storage_bdev_node(struct block_device *bdev, struct storage_node *out);
uint32_t devtmpfs_node_mode(const struct storage_node *node);
/** @brief Enumerate children of an intrinsic device directory, zero for root. */
int devtmpfs_readdir_node(uint32_t parent, uint64_t *cursor, struct reliefos_dir_entry *entry);
/** @brief Create a shared writable device filesystem mount.
 * @param source Diagnostic mount source. @param flags Linux mount flags.
 * @param options Optional tmpfs mount data. @param out Owned detached mount.
 * @return Zero or negative errno. Requires execution ownership.
 */
int devtmpfs_create_vfs_mount(const char *source,uint64_t flags,const char *options,
                              struct mount **out);
/** @brief Mark the device inventory dirty without allocation or hardware I/O.
 * IRQ/task safe. Standalone device fixtures may omit devtmpfs entirely.
 */
void devtmpfs_changed(void) __attribute__((weak));
/** @brief Notify mounted devtmpfs instances after releasing device registry locks. */
static inline void devtmpfs_notify(void)
{
    if(devtmpfs_changed)devtmpfs_changed();
}
/** @brief Query deferred inventory work. Execution ownership required. */
bool devtmpfs_pending(void);
/** @brief Reconcile coalesced device changes. Execution ownership required.
 * @return Zero or negative errno, retaining pending work on failure.
 * Standalone block fixtures may omit devtmpfs entirely.
 */
int devtmpfs_refresh(void) __attribute__((weak));
#endif
