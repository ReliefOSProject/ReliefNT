/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_BIO_H
#define RELIEFNT_LINUX_BIO_H
#include <linux/blkdev.h>
#include <linux/bvec.h>
#include <linux/mm.h>
#include <linux/refcount.h>
#include <linux/slab.h>
#include <reliefnt/module.h>

struct bio {
    struct bio *bi_next;
    struct block_device *bi_bdev;
    blk_opf_t bi_opf;
    blk_status_t bi_status;
    struct bvec_iter bi_iter;
    void (*bi_end_io)(struct bio *);
    void *bi_private;
    unsigned short bi_vcnt, bi_max_vecs;
    struct bio_vec *bi_io_vec;
    blk_qc_t bi_cookie;
    bool completed, submitted;
    struct module *end_io_owner;
    refcount_t __bi_cnt;
    bool allocated;
};
static inline void bio_init(struct bio *bio, struct block_device *bdev, struct bio_vec *table,
                            unsigned short max_vecs, blk_opf_t opf)
{
    *bio = (struct bio){ .bi_bdev = bdev, .bi_io_vec = table, .bi_max_vecs = max_vecs,
                         .bi_opf = opf, .bi_cookie = BLK_QC_T_NONE, .end_io_owner = THIS_MODULE, .__bi_cnt = REFCOUNT_INIT(1) };
}
static inline void bio_uninit(struct bio *bio) { (void)bio; }
/** @brief Reuse a quiescent bio without discarding its vector storage or references. */
static inline void bio_reset(struct bio *bio, struct block_device *bdev, blk_opf_t opf)
{
    struct bio_vec *table = bio->bi_io_vec;
    unsigned short capacity = bio->bi_max_vecs;
    __builtin_memset(bio, 0, __builtin_offsetof(struct bio, __bi_cnt));
    bio->bi_bdev = bdev;
    bio->bi_opf = opf;
    bio->bi_cookie = BLK_QC_T_NONE;
    bio->bi_io_vec = table;
    bio->bi_max_vecs = capacity;
    bio->end_io_owner = THIS_MODULE;
}
static inline struct bio *bio_alloc(struct block_device *bdev, unsigned short nr_vecs,
                                    blk_opf_t opf, gfp_t gfp)
{
    struct bio *bio = kmalloc(sizeof(*bio) + nr_vecs * sizeof(struct bio_vec), gfp);
    if (bio) {
        bio_init(bio, bdev, (struct bio_vec *)(bio + 1), nr_vecs, opf);
        bio->allocated = true;
    }
    return bio;
}
static inline void bio_get(struct bio *bio) { refcount_inc(&bio->__bi_cnt); }
static inline void bio_put(struct bio *bio)
{
    if (refcount_dec_and_test(&bio->__bi_cnt)) {
        bio_uninit(bio);
        if (bio->allocated) kfree(bio);
    }
}
static inline void bio_set_dev(struct bio *bio, struct block_device *bdev) { bio->bi_bdev = bdev; }
static inline uint32_t bio_dev(const struct bio *bio) { return bio->bi_bdev->bd_dev; }
static inline enum req_op bio_op(const struct bio *bio) { return bio->bi_opf & REQ_OP_MASK; }
static inline unsigned int bio_sectors(const struct bio *bio) { return bio->bi_iter.bi_size >> SECTOR_SHIFT; }
static inline sector_t bio_end_sector(const struct bio *bio) { return bio->bi_iter.bi_sector + bio_sectors(bio); }
static inline int bio_add_page(struct bio *bio, struct page *page, unsigned int len, unsigned int offset)
{
    if (!page_range_valid(page, offset, len) || !len || len > INT32_MAX || offset >= PAGE_SIZE ||
        len > UINT32_MAX - bio->bi_iter.bi_size || !bio->bi_io_vec || bio->bi_vcnt >= bio->bi_max_vecs)
        return 0;
    bvec_set_page(&bio->bi_io_vec[bio->bi_vcnt++], page, len, offset);
    bio->bi_iter.bi_size += len;
    return (int)len;
}
static inline void bio_advance_iter(const struct bio *bio, struct bvec_iter *iter,
                                   unsigned int bytes)
{
    if (bvec_iter_advance(bio->bi_io_vec, iter, bytes))
        iter->bi_sector += bytes >> SECTOR_SHIFT;
}
static inline void bio_advance(struct bio *bio, unsigned int bytes)
{
    bio_advance_iter(bio, &bio->bi_iter, bytes);
}
#define bio_iter_iovec(bio, iter) bvec_iter_bvec((bio)->bi_io_vec, (iter))
#define bio_iovec(bio) bio_iter_iovec((bio), (bio)->bi_iter)
#define bio_for_each_segment(bv, bio, iter) \
    for ((iter) = (bio)->bi_iter; (iter).bi_size && \
         (((bv) = bio_iter_iovec((bio), (iter))), true); \
         bio_advance_iter((bio), &(iter), (bv).bv_len))
#define bio_for_each_bvec(bv, bio, iter) \
    for ((iter) = (bio)->bi_iter; (iter).bi_size && \
         (((bv) = mp_bvec_iter_bvec((bio)->bi_io_vec, (iter))), true); \
         bio_advance_iter((bio), &(iter), (bv).bv_len))
#define bio_for_each_bvec_all(bv, bio, i) \
    for ((i) = 0; (i) < (bio)->bi_vcnt && (((bv) = &(bio)->bi_io_vec[i]), true); ++(i))
static inline void *bio_data(struct bio *bio)
{
    if (!bio->bi_iter.bi_size || !bio->bi_io_vec || bio->bi_iter.bi_idx >= bio->bi_vcnt)
        return NULL;
    const struct bio_vec *vec = &bio->bi_io_vec[bio->bi_iter.bi_idx];
    if (!vec->bv_page || !page_address(vec->bv_page) || bio->bi_iter.bi_bvec_done >= vec->bv_len)
        return NULL;
    return (unsigned char *)page_address(vec->bv_page) + vec->bv_offset + bio->bi_iter.bi_bvec_done;
}
void zero_fill_bio(struct bio *bio);
static inline void bio_endio(struct bio *bio)
{
    if (__atomic_exchange_n(&bio->completed, true, __ATOMIC_ACQ_REL))
        return;
    if (bio->bi_end_io)
        bio->bi_end_io(bio);
}
static inline void bio_io_error(struct bio *bio)
{
    bio->bi_status = BLK_STS_IOERR;
    bio_endio(bio);
}
int submit_bio_wait(struct bio *bio);
void submit_bio(struct bio *bio);
#endif
