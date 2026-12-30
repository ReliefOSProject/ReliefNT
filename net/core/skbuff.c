/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/etherdevice.h>
#include <reliefnt/export.h>

/** @brief Place shared metadata at an aligned offset following the linear region. */
static unsigned char *alloc_head(unsigned int size, gfp_t flags, unsigned int *end)
{
    if (size > INT32_MAX - 15) return NULL;
    unsigned int capacity = (size + 15U) & ~15U;
    unsigned char *head = kmalloc(capacity + sizeof(struct skb_shared_info), flags);
    if (!head) return NULL;
    struct skb_shared_info *info = (void *)(head + capacity);
    info->nr_frags = 0;
    refcount_set(&info->dataref, 1);
    *end = capacity;
    return head;
}

static void release_head(unsigned char *head, unsigned int end)
{
    struct skb_shared_info *info = (void *)(head + end);
    if (!refcount_dec_and_test(&info->dataref)) return;
    for (unsigned int i = 0; i < info->nr_frags; ++i)
        put_page(skb_frag_page(&info->frags[i]));
    kfree(head);
}

struct sk_buff *alloc_skb(unsigned int size, gfp_t flags)
{
    struct sk_buff *skb = kzalloc(sizeof(*skb), flags);
    if (!skb) return NULL;
    skb->head = alloc_head(size, flags, &skb->end);
    if (!skb->head) {
        kfree(skb);
        return NULL;
    }
    skb->truesize = sizeof(*skb) + skb->end + sizeof(struct skb_shared_info);
    skb->mac_header = skb->transport_header = UINT16_MAX;
    skb->data = skb->head;
    refcount_set(&skb->users, 1);
    return skb;
}
EXPORT_SYMBOL(alloc_skb);

void kfree_skb(struct sk_buff *skb)
{
    if (skb && refcount_dec_and_test(&skb->users)) {
        release_head(skb->head, skb->end);
        kfree(skb);
    }
}
EXPORT_SYMBOL(kfree_skb);

/** @brief Duplicate the packet header while retaining the same data and fragment references. */
static struct sk_buff *clone_header(const struct sk_buff *skb, gfp_t flags)
{
    struct sk_buff *clone = kmalloc(sizeof(*skb), flags);
    if (!clone) return NULL;
    __builtin_memcpy(clone, skb, offsetof(struct sk_buff, users));
    clone->prev = clone->next = NULL;
    refcount_set(&clone->users, 1);
    refcount_inc(&skb_shinfo(skb)->dataref);
    return clone;
}
struct sk_buff *skb_clone(struct sk_buff *skb, gfp_t flags)
{
    return clone_header(skb, flags);
}
EXPORT_SYMBOL(skb_clone);

/** @brief Copy a logical packet interval, including pulled headers at negative offsets. */
int skb_copy_bits(const struct sk_buff *skb, int offset, void *to, int len)
{
    if (len < 0 || offset < -(int)skb_headroom(skb) || (int64_t)offset + len > skb->len ||
        (len && !to)) return -EFAULT;
    unsigned char *dst = to;
    int64_t available = (int64_t)skb_headlen(skb) - offset;
    if (available > 0 && len) {
        int n = available < len ? (int)available : len;
        __builtin_memcpy(dst, skb->data + offset, n);
        len -= n;
        dst += n;
    }
    unsigned int skip = available < 0 ? (unsigned int)-available : 0;
    const struct skb_shared_info *info = skb_shinfo(skb);
    for (unsigned int i = 0; len && i < info->nr_frags; ++i) {
        const skb_frag_t *frag = &info->frags[i];
        unsigned int n = skb_frag_size(frag);
        if (skip >= n) {
            skip -= n;
            continue;
        }
        n -= skip;
        if (n > (unsigned int)len) n = len;
        __builtin_memcpy(dst, (unsigned char *)skb_frag_address(frag) + skip, n);
        dst += n;
        len -= n;
        skip = 0;
    }
    return len ? -EFAULT : 0;
}
EXPORT_SYMBOL(skb_copy_bits);

/** @brief Append a receive fragment, taking over the supplied page reference. */
void skb_add_rx_frag(struct sk_buff *skb, int i, struct page *page, int off, int size,
                     unsigned int truesize)
{
    struct skb_shared_info *info = skb_shinfo(skb);
    if (i != info->nr_frags || i >= MAX_SKB_FRAGS || skb_cloned(skb) || off < 0 ||
        size <= 0 || !page || !page->head || !page_range_valid(page, off, size) ||
        (unsigned int)size > INT32_MAX - skb->len || truesize > UINT32_MAX - skb->truesize) {
        if (page) put_page(page);
        return;
    }
    bvec_set_page(&info->frags[info->nr_frags++], page, size, off);
    skb->len += size;
    skb->data_len += size;
    skb->truesize += truesize;
}
EXPORT_SYMBOL(skb_add_rx_frag);

static bool header_fits(uint16_t offset, unsigned int delta)
{
    return offset == UINT16_MAX || delta < (unsigned int)UINT16_MAX - offset;
}

