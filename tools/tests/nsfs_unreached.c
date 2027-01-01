/* SPDX-License-Identifier: Apache-2.0 */
#include <stdlib.h>
#include <linux/dcache.h>
#include <linux/fs.h>
#include <linux/proc_ns.h>

/* These fixtures do not open namespace file descriptors. */
static void reject_nsfs_prune(struct dentry *entry)
{
    (void)entry;
    abort();
}

const struct dentry_operations ns_dentry_operations = {
    .d_prune = reject_nsfs_prune,
};

bool proc_ns_file(const struct file *file)
{
    (void)file;
    abort();
}

struct file *dentry_open(const struct path *path, int flags, const struct cred *cred)
{
    (void)path;
    (void)flags;
    (void)cred;
    abort();
}
