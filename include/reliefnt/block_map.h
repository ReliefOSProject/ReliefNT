/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_BLOCK_MAP_H
#define RELIEFNT_BLOCK_MAP_H

#include <reliefnt/blkdev.h>
#include <reliefos/block_map.h>

/** @brief Publish an optical view and hold its backing disk read-only.
 * @param source Whole-disk reference. On success it owns the creation lease.
 * @param extents Readable array of ordered source sector ranges.
 * @param count Number of entries in extents.
 * @param device Receives the new device number on success.
 * @return Zero or a negative errno. A failed request keeps the source unchanged.
 */
int block_map_create(struct block_device_ref *source,
                     const struct reliefos_block_extent *extents, uint32_t count,
                     uint64_t *device);

#endif
