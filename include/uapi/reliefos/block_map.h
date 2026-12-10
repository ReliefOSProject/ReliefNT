/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFOS_UAPI_BLOCK_MAP_H
#define RELIEFOS_UAPI_BLOCK_MAP_H

#include <stdint.h>

/* ReliefNT ioctl on an open whole disk. Requires CAP_SYS_ADMIN. */
#define RELIEFOS_BLK_MAP_CREATE 0xc0184c6bU
#define RELIEFOS_BLK_MAP_MAX_EXTENTS 65534u

/* An ordered extent in 512-byte sectors of the backing disk. */
struct reliefos_block_extent {
    uint64_t first;
    uint64_t count;
};

/* Publish a read-only optical view of the concatenated extents. The view and
 * its source write protection outlive the creating descriptor only while the
 * view remains open or mounted. */
struct reliefos_block_map {
    uint64_t extents;          /* userspace pointer to reliefos_block_extent[] */
    uint64_t device;           /* zero on input, mapped dev_t on success */
    uint32_t count;
    uint32_t reserved;         /* must be zero */
};

#endif
