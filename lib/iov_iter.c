/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/uio.h>
#include <linux/uaccess.h>
#include <linux/export.h>
#include <linux/mm_types.h>
#include <reliefnt/sched.h>
#include <reliefnt/usercopy.h>

/** @brief Split at user page boundaries so partial faults report the exact residue. */
static unsigned long user_transfer(uintptr_t address, void *buffer, unsigned long n, bool to_user)
{
    if (!n || !access_ok((void *)address, n)) return n;
    struct task_struct *task = sched_current_task();
    unsigned char *data = buffer;
    while (n) {
        size_t chunk = PAGE_SIZE - (address & (PAGE_SIZE - 1));
        if (chunk > n) chunk = n;
        int rc = to_user ? user_copy_to_task(task, address, data, chunk) :
                           user_copy_from_task(task, data, address, chunk);
        if (rc) break;
        address += chunk;
        data += chunk;
        n -= chunk;
    }
    return n;
}

unsigned long copy_from_user(void *to, const void __user *from, unsigned long n)
{
    unsigned long left = user_transfer((uintptr_t)from, to, n, false);
    if (left) __builtin_memset((uint8_t *)to + (n - left), 0, left);
    return left;
}
EXPORT_SYMBOL(copy_from_user);

unsigned long copy_to_user(void __user *to, const void *from, unsigned long n)
{
    return user_transfer((uintptr_t)to, (void *)from, n, true);
}
EXPORT_SYMBOL(copy_to_user);

unsigned long clear_user(void __user *to, unsigned long n)
{
    static const unsigned char zero[PAGE_SIZE];
    if (!access_ok(to, n)) return n;
    while (n) {
        unsigned long chunk = n > sizeof(zero) ? sizeof(zero) : n;
        unsigned long left = copy_to_user(to, zero, chunk);
        n -= chunk - left;
        if (left) break;
        to = (unsigned char *)to + chunk;
    }
    return n;
}
EXPORT_SYMBOL(clear_user);

/** @brief Copy only the accepted prefix. Failed iterator reads leave the suffix untouched. */
static size_t transfer_iter(void *buffer, size_t bytes, struct iov_iter *i, bool source)
{
    if (i->data_source != source ||
        (!iter_is_ubuf(i) && !iter_is_iovec(i) && !iov_iter_is_kvec(i))) return 0;
    size_t done = 0;
    iov_iter_advance(i, 0);
    while (done < bytes && iov_iter_count(i)) {
        size_t part = iov_iter_single_seg_count(i);
        if (!part) break;
        if (part > bytes - done) part = bytes - done;
        void *base = iter_is_ubuf(i) ? i->ubuf : iter_is_iovec(i) ?
                     iter_iov(i)->iov_base : i->kvec->iov_base;
        uintptr_t address;
        if (__builtin_add_overflow((uintptr_t)base, i->iov_offset, &address)) break;
        void *data = (unsigned char *)buffer + done;
        size_t left = 0;
        if (user_backed_iter(i)) left = user_transfer(address, data, part, !source);
        else if (source) __builtin_memcpy(data, (const void *)address, part);
        else __builtin_memcpy((void *)address, data, part);
        iov_iter_advance(i, part - left);
        done += part - left;
        if (left) break;
    }
    return done;
}

size_t copy_from_iter(void *addr, size_t bytes, struct iov_iter *i)
{
    return transfer_iter(addr, bytes, i, true);
}
EXPORT_SYMBOL(copy_from_iter);

size_t copy_to_iter(const void *addr, size_t bytes, struct iov_iter *i)
{
    return transfer_iter((void *)addr, bytes, i, false);
}
EXPORT_SYMBOL(copy_to_iter);

size_t iov_iter_zero(size_t bytes, struct iov_iter *iter)
{
    static const unsigned char zeros[4096];
    size_t done = 0;
    while (done < bytes) {
        size_t n = bytes - done;
        if (n > sizeof(zeros))
            n = sizeof(zeros);
        size_t copied = copy_to_iter(zeros, n, iter);
        done += copied;
        if (copied != n)
            break;
    }
    return done;
}
EXPORT_SYMBOL(iov_iter_zero);
