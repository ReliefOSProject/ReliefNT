/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/devfs.h>
#include <linux/kdev_t.h>
#include <linux/stat.h>

/** @brief Preserve real special inodes and encode synthetic nodes by device type. */
void devfs_stat_identity(struct kstat *out, const struct storage_node *node)
{
    if (!node || (node->flags & STORAGE_NODE_FLAG_RDEV)) return;
    if (node->flags & STORAGE_NODE_FLAG_DEV_BLOCK) {
        out->rdev = new_decode_dev(storage_block_rdev(node->volume_id));
        return;
    }
    if ((out->mode & S_IFMT) != S_IFCHR) return;
    if (!(node->flags & STORAGE_NODE_FLAG_DEV_NODE)) return;
    switch (node->first_cluster) {
    case STORAGE_DEV_KIND_CHARDEV: out->rdev = new_decode_dev(node->volume_id); break;
    }
}
