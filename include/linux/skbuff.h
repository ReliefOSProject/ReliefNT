/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_SKBUFF_H
#define RELIEFNT_LINUX_SKBUFF_H
#include <linux/types.h>
#include <linux/spinlock.h>
#include <linux/refcount.h>
#include <linux/slab.h>
#include <linux/bvec.h>
#include <linux/errno.h>

struct net_device;
#define MAX_SKB_FRAGS 17
typedef struct bio_vec skb_frag_t;
struct skb_shared_info {
    unsigned char nr_frags;
    refcount_t dataref;
    skb_frag_t frags[MAX_SKB_FRAGS];
};
/* Linear bytes and the fragment table share one lifetime. Each clone keeps
 * its own header and data cursor. All header offsets are relative to head. */
struct sk_buff {
    struct sk_buff *next, *prev;
    struct net_device *dev;
    unsigned char cb[48] __attribute__((aligned(8)));
    unsigned int len, data_len, truesize;
    __be16 protocol;
    u16 queue_mapping;
    uint16_t mac_header, network_header, transport_header;
    unsigned int tail, end;
    unsigned char *head, *data;
    refcount_t users;
};
struct sk_buff_head {
    struct sk_buff *next, *prev;
    u32 qlen;
    spinlock_t lock;
};

static inline void skb_set_queue_mapping(struct sk_buff *skb, u16 mapping)
{
    skb->queue_mapping = mapping;
}
static inline u16 skb_get_queue_mapping(const struct sk_buff *skb) { return skb->queue_mapping; }

static inline void __skb_queue_head_init(struct sk_buff_head *list)
{
    list->next = list->prev = (struct sk_buff *)list;
    list->qlen = 0;
}

static inline void skb_queue_head_init(struct sk_buff_head *list)
{
    spin_lock_init(&list->lock);
    __skb_queue_head_init(list);
}

static inline int skb_queue_empty(const struct sk_buff_head *list)
{
    return list->next == (const struct sk_buff *)list;
}

static inline u32 skb_queue_len(const struct sk_buff_head *list) { return list->qlen; }
static inline struct sk_buff *skb_peek(const struct sk_buff_head *list)
{
    return skb_queue_empty(list) ? NULL : list->next;
}
static inline struct sk_buff *skb_peek_tail(const struct sk_buff_head *list)
{
    return skb_queue_empty(list) ? NULL : list->prev;
}

static inline void __skb_insert(struct sk_buff *skb, struct sk_buff *prev,
                                struct sk_buff *next, struct sk_buff_head *list)
{
    skb->next = next;
    skb->prev = prev;
    prev->next = skb;
    next->prev = skb;
    ++list->qlen;
}
static inline void __skb_queue_tail(struct sk_buff_head *list, struct sk_buff *skb)
{
    __skb_insert(skb, list->prev, (struct sk_buff *)list, list);
}
static inline void __skb_queue_head(struct sk_buff_head *list, struct sk_buff *skb)
{
    __skb_insert(skb, (struct sk_buff *)list, list->next, list);
}
static inline void __skb_unlink(struct sk_buff *skb, struct sk_buff_head *list)
{
    skb->next->prev = skb->prev;
    skb->prev->next = skb->next;
    --list->qlen;
    skb->next = skb->prev = NULL;
}
static inline struct sk_buff *__skb_dequeue(struct sk_buff_head *list)
{
    struct sk_buff *skb = skb_peek(list);
    if (skb) __skb_unlink(skb, list);
    return skb;
}
static inline struct sk_buff *__skb_dequeue_tail(struct sk_buff_head *list)
{
    struct sk_buff *skb = skb_peek_tail(list);
    if (skb) __skb_unlink(skb, list);
    return skb;
}
#define skb_queue_walk(queue, skb) \
    for ((skb) = (queue)->next; (skb) != (struct sk_buff *)(queue); (skb) = (skb)->next)
#define skb_queue_walk_safe(queue, skb, tmp) \
    for ((skb) = (queue)->next, (tmp) = (skb)->next; (skb) != (struct sk_buff *)(queue); \
         (skb) = (tmp), (tmp) = (skb)->next)
void skb_queue_tail(struct sk_buff_head *list, struct sk_buff *skb);
void skb_queue_head(struct sk_buff_head *list, struct sk_buff *skb);
struct sk_buff *skb_dequeue(struct sk_buff_head *list);
struct sk_buff *skb_dequeue_tail(struct sk_buff_head *list);
void skb_unlink(struct sk_buff *skb, struct sk_buff_head *list);
void skb_queue_purge(struct sk_buff_head *list);

struct sk_buff *alloc_skb(unsigned int size, gfp_t flags);
struct sk_buff *skb_clone(struct sk_buff *skb, gfp_t flags);
struct sk_buff *skb_copy(const struct sk_buff *skb, gfp_t flags);
int skb_copy_bits(const struct sk_buff *skb, int offset, void *to, int len);
int pskb_expand_head(struct sk_buff *skb, int nhead, int ntail, gfp_t flags);
int __skb_linearize(struct sk_buff *skb);
void skb_add_rx_frag(struct sk_buff *skb, int i, struct page *page, int off, int size,
                     unsigned int truesize);
