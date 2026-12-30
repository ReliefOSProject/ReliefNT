/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_KFIFO_H
#define _LINUX_KFIFO_H
#include <linux/types.h>
#include <linux/spinlock.h>

struct __kfifo {
    unsigned int in, out, mask, esize;
    void *data;
};

#define STRUCT_KFIFO(type_, size_) struct { \
    union { struct __kfifo kfifo; type_ *type; const type_ *const_type; }; \
    type_ buf[(size_) && (((size_) & ((size_) - 1)) || (size_) < 2) ? -1 : (size_)]; \
}
#define STRUCT_KFIFO_PTR(type_) STRUCT_KFIFO(type_, 0)
#define DECLARE_KFIFO_PTR(name, type) STRUCT_KFIFO_PTR(type) name
#define DECLARE_KFIFO(name, type, size) STRUCT_KFIFO(type, size) name
#define DEFINE_KFIFO(name, type, size) DECLARE_KFIFO(name, type, size) = { \
    .kfifo = { .mask = (size) - 1, .esize = sizeof(type), .data = (name).buf } }
struct kfifo {
    union { struct __kfifo kfifo; unsigned char *type; const unsigned char *const_type; };
    unsigned char buf[0];
};

int __kfifo_alloc(struct __kfifo *fifo, unsigned int size, size_t esize, gfp_t gfp);
void __kfifo_free(struct __kfifo *fifo);
int __kfifo_init(struct __kfifo *fifo, void *buffer, unsigned int size, size_t esize);
unsigned int __kfifo_in(struct __kfifo *fifo, const void *buf, unsigned int len);
unsigned int __kfifo_out(struct __kfifo *fifo, void *buf, unsigned int len);
unsigned int __kfifo_out_peek(struct __kfifo *fifo, void *buf, unsigned int len);
unsigned int __kfifo_out_linear(struct __kfifo *fifo, unsigned int *tail, unsigned int n);
int __kfifo_from_user(struct __kfifo *fifo, const void __user *from, unsigned long len,
                      unsigned int *copied);
int __kfifo_to_user(struct __kfifo *fifo, void __user *to, unsigned long len,
                    unsigned int *copied);

struct scatterlist;
unsigned int __kfifo_dma_in_prepare(struct __kfifo *fifo, struct scatterlist *sgl, int nents,
                                    unsigned int len, dma_addr_t dma);
unsigned int __kfifo_dma_out_prepare(struct __kfifo *fifo, struct scatterlist *sgl, int nents,
                                     unsigned int len, dma_addr_t dma);
#define kfifo_dma_in_prepare_mapped(f, sg, n, len, dma) \
    __kfifo_dma_in_prepare(&(f)->kfifo, sg, n, len, dma)
#define kfifo_dma_out_prepare_mapped(f, sg, n, len, dma) \
    __kfifo_dma_out_prepare(&(f)->kfifo, sg, n, len, dma)
#define kfifo_dma_in_prepare(f, sg, n, len) \
    kfifo_dma_in_prepare_mapped(f, sg, n, len, ~(dma_addr_t)0)
#define kfifo_dma_out_prepare(f, sg, n, len) \
    kfifo_dma_out_prepare_mapped(f, sg, n, len, ~(dma_addr_t)0)
#define kfifo_dma_in_finish(f, len) \
    ((void)__atomic_add_fetch(&(f)->kfifo.in, (len) / sizeof(*(f)->type), __ATOMIC_RELEASE))
#define kfifo_dma_out_finish(f, len) kfifo_skip_count(f, (len) / sizeof(*(f)->type))

#define INIT_KFIFO(fifo) do { \
    __typeof__(&(fifo)) __q = &(fifo); \
    __q->kfifo = (struct __kfifo){ .esize = sizeof(*__q->type), \
        .mask = sizeof(__q->buf) ? sizeof(__q->buf) / sizeof(*__q->type) - 1 : 0, \
        .data = sizeof(__q->buf) ? __q->buf : NULL }; \
} while (0)
#define kfifo_init(f, b, n) __kfifo_init(&(f)->kfifo, (b), (n), sizeof(*(f)->type))
#define kfifo_alloc(f, n, gfp) __kfifo_alloc(&(f)->kfifo, (n), sizeof(*(f)->type), (gfp))
#define kfifo_free(f) __kfifo_free(&(f)->kfifo)
#define kfifo_initialized(f) ((f)->kfifo.mask != 0)
#define kfifo_esize(f) ((f)->kfifo.esize)
#define kfifo_size(f) ((f)->kfifo.mask + 1u)
#define kfifo_len(f) (__atomic_load_n(&(f)->kfifo.in, __ATOMIC_ACQUIRE) - \
                      __atomic_load_n(&(f)->kfifo.out, __ATOMIC_ACQUIRE))
#define kfifo_avail(f) (kfifo_size(f) - kfifo_len(f))
#define kfifo_is_empty(f) (!kfifo_len(f))
#define kfifo_is_full(f) (kfifo_len(f) > (f)->kfifo.mask)
#define kfifo_reset(f) do { (f)->kfifo.in = (f)->kfifo.out = 0; } while (0)
#define kfifo_reset_out(f) __atomic_store_n(&(f)->kfifo.out, (f)->kfifo.in, __ATOMIC_RELEASE)
#define kfifo_skip_count(f, n) ((void)__atomic_add_fetch(&(f)->kfifo.out, (n), __ATOMIC_RELEASE))
#define kfifo_skip(f) kfifo_skip_count(f, 1)
#define kfifo_peek_len(f) (kfifo_len(f) * kfifo_esize(f))
#define kfifo_in(f, p, n) __kfifo_in(&(f)->kfifo, (p), (n))
#define kfifo_out(f, p, n) __kfifo_out(&(f)->kfifo, (p), (n))
#define kfifo_out_peek(f, p, n) __kfifo_out_peek(&(f)->kfifo, (p), (n))
#define kfifo_out_linear(f, tail, n) __kfifo_out_linear(&(f)->kfifo, (tail), (n))
#define kfifo_out_linear_ptr(f, p, n) ({ \
    unsigned int __tail, __n = kfifo_out_linear(f, &__tail, n); \
    *(p) = (__typeof__((f)->type))(f)->kfifo.data + __tail; __n; \
})
#define kfifo_put(f, val) ({ __typeof__(*(f)->type) __v = (val); kfifo_in(f, &__v, 1); })
#define kfifo_get(f, p) kfifo_out(f, p, 1)
#define kfifo_peek(f, p) kfifo_out_peek(f, p, 1)
#define kfifo_from_user(f,p,n,c) __kfifo_from_user(&(f)->kfifo, p, n, c)
#define kfifo_to_user(f,p,n,c) __kfifo_to_user(&(f)->kfifo, p, n, c)
#define __kfifo_locked(op, f, p, n, lock) ({ \
    unsigned long __flags; spin_lock_irqsave(lock, __flags); \
    unsigned int __n = op(f, p, n); spin_unlock_irqrestore(lock, __flags); __n; \
})
#define kfifo_in_spinlocked(f,p,n,l) __kfifo_locked(kfifo_in,f,p,n,l)
#define kfifo_out_spinlocked(f,p,n,l) __kfifo_locked(kfifo_out,f,p,n,l)
#endif
