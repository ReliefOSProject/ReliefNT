/* SPDX-License-Identifier: Apache-2.0 */
#include <stdlib.h>
#include <linux/dcache.h>
#include <linux/fdtable.h>
#include <linux/proc_ns.h>

/* The socket fixture owns a small descriptor table and never opens nsfs. */
unsigned int sysctl_nr_open_max = NR_OPEN_DEFAULT;

static void reject_nsfs_prune(struct dentry *entry)
{
    (void)entry;
    abort();
}

const struct dentry_operations ns_dentry_operations = {
    .d_prune = reject_nsfs_prune,
};

struct file *dentry_open(const struct path *path, int flags, const struct cred *cred)
{
    (void)path;
    (void)flags;
    (void)cred;
    abort();
}
