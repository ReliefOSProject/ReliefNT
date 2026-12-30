/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/err.h>
#include <linux/export.h>
#include <linux/fs.h>
#include <uapi/linux/limits.h>
#include <linux/slab.h>
#include <linux/string.h>

/** @copydoc getname_kernel */
struct filename *getname_kernel(const char *filename)
{
    size_t len = strnlen(filename, PATH_MAX);
    if (len == PATH_MAX) return ERR_PTR(-ENAMETOOLONG);
    struct filename *name = kmalloc(sizeof(*name) + len + 1, GFP_KERNEL);
    if (!name) return ERR_PTR(-ENOMEM);
    name->name = memcpy((void *)name->iname, filename, len + 1);
    name->uptr = NULL;
    name->aname = NULL;
    atomic_set(&name->refcnt, 1);
    return name;
}
EXPORT_SYMBOL(getname_kernel);

/** @copydoc putname */
void putname(struct filename *name)
{
    if (name && atomic_dec_and_test(&name->refcnt)) kfree(name);
}
EXPORT_SYMBOL(putname);
