/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_PATH_H
#define _LINUX_PATH_H
#include <linux/types.h>

struct path {
    struct vfsmount *mnt;
    struct dentry *dentry;
};

/** @brief Pin both the dentry and the attachment of an existing path. */
void path_get(const struct path *path);
/** @brief Release a path reference without modifying the caller's storage. */
void path_put(const struct path *path);
static inline int path_equal(const struct path *a, const struct path *b)
{
    return a->mnt == b->mnt && a->dentry == b->dentry;
}
#endif
