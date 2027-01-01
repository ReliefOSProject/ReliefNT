/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_UIO_H
#define RELIEFNT_LINUX_UIO_H
#include <linux/types.h>
#if !defined(__KERNEL__) && defined(__STDC_HOSTED__) && __STDC_HOSTED__
#include <sys/uio.h>
#else
#include <uapi/linux/uio.h>
#endif

struct kvec {
    void *iov_base;
    size_t iov_len;
};
enum iter_type { ITER_UBUF, ITER_IOVEC, ITER_BVEC, ITER_KVEC, ITER_FOLIOQ, ITER_XARRAY, ITER_DISCARD };
#define ITER_DEST 0
#define ITER_SOURCE 1
struct iov_iter {
    unsigned char iter_type;
    bool data_source, user_backed;
    size_t iov_offset, count;
    union {
        void __user *ubuf;
        const struct iovec *__iov;
        const struct kvec *kvec;
    };
    unsigned long nr_segs;
};
static inline size_t iov_iter_count(const struct iov_iter *i) { return i->count; }
static inline unsigned int iov_iter_rw(const struct iov_iter *i) { return i->data_source; }
static inline bool user_backed_iter(const struct iov_iter *i) { return i->user_backed; }
static inline bool iter_is_ubuf(const struct iov_iter *i) { return i->iter_type == ITER_UBUF; }
static inline bool iter_is_iovec(const struct iov_iter *i) { return i->iter_type == ITER_IOVEC; }
static inline bool iov_iter_is_kvec(const struct iov_iter *i) { return i->iter_type == ITER_KVEC; }
static inline const struct iovec *iter_iov(const struct iov_iter *i) { return i->__iov; }
static inline void iov_iter_ubuf(struct iov_iter *i, unsigned int direction,
                                 void __user *buf, size_t count)
{
    *i = (struct iov_iter){.iter_type = ITER_UBUF, .data_source = direction,
        .user_backed = true, .ubuf = buf, .count = count, .nr_segs = 1};
}
static inline void iov_iter_init(struct iov_iter *i, unsigned int direction,
                                 const struct iovec *vec, unsigned long nr, size_t count)
{
    *i = (struct iov_iter){.iter_type = ITER_IOVEC, .data_source = direction,
        .user_backed = true, .__iov = vec, .count = count, .nr_segs = nr};
}
static inline void iov_iter_kvec(struct iov_iter *i, unsigned int direction,
                                 const struct kvec *vec, unsigned long nr, size_t count)
{
    *i = (struct iov_iter){.iter_type = ITER_KVEC, .data_source = direction,
        .kvec = vec, .count = count, .nr_segs = nr};
}
static inline size_t iov_iter_single_seg_count(const struct iov_iter *i)
{
    if (iter_is_ubuf(i)) return i->count;
    if (!i->nr_segs) return 0;
    size_t len = iter_is_iovec(i) ? i->__iov->iov_len : i->kvec->iov_len;
    if (len <= i->iov_offset) return 0;
    len -= i->iov_offset;
    return len < i->count ? len : i->count;
}
static inline void iov_iter_truncate(struct iov_iter *i, size_t count)
{
    if (i->count > count) i->count = count;
}
static inline void iov_iter_reexpand(struct iov_iter *i, size_t count)
{
    i->count = count;
}
static inline void iov_iter_advance(struct iov_iter *i, size_t bytes)
{
    if (bytes > i->count) bytes = i->count;
    if (iter_is_ubuf(i)) {
        i->count -= bytes;
        i->iov_offset += bytes;
        return;
    }
    if (!iter_is_iovec(i) && !iov_iter_is_kvec(i)) return;
    while (i->nr_segs) {
        size_t len = iter_is_iovec(i) ? i->__iov->iov_len : i->kvec->iov_len;
        if (len < i->iov_offset) return;
        size_t n = len - i->iov_offset;
        if (n > bytes) n = bytes;
        i->count -= n;
        bytes -= n;
        i->iov_offset += n;
        if (i->iov_offset != len) return;
        i->iov_offset = 0;
        --i->nr_segs;
        if (iter_is_iovec(i)) ++i->__iov;
        else ++i->kvec;
    }
}
size_t iov_iter_zero(size_t bytes, struct iov_iter *iter);
size_t copy_to_iter(const void *addr, size_t bytes, struct iov_iter *i);
size_t copy_from_iter(void *addr, size_t bytes, struct iov_iter *i);
static inline bool copy_from_iter_full(void *addr, size_t bytes, struct iov_iter *i)
{
    struct iov_iter saved = *i;
    if (copy_from_iter(addr, bytes, i) == bytes) return true;
    *i = saved;
    return false;
}
#endif
