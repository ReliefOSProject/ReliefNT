/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_BOOT_BLOCK_H
#define RELIEFNT_BOOT_BLOCK_H

#include <reliefnt/types.h>

struct boot_info;

/**
 * @brief Register installer-owned Multiboot images as read-only RAM disks.
 * @param boot Decoded Multiboot handoff, or NULL when no modules exist.
 * @param root_device Receives /dev/ram0 for a root image, or zero when absent.
 * @return Number of registered images, zero when absent, or a negative errno.
 *
 * The source ranges remain reserved by the boot memory topology. Registration
 * only creates block metadata and never copies the image. The installer root
 * alias is writable in RAM, while reliefos-installer-payload is read-only.
 */
int block_boot_image_register(const struct boot_info *boot, uint64_t *root_device);

#endif
