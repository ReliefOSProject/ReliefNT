/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DEVPTS_H
#define RELIEFNT_DEVPTS_H
#include <reliefnt/mount.h>

/** @brief Create an independent devpts instance under execution ownership.
 * @param source Optional diagnostic mount label.
 * @param flags Supported mount policy flags.
 * @param options Optional uid/gid/mode/ptmxmode/max/newinstance mount data.
 * @param uid Root/ptmx owner filesystem UID.
 * @param gid Root/ptmx owner filesystem GID.
 * @param out Owned detached mount, empty on failure.
 * @return Zero or negative option/allocation errno, with balanced rollback. */
int devpts_create_vfs_mount(const char *source, uint64_t flags,
                            const char *options, uint32_t uid, uint32_t gid,
                            struct mount **out);

#endif
