/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_BLOCK_MAP_H
#define RELIEFNT_BLOCK_MAP_H

#include <reliefnt/blkdev.h>

#define BLOCK_MAP_MAX_EXTENTS 65534u
#define BLOCK_MAP_MAJOR 253u

struct block_extent {
    uint64_t first, count;
};

int block_map_create(struct block_device_ref *source,
                     const struct block_extent *extents, uint32_t count,
                     uint64_t device);
int block_map_remove(uint64_t device, bool deferred);
int block_map_open_count(uint64_t device);
int64_t block_mapper_ioctl(uint32_t request, uint64_t address);

#endif
