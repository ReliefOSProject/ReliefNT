/* SPDX-License-Identifier: Apache-2.0 */
#include "fb_internal.h"
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/io.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

/* Use a RAM bounce page so user faults never occur inside an MMIO load or
 * store. A partial transfer advances the file offset by exactly that amount. */
static ssize_t fb_io_transfer(struct fb_info *info, void __user *buf, size_t count,
                              loff_t *pos, bool write)
{
    size_t bytes = info->screen_size ? info->screen_size : info->fix.smem_len;
    if (!info->screen_base)
        return -ENODEV;
    if (*pos < 0)
        return -EINVAL;
    if ((u64)*pos > bytes)
        return write ? -EFBIG : 0;
    if (!count)
        return 0;
    if ((u64)*pos == bytes)
        return write ? -ENOSPC : 0;
    if (count > bytes - *pos)
        count = bytes - *pos;
    char *page = kmalloc(count < PAGE_SIZE ? count : PAGE_SIZE, GFP_KERNEL);
    if (!page)
        return -ENOMEM;
    if (info->fbops->fb_sync)
        info->fbops->fb_sync(info);
    size_t done = 0;
    while (done < count) {
        size_t n = count - done < PAGE_SIZE ? count - done : PAGE_SIZE;
        char __iomem *io = info->screen_base + *pos + done;
        size_t residue;
        if (write) {
            residue = copy_from_user(page, (char __user *)buf + done, n);
            memcpy_toio(io, page, n - residue);
        } else {
            memcpy_fromio(page, io, n);
            residue = copy_to_user((char __user *)buf + done, page, n);
        }
        done += n - residue;
        if (residue)
            break;
    }
    kfree(page);
    *pos += done;
    return done ? (ssize_t)done : -EFAULT;
}

ssize_t fb_io_read(struct fb_info *info, char __user *buf, size_t count, loff_t *pos)
{
    return fb_io_transfer(info, buf, count, pos, false);
}
EXPORT_SYMBOL(fb_io_read);

ssize_t fb_io_write(struct fb_info *info, const char __user *buf, size_t count, loff_t *pos)
{
    return fb_io_transfer(info, (void __user *)buf, count, pos, true);
}
EXPORT_SYMBOL(fb_io_write);

/** @brief Admit a VRAM interval through the normal file-backed PFN mapping path. */
int fb_io_mmap(struct fb_info *info, struct vm_area_struct *vma)
{
    unsigned long start = info->fix.smem_start;
    unsigned long len = info->fix.smem_len;
    unsigned long pages = PAGE_ALIGN((start & ~PAGE_MASK) + len) >> PAGE_SHIFT;
    unsigned long offset = vma->vm_pgoff;
    if (offset >= pages) {
        offset -= pages;
        start = info->fix.mmio_start;
        len = info->fix.mmio_len;
        if (info->var.accel_flags)
            return -EINVAL;
        pages = PAGE_ALIGN((start & ~PAGE_MASK) + len) >> PAGE_SHIFT;
    }
    unsigned long size = vma->vm_end - vma->vm_start;
    if (!start || !len || offset >= pages || (size >> PAGE_SHIFT) > pages - offset)
        return -EINVAL;
    unsigned long pfn = (start >> PAGE_SHIFT) + offset;
    return io_remap_pfn_range(vma, vma->vm_start, pfn, size, vma->vm_page_prot);
}
EXPORT_SYMBOL(fb_io_mmap);
