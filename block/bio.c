/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/spinlock.h>
#include <linux/bio.h>
#include <linux/string.h>
#include <reliefnt/export.h>
#include <reliefnt/storage_context.h>
#include <linux/workqueue.h>

/** @brief Zero only the remaining range, preserving the caller's iterator. */
void zero_fill_bio(struct bio *bio)
{
    struct bio_vec bv;
    struct bvec_iter iter;
    bio_for_each_bvec(bv, bio, iter)
        memset(bvec_virt(&bv), 0, bv.bv_len);
}
EXPORT_SYMBOL(zero_fill_bio);

/* The caller holds an open device reference. Check every vector before a
 * write or preflush so invalid trailing ranges cannot mutate the medium. */
static int check_bio(const struct bio *bio)
{
    if (!bio || !bio->bi_bdev || !bio->bi_bdev->bd_queue)
        return -EINVAL;
    if (bio->bi_opf & ~(REQ_OP_MASK | REQ_SYNC | REQ_META | REQ_PREFLUSH | REQ_FUA))
        return -EOPNOTSUPP;
    if (bio_op(bio) == REQ_OP_FLUSH)
        return bio->bi_iter.bi_size ? -EINVAL : 0;
    if (bio_op(bio) != REQ_OP_READ && bio_op(bio) != REQ_OP_WRITE)
        return -EOPNOTSUPP;
    if (bio_op(bio) == REQ_OP_WRITE && bdev_read_only(bio->bi_bdev))
        return -EROFS;
    unsigned int size = bdev_logical_block_size(bio->bi_bdev);
    sector_t sectors = bdev_nr_sectors(bio->bi_bdev);
    if (size < SECTOR_SIZE || (size & (size - 1)) || bio->bi_iter.bi_sector % (size >> SECTOR_SHIFT) ||
        bio->bi_iter.bi_sector > sectors || bio_sectors(bio) > sectors - bio->bi_iter.bi_sector ||
        bio->bi_iter.bi_size % size || bio->bi_iter.bi_idx > bio->bi_vcnt ||
        bio->bi_vcnt > bio->bi_max_vecs || (bio->bi_vcnt && !bio->bi_io_vec))
        return -EINVAL;
    struct bvec_iter iter = bio->bi_iter;
    while (iter.bi_size) {
        if (iter.bi_idx >= bio->bi_vcnt) return -EINVAL;
        const struct bio_vec *vec = &bio->bi_io_vec[iter.bi_idx];
        if (iter.bi_bvec_done >= vec->bv_len || vec->bv_offset >= PAGE_SIZE ||
            vec->bv_len > UINT32_MAX - vec->bv_offset ||
            !page_range_valid(vec->bv_page, vec->bv_offset, vec->bv_len))
            return -EINVAL;
        struct bio_vec live = mp_bvec_iter_bvec(bio->bi_io_vec, iter);
        if (live.bv_len % size) return -EINVAL;
        bio_advance_iter(bio, &iter, live.bv_len);
    }
    return 0;
}

static int submit_vectors(struct bio *bio)
{
    struct block_device_ref ref = {.device = bdev_whole(bio->bi_bdev)};
    if (bio_op(bio) == REQ_OP_FLUSH)
        return block_device_flush(&ref);
    bool write = bio_op(bio) == REQ_OP_WRITE;
    if (write && (bio->bi_opf & REQ_PREFLUSH)) {
        int rc = block_device_flush(&ref);
        if (rc)
            return rc;
    }
    unsigned int size = bdev_logical_block_size(ref.device);
    unsigned int ratio = size >> SECTOR_SHIFT;
    unsigned int limit = queue_max_sectors(bdev_get_queue(ref.device)) / ratio;
    if (!limit)
        return -EINVAL;
    sector_t block = (get_start_sect(bio->bi_bdev) + bio->bi_iter.bi_sector) / ratio;
    struct bvec_iter iter;
    struct bio_vec vec;
    bio_for_each_bvec(vec, bio, iter) {
        unsigned char *buffer = bvec_virt(&vec);
        unsigned int remaining = vec.bv_len / size;
        while (remaining) {
            unsigned int n = remaining < limit ? remaining : limit;
            int rc = write ? block_device_write(&ref, block, n, buffer) :
                             block_device_read(&ref, block, n, buffer);
            if (rc)
                return rc;
            block += n;
            remaining -= n;
            buffer += (size_t)n * size;
        }
    }
    return write && (bio->bi_opf & REQ_FUA) ? block_device_flush(&ref) : 0;
}

