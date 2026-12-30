/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/moduleparam.h>
#include "drm_internal.h"
#include <reliefnt/file.h>
#include <reliefnt/sched.h>
#include <reliefnt/syscall.h>
#include <reliefnt/syscall_internal.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/fcntl.h>
#include <linux/uio.h>
#include <linux/poll.h>
#include "sync.h"

int drm_open(struct inode *inode, struct file *filp)
{
    if (filp->f_flags & O_EXCL) return -EBUSY;
    return drm_file_open_minor(filp, iminor(inode));
}

int drm_release(struct inode *inode, struct file *filp)
{
    (void)inode;
    drm_file_close(filp->private_data);
    filp->private_data = NULL;
    return 0;
}
EXPORT_SYMBOL(drm_open);
EXPORT_SYMBOL(drm_release);

/** @brief Hand off the stable file to the addressed minor's operations. */
static int drm_stub_open(struct inode *inode, struct file *filp)
{
    struct drm_minor *minor = drm_minor_lookup(iminor(inode));
    if (!minor) return -ENODEV;
    const struct file_operations *ops = fops_get(minor->dev->driver->fops);
    if (!ops) return -ENODEV;
    replace_fops(filp, ops);
    return ops->open ? ops->open(inode, filp) : 0;
}

static const struct file_operations drm_stub_fops = {
    .owner = THIS_MODULE, .open = drm_stub_open,
};

/** @brief Publish DRM's standard major after the heap and core registries exist.
 * @return Zero or registration errno. Init task context, no self module pin;
 * framebuffer discovery is copied here; no early optional DRM call is needed.
 */
static int drm_character_init(void)
{
    return register_chrdev(DRM_MAJOR, "drm", &drm_stub_fops);
}
static void drm_character_exit(void)
{
    unregister_chrdev(DRM_MAJOR, "drm");
}
module_init(drm_character_init);
module_exit(drm_character_exit);
MODULE_LICENSE("Apache-2.0");
MODULE_DESCRIPTION("ReliefNT DRM/KMS provider");
