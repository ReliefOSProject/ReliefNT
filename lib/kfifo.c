/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/dma-mapping.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/kfifo.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

int __kfifo_alloc(struct __kfifo *f, unsigned int size, size_t esize, gfp_t gfp)
{
    *f = (struct __kfifo){ .esize = esize };
    if (size < 2 || size > (1U << 31) || !esize) return -EINVAL;
    unsigned int capacity = 1u << (32 - __builtin_clz(size - 1));
    f->data = kmalloc_array(capacity, esize, gfp);
    if (!f->data) return -ENOMEM;
    f->mask = capacity - 1;
    return 0;
}
EXPORT_SYMBOL(__kfifo_alloc);

void __kfifo_free(struct __kfifo *f)
{
    kfree(f->data);
    *f = (struct __kfifo){0};
}
EXPORT_SYMBOL(__kfifo_free);

int __kfifo_init(struct __kfifo *f, void *buffer, unsigned int size, size_t esize)
{
    *f = (struct __kfifo){ .esize = esize, .data = buffer };
    if (!esize || size / esize < 2) return -EINVAL;
    f->mask = (1u << (31 - __builtin_clz(size / esize))) - 1;
    return 0;
}
EXPORT_SYMBOL(__kfifo_init);

unsigned int __kfifo_out_linear(struct __kfifo *f, unsigned int *tail, unsigned int n)
{
    unsigned int out = f->out;
    unsigned int available = __atomic_load_n(&f->in, __ATOMIC_ACQUIRE) - out;
    *tail = out & f->mask;
    if (n > available) n = available;
    unsigned int end = f->mask + 1 - *tail;
    return n > end ? end : n;
}
EXPORT_SYMBOL(__kfifo_out_linear);

/* Single producers and consumers publish complete elements with release
 * stores. Only the two segments on either side of the wrap can be touched. */
static unsigned int transfer(struct __kfifo *f, void *data, unsigned int n, bool writing,
                             bool user, int *err)
{
    unsigned int index = writing ? f->in : f->out;
    unsigned int limit = writing ?
        f->mask + 1 - (index - __atomic_load_n(&f->out, __ATOMIC_ACQUIRE)) :
        __atomic_load_n(&f->in, __ATOMIC_ACQUIRE) - index;
    if (n > limit) n = limit;
    unsigned int done = 0;
    while (done < n) {
        unsigned int pos = (index + done) & f->mask;
        unsigned int run = f->mask + 1 - pos;
        if (run > n - done) run = n - done;
        size_t bytes = (size_t)run * f->esize;
        void *slot = (u8 *)f->data + (size_t)pos * f->esize;
        void *buf = (u8 *)data + (size_t)done * f->esize;
        if (user) {
            size_t left = writing ? copy_from_user(slot, buf, bytes) : copy_to_user(buf, slot, bytes);
            if (left) {
                *err = -EFAULT;
                done += (bytes - left) / f->esize;
                break;
            }
        } else if (writing) __builtin_memcpy(slot, buf, bytes);
        else __builtin_memcpy(buf, slot, bytes);
        done += run;
    }
    return done;
}

unsigned int __kfifo_in(struct __kfifo *f, const void *buf, unsigned int len)
{
    unsigned int n = transfer(f, (void *)buf, len, true, false, NULL);
    __atomic_store_n(&f->in, f->in + n, __ATOMIC_RELEASE);
    return n;
}
EXPORT_SYMBOL(__kfifo_in);

unsigned int __kfifo_out_peek(struct __kfifo *f, void *buf, unsigned int len)
{
    return transfer(f, buf, len, false, false, NULL);
}
EXPORT_SYMBOL(__kfifo_out_peek);

unsigned int __kfifo_out(struct __kfifo *f, void *buf, unsigned int len)
{
    unsigned int n = __kfifo_out_peek(f, buf, len);
    __atomic_store_n(&f->out, f->out + n, __ATOMIC_RELEASE);
    return n;
}
EXPORT_SYMBOL(__kfifo_out);

static int transfer_user(struct __kfifo *f, void *ptr, unsigned long len,
                         unsigned int *copied, bool writing)
{
    int rc = 0;
    unsigned long count = len / f->esize;
    if (count > f->mask + 1) count = f->mask + 1;
    unsigned int n = transfer(f, ptr, count, writing, true, &rc);
    unsigned int *index = writing ? &f->in : &f->out;
    __atomic_store_n(index, *index + n, __ATOMIC_RELEASE);
    *copied = n * f->esize;
    return rc;
}

int __kfifo_from_user(struct __kfifo *f, const void __user *from, unsigned long len,
                      unsigned int *copied)
{
    return transfer_user(f, (void *)from, len, copied, true);
}
EXPORT_SYMBOL(__kfifo_from_user);

int __kfifo_to_user(struct __kfifo *f, void __user *to, unsigned long len,
                    unsigned int *copied)
{
    return transfer_user(f, to, len, copied, false);
}
EXPORT_SYMBOL(__kfifo_to_user);

/* One contiguous span on each side of the ring boundary. The caller
 * advances the producer/consumer cursor only after DMA completion. */
static unsigned int kfifo_dma_prepare(struct __kfifo *f, struct scatterlist *sg, int nents,
                                      unsigned int len, dma_addr_t dma, bool input)
{
    unsigned int in = __atomic_load_n(&f->in, __ATOMIC_ACQUIRE);
    unsigned int out = __atomic_load_n(&f->out, __ATOMIC_ACQUIRE);
    unsigned int space = input ? f->mask + 1 - (in - out) : in - out;
    unsigned int pos = (input ? in : out) & f->mask;
    if (len > space) len = space;
    unsigned int nr = 0;
    while (sg && len && nents-- > 0) {
        unsigned int span = f->mask + 1 - pos;
        if (span > len) span = len;
        size_t offset = (size_t)pos * f->esize;
        sg_set_buf(sg, f->data + offset, span * f->esize);
        if (dma != DMA_MAPPING_ERROR) {
            sg_dma_len(sg) = sg->length;
            sg_dma_address(sg) = dma + offset;
        }
        ++nr;
        len -= span;
        pos = 0;
        if (len && nents > 0) sg = sg_next(sg);
    }
    return nr;
}

unsigned int __kfifo_dma_in_prepare(struct __kfifo *f, struct scatterlist *sgl, int nents,
                                    unsigned int len, dma_addr_t dma)
{
    return kfifo_dma_prepare(f, sgl, nents, len, dma, true);
}
EXPORT_SYMBOL(__kfifo_dma_in_prepare);

unsigned int __kfifo_dma_out_prepare(struct __kfifo *f, struct scatterlist *sgl, int nents,
                                     unsigned int len, dma_addr_t dma)
{
    return kfifo_dma_prepare(f, sgl, nents, len, dma, false);
}
EXPORT_SYMBOL(__kfifo_dma_out_prepare);
