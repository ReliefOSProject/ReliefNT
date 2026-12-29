/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_BVEC_H
#define RELIEFNT_LINUX_BVEC_H
#include <linux/mm_types.h>

struct bio_vec {
    struct page *bv_page;
    unsigned int bv_len, bv_offset;
};
struct bvec_iter {
    sector_t bi_sector;
    unsigned int bi_size, bi_idx, bi_bvec_done;
};
static inline void bvec_set_page(struct bio_vec *bv, struct page *page,
                                 unsigned int len, unsigned int offset)
{
    *bv = (struct bio_vec){ page, len, offset };
}
static inline void *bvec_virt(const struct bio_vec *bv)
{
    return (unsigned char *)page_address(bv->bv_page) + bv->bv_offset;
}

/** @brief Clip a vector to the live iterator, optionally ending at the next page. */
static inline struct bio_vec bvec_iter_slice(const struct bio_vec *vecs,
                                             struct bvec_iter iter, bool single_page)
{
    struct bio_vec vec = vecs[iter.bi_idx];
    vec.bv_offset += iter.bi_bvec_done;
    vec.bv_len -= iter.bi_bvec_done;
    if (vec.bv_len > iter.bi_size) vec.bv_len = iter.bi_size;
    if (single_page) {
        unsigned int left = PAGE_SIZE - (vec.bv_offset & (PAGE_SIZE - 1));
        if (vec.bv_len > left) vec.bv_len = left;
        if (vec.bv_page->head) {
            vec.bv_page = nth_page(vec.bv_page, vec.bv_offset >> PAGE_SHIFT);
            vec.bv_offset &= PAGE_SIZE - 1;
        }
    }
    return vec;
}
#define bvec_iter_bvec(vecs, iter) bvec_iter_slice((vecs), (iter), true)
#define mp_bvec_iter_bvec(vecs, iter) bvec_iter_slice((vecs), (iter), false)

static inline bool bvec_iter_advance(const struct bio_vec *vecs, struct bvec_iter *iter,
                                     unsigned int bytes)
{
    if (bytes > iter->bi_size) return false;
    while (bytes) {
        unsigned int len = vecs[iter->bi_idx].bv_len;
        if (iter->bi_bvec_done >= len) return false;
        unsigned int n = len - iter->bi_bvec_done;
        if (n > bytes) n = bytes;
        iter->bi_size -= n;
        iter->bi_bvec_done += n;
        bytes -= n;
        if (iter->bi_bvec_done == len) {
            ++iter->bi_idx;
            iter->bi_bvec_done = 0;
        }
    }
    return true;
}
#endif