/** @brief Detach shared backing only after every allocation and copy has succeeded. */
static int replace_head(struct sk_buff *skb, unsigned int before, unsigned int after,
                        gfp_t flags, bool linear)
{
    unsigned int extra = linear ? skb->data_len : 0;
    uint64_t size = (uint64_t)skb->end + before + after + extra;
    if (skb_shared(skb)) return -EINVAL;
    if (size > INT32_MAX || !header_fits(skb->mac_header, before) ||
        !header_fits(skb->network_header, before) || !header_fits(skb->transport_header, before))
        return -ENOMEM;
    unsigned int end;
    unsigned char *head = alloc_head(size, flags, &end);
    if (!head) return -ENOMEM;
    struct skb_shared_info *info = (void *)(head + end);
    struct skb_shared_info *old = skb_shinfo(skb);
    unsigned int room = skb_headroom(skb);
    __builtin_memcpy(head + before, skb->head, skb->tail);
    if (linear) {
        if (skb_copy_bits(skb, skb_headlen(skb), head + before + skb->tail, extra)) {
            kfree(head);
            return -EFAULT;
        }
        skb->truesize = sizeof(*skb) + end + sizeof(*info);
        skb->data_len = 0;
    } else {
        if (end - skb->end > UINT32_MAX - skb->truesize) {
            kfree(head);
            return -ENOMEM;
        }
        for (unsigned int i = 0; i < old->nr_frags; ++i) {
            info->frags[i] = old->frags[i];
            get_page(info->frags[i].bv_page);
        }
        info->nr_frags = old->nr_frags;
        skb->truesize += end - skb->end;
    }
    release_head(skb->head, skb->end);
    skb->head = head;
    skb->data = head + before + room;
    skb->tail += before + extra;
    skb->end = end;
    if (skb->mac_header != UINT16_MAX) skb->mac_header += before;
    if (skb->network_header != UINT16_MAX) skb->network_header += before;
    if (skb->transport_header != UINT16_MAX) skb->transport_header += before;
    return 0;
}

int pskb_expand_head(struct sk_buff *skb, int nhead, int ntail, gfp_t flags)
{
    if (nhead < 0 || ntail < 0) return -EINVAL;
    return replace_head(skb, nhead, ntail, flags, false);
}
EXPORT_SYMBOL(pskb_expand_head);

int __skb_linearize(struct sk_buff *skb)
{
    return replace_head(skb, 0, 0, GFP_ATOMIC, true);
}
EXPORT_SYMBOL(__skb_linearize);

struct sk_buff *skb_copy(const struct sk_buff *skb, gfp_t flags)
{
    struct sk_buff *copy = clone_header(skb, flags);
    if (!copy) return NULL;
    if (replace_head(copy, 0, 0, flags, true)) {
        kfree_skb(copy);
        return NULL;
    }
    return copy;
}
EXPORT_SYMBOL(skb_copy);

struct sk_buff *__netdev_alloc_skb(struct net_device *dev, unsigned int len, gfp_t flags)
{
    if (len > UINT32_MAX - NET_SKB_PAD)
        return NULL;
    struct sk_buff *skb = alloc_skb(len + NET_SKB_PAD, flags);
    if (skb) {
        skb_reserve(skb, NET_SKB_PAD);
        skb->dev = dev;
    }
    return skb;
}
EXPORT_SYMBOL(__netdev_alloc_skb);

__be16 eth_type_trans(struct sk_buff *skb, struct net_device *dev)
{
    if (skb_headlen(skb) < ETH_HLEN)
        return 0;
    skb->dev = dev;
    skb_reset_mac_header(skb);
    __be16 proto = eth_hdr(skb)->h_proto;
    skb_pull(skb, ETH_HLEN);
    if (__builtin_bswap16(proto) >= 0x0600)
        return proto;
    /* IEEE 802.3 length field: distinguish raw IPX from an LLC payload. */
    return __builtin_bswap16(skb_headlen(skb) >= 2 && skb->data[0] == 0xff &&
                             skb->data[1] == 0xff ? 0x0001 : 0x0004);
}
EXPORT_SYMBOL(eth_type_trans);

void skb_queue_head(struct sk_buff_head *list, struct sk_buff *skb)
{
    unsigned long flags;
    spin_lock_irqsave(&list->lock, flags);
    __skb_queue_head(list, skb);
    spin_unlock_irqrestore(&list->lock, flags);
}
EXPORT_SYMBOL(skb_queue_head);

void skb_queue_tail(struct sk_buff_head *list, struct sk_buff *skb)
{
    unsigned long flags;
    spin_lock_irqsave(&list->lock, flags);
    __skb_queue_tail(list, skb);
    spin_unlock_irqrestore(&list->lock, flags);
}
EXPORT_SYMBOL(skb_queue_tail);

struct sk_buff *skb_dequeue(struct sk_buff_head *list)
{
    unsigned long flags;
    spin_lock_irqsave(&list->lock, flags);
    struct sk_buff *skb = __skb_dequeue(list);
    spin_unlock_irqrestore(&list->lock, flags);
    return skb;
}
EXPORT_SYMBOL(skb_dequeue);

struct sk_buff *skb_dequeue_tail(struct sk_buff_head *list)
{
    unsigned long flags;
    spin_lock_irqsave(&list->lock, flags);
    struct sk_buff *skb = __skb_dequeue_tail(list);
    spin_unlock_irqrestore(&list->lock, flags);
    return skb;
}
EXPORT_SYMBOL(skb_dequeue_tail);

void skb_unlink(struct sk_buff *skb, struct sk_buff_head *list)
{
    unsigned long flags;
    spin_lock_irqsave(&list->lock, flags);
    __skb_unlink(skb, list);
    spin_unlock_irqrestore(&list->lock, flags);
}
EXPORT_SYMBOL(skb_unlink);

void skb_queue_purge(struct sk_buff_head *list)
{
    struct sk_buff *skb;
    while ((skb = skb_dequeue(list)))
        kfree_skb(skb);
}
EXPORT_SYMBOL(skb_queue_purge);
