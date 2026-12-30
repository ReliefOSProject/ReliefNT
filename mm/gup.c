/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/export.h>
#include <linux/pagemap.h>
#include <linux/uaccess.h>
#include <reliefnt/usercopy.h>

/** @brief Fault in pages without retaining a user mapping. Return the unprepared suffix. */
static size_t fault_in_pages(const char __user *addr, size_t size, bool write, bool touch)
{
    while (size) {
        size_t chunk = PAGE_SIZE - ((uintptr_t)addr & ~PAGE_MASK);
        if (chunk > size) chunk = size;
        if (!access_ok(addr, chunk)) break;
        if (touch) {
            if (put_user(0, (char __user *)addr)) break;
        } else if (write ? !user_range_writable((uintptr_t)addr, chunk) :
                           !user_range_ok((uintptr_t)addr, chunk)) break;
        addr += chunk;
        size -= chunk;
    }
    return size;
}

size_t fault_in_readable(const char __user *addr, size_t size)
{
    return fault_in_pages(addr, size, false, false);
}
EXPORT_SYMBOL(fault_in_readable);

size_t fault_in_writeable(char __user *addr, size_t size)
{
    return fault_in_pages(addr, size, true, true);
}
EXPORT_SYMBOL(fault_in_writeable);

size_t fault_in_subpage_writeable(char __user *addr, size_t size)
{
    return fault_in_writeable(addr, size);
}
EXPORT_SYMBOL(fault_in_subpage_writeable);

size_t fault_in_safe_writeable(const char __user *addr, size_t size)
{
    return fault_in_pages(addr, size, true, false);
}
EXPORT_SYMBOL(fault_in_safe_writeable);
