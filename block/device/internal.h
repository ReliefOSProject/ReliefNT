/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_BLOCK_DEVICE_INTERNAL_H
#define RELIEFNT_BLOCK_DEVICE_INTERNAL_H
#include <linux/blkdev.h>

/* Publication adds registry and optional module references. The caller keeps
 * its own reference on both success and failure. */
int block_publish_disk(struct block_device *bdev, struct block_device *source,
                       uint64_t generation, void *allocation);
#endif
