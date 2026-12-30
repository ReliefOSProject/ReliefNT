/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _KERNFS_INTERNAL_H
#define _KERNFS_INTERNAL_H
#include <linux/kernfs.h>
struct kernfs_node *kernfs_new_node(struct kernfs_node *parent, const char *name, umode_t mode,
                                    kuid_t uid, kgid_t gid, unsigned int type, void *priv,
                                    const void *ns);
int kernfs_add_one(struct kernfs_node *kn);
#endif