void kfree_skb(struct sk_buff *skb);
static inline void consume_skb(struct sk_buff *skb) { kfree_skb(skb); }
static inline void dev_kfree_skb_any(struct sk_buff *skb) { kfree_skb(skb); }
static inline void dev_consume_skb_any(struct sk_buff *skb) { consume_skb(skb); }
static inline struct sk_buff *skb_get(struct sk_buff *skb)
{
    refcount_inc(&skb->users);
    return skb;
}
static inline unsigned int skb_headlen(const struct sk_buff *skb) { return skb->len - skb->data_len; }
static inline unsigned int skb_headroom(const struct sk_buff *skb) { return skb->data - skb->head; }
static inline bool skb_is_nonlinear(const struct sk_buff *skb) { return skb->data_len != 0; }
static inline int skb_tailroom(const struct sk_buff *skb)
{
    return skb_is_nonlinear(skb) ? 0 : (int)(skb->end - skb->tail);
}
static inline struct skb_shared_info *skb_shinfo(const struct sk_buff *skb)
{
    return (struct skb_shared_info *)(skb->head + skb->end);
}
static inline bool skb_shared(const struct sk_buff *skb) { return refcount_read(&skb->users) != 1; }
static inline bool skb_cloned(const struct sk_buff *skb)
{
    return refcount_read(&skb_shinfo(skb)->dataref) != 1;
}
static inline struct page *skb_frag_page(const skb_frag_t *frag) { return frag->bv_page; }
static inline unsigned int skb_frag_off(const skb_frag_t *frag) { return frag->bv_offset; }
static inline unsigned int skb_frag_size(const skb_frag_t *frag) { return frag->bv_len; }
static inline void *skb_frag_address(const skb_frag_t *frag) { return bvec_virt(frag); }
static inline void skb_frag_ref(struct sk_buff *skb, int i) { get_page(skb_shinfo(skb)->frags[i].bv_page); }
static inline int skb_linearize(struct sk_buff *skb)
{
    return skb_is_nonlinear(skb) ? __skb_linearize(skb) : 0;
}
static inline bool pskb_may_pull(struct sk_buff *skb, unsigned int len)
{
    return len <= skb_headlen(skb) || (len <= skb->len && !skb_linearize(skb));
}
static inline int skb_cow_head(struct sk_buff *skb, unsigned int headroom)
{
    if (headroom > INT32_MAX) return -ENOMEM;
    int extra = headroom > skb_headroom(skb) ? (int)(headroom - skb_headroom(skb)) : 0;
    return extra || skb_cloned(skb) ? pskb_expand_head(skb, extra, 0, GFP_ATOMIC) : 0;
}
static inline void *skb_header_pointer(const struct sk_buff *skb, int offset, int len, void *buffer)
{
    if (len < 0 || offset < -(int)skb_headroom(skb)) return NULL;
    if ((int64_t)offset + len <= skb_headlen(skb)) return skb->data + offset;
    return !skb_copy_bits(skb, offset, buffer, len) ? buffer : NULL;
}
static inline unsigned char *skb_tail_pointer(const struct sk_buff *skb) { return skb->head + skb->tail; }
static inline void skb_reserve(struct sk_buff *skb, int len)
{
    if (len >= 0 && !skb->len && len <= skb_tailroom(skb)) {
        skb->data += len;
        skb->tail += len;
    }
}
static inline void *skb_put(struct sk_buff *skb, unsigned int len)
{
    if (skb_is_nonlinear(skb) || len > skb->end - skb->tail)
        return NULL;
    unsigned char *data = skb_tail_pointer(skb);
    skb->tail += len;
    skb->len += len;
    return data;
}
static inline void *skb_put_data(struct sk_buff *skb, const void *src, unsigned int len)
{
    void *dst = skb_put(skb, len);
    if (dst && len)
        __builtin_memcpy(dst, src, len);
    return dst;
}
static inline void *skb_push(struct sk_buff *skb, unsigned int len)
{
    if (len > skb_headroom(skb) || len > INT32_MAX - skb->len)
        return NULL;
    skb->data -= len;
    skb->len += len;
    return skb->data;
}
static inline void *skb_pull(struct sk_buff *skb, unsigned int len)
{
    if (len > skb_headlen(skb))
        return NULL;
    skb->data += len;
    skb->len -= len;
    return skb->data;
}
static inline void skb_trim(struct sk_buff *skb, unsigned int len)
{
    if (!skb_is_nonlinear(skb) && len < skb->len) {
        skb->tail -= skb->len - len;
        skb->len = len;
    }
}
static inline void skb_reset_mac_header(struct sk_buff *skb) { skb->mac_header = skb_headroom(skb); }
static inline void skb_reset_network_header(struct sk_buff *skb) { skb->network_header = skb_headroom(skb); }
static inline void skb_reset_transport_header(struct sk_buff *skb) { skb->transport_header = skb_headroom(skb); }
static inline unsigned char *skb_mac_header(const struct sk_buff *skb) { return skb->head + skb->mac_header; }
static inline unsigned char *skb_network_header(const struct sk_buff *skb) { return skb->head + skb->network_header; }
static inline unsigned char *skb_transport_header(const struct sk_buff *skb) { return skb->head + skb->transport_header; }
#endif
