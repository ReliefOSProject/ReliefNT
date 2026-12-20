/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_FIRMWARE_H
#define RELIEFNT_FIRMWARE_H

#include <reliefnt/types.h>

#define KERNEL_FIRMWARE_MAX_BYTES (64u * 1024u * 1024u)
#define KERNEL_FIRMWARE_NAME_MAX 192u

struct vfs_namespace;

/** @brief Immutable firmware pages owned until kernel_firmware_release.
 * allocation_size is private allocation accounting and may exceed size after
 * decompressing a frame without a declared content size. Do not copy ownership.
 */
struct kernel_firmware {
    const uint8_t *data;
    size_t size, allocation_size;
};

/** @brief Load bounded firmware from /lib/firmware in an explicit namespace.
 * @param ns Borrowed trusted namespace retained by the caller through return.
 * @param name Relative firmware name, at most KERNEL_FIRMWARE_NAME_MAX bytes,
 * with no empty, dot or parent components, control bytes or absolute prefix.
 * @param maximum Nonzero decoded size bound, at most KERNEL_FIRMWARE_MAX_BYTES.
 * @param out Required empty output, owning immutable pages only on success.
 * @return Zero or negative errno. Only an absent uncompressed file permits
 * trying name.zst. Empty, malformed, concatenated or trailing frames fail.
 * File size is bounded before allocation and decoding uses a fixed workspace
 * and bounded destination. Requires sleepable task context with execution
 * ownership, never IRQ context or a spinlock. No userspace helper is invoked.
 * Driver workers own cancellation and retry, and retain successful pages for
 * resets or resume. This operation does not authenticate firmware signatures.
 */
int kernel_firmware_request(struct vfs_namespace *ns, const char *name,
                             size_t maximum, struct kernel_firmware *out);

/** @brief Release owned firmware pages and clear the caller's handle.
 * @param firmware Owned handle, nullable; repeated release is harmless.
 * The caller has stopped all consumers, including DMA and recovery callbacks.
 */
void kernel_firmware_release(struct kernel_firmware *firmware);

#endif
