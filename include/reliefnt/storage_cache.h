/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_STORAGE_CACHE_H
#define RELIEFNT_STORAGE_CACHE_H
#include <reliefnt/types.h>
struct block_device;
/* Notify caches before a physical write. Units are 512-byte sectors. Caller
 * owns storage exclusion and holds no registry lock. Raw writes also expire
 * overlapping file-cache data. No allocation, I/O or reference transfer. */
void storage_filesystem_cache_event_device(const struct block_device *device,
                                           uint64_t lba,uint32_t sectors,bool raw);

struct block_device_ref;
/* Native filesystem writes reconcile file pages at the inode operation.
 * This block path still invalidates physical-sector caches and lookup epochs. */
int block_device_write_native(const struct block_device_ref *reference,
                              uint64_t first,uint32_t count,const void *buffer);
#endif
