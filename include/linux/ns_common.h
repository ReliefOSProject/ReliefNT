/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_NS_COMMON_H
#define _LINUX_NS_COMMON_H
#include <linux/refcount.h>

/** @brief Shared namespace identity and lifetime as exposed to nsfs. */
struct ns_common {
    struct dentry *stashed;
    const struct proc_ns_operations *ops;
    unsigned int inum;
    refcount_t count;
};
#endif