int submit_bio_wait(struct bio *bio)
{
    int rc = check_bio(bio);
    if (!rc) {
        struct storage_io_context saved;
        storage_kernel_context_enter(&saved);
        rc = submit_vectors(bio);
        storage_kernel_context_leave(&saved);
    }
    if (bio) {
        bio->bi_status = errno_to_blk_status(rc);
    }
    return rc;
}
EXPORT_SYMBOL(submit_bio_wait);

/* Keep work storage outside the bio. An end_io routine may release the final
 * reference, reset the bio, or submit a follow-up from the same callback. */
static DEFINE_RAW_SPINLOCK(pending_lock);
static struct bio *pending_head, *pending_tail;
static void drain_bios(struct work_struct *work);
static DECLARE_WORK(bio_work, drain_bios);

/** @brief Process a bounded FIFO batch, dropping the lock before I/O and completion. */
static void drain_bios(struct work_struct *work)
{
    uint64_t flags;
    for (unsigned int n = 0; n < 32; ++n) {
        raw_spin_lock_irqsave(&pending_lock, flags);
        struct bio *bio = pending_head;
        if (bio) {
            pending_head = bio->bi_next;
            if (!pending_head) pending_tail = NULL;
            bio->bi_next = NULL;
        }
        raw_spin_unlock_irqrestore(&pending_lock, flags);
        if (!bio) return;

        struct block_device *bdev = bio->bi_bdev;
        struct block_device_ref ref = { .device = bdev_whole(bdev) };
        struct module *owner = bio->end_io_owner;
        (void)submit_bio_wait(bio);
        bio_endio(bio);
        put_device(bdev_dev(bdev));
        block_device_put(&ref);
        module_execution_put(owner);
    }
    raw_spin_lock_irqsave(&pending_lock, flags);
    bool more = pending_head != NULL;
    raw_spin_unlock_irqrestore(&pending_lock, flags);
    if (more) schedule_work(work);
}

/** @brief Transfer one submission to the workqueue while retaining both code owners. */
void submit_bio(struct bio *bio)
{
    if (!bio || __atomic_load_n(&bio->completed, __ATOMIC_ACQUIRE) ||
        __atomic_exchange_n(&bio->submitted, true, __ATOMIC_ACQ_REL))
        return;
    struct block_device_ref ref = {0};
    struct module *owner = bio->end_io_owner;
    bool pinned = module_execution_get(owner);
    int rc = pinned && bio->bi_bdev ? block_device_retain(bdev_whole(bio->bi_bdev), &ref) : -ENODEV;
    if (!rc && !get_device(bdev_dev(bio->bi_bdev))) {
        block_device_put(&ref);
        rc = -ENODEV;
    }
    if (rc) {
        bio->bi_status = errno_to_blk_status(rc);
        bio_endio(bio);
        if (pinned) module_execution_put(owner);
        return;
    }
    uint64_t flags;
    raw_spin_lock_irqsave(&pending_lock, flags);
    bio->bi_next = NULL;
    if (pending_tail) pending_tail->bi_next = bio;
    else pending_head = bio;
    pending_tail = bio;
    raw_spin_unlock_irqrestore(&pending_lock, flags);
    schedule_work(&bio_work);
}
EXPORT_SYMBOL(submit_bio);
