/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/xarray.h>
#include <linux/errno.h>
#include <linux/slab.h>
#include <linux/export.h>

/* Sparse 64-way radix tree. Readers use the immutable shift to interpret
 * slots. Empty nodes are detached under xa_lock and freed after a grace period. */
struct xa_node {
    unsigned char shift, offset;
    struct xa_node *parent;
    struct rcu_head rcu;
    unsigned long present, marks[3];
    void __rcu *slots[XA_CHUNK_SIZE];
};

static unsigned int slot_at(unsigned long index, unsigned int shift)
{
    return (index >> shift) & XA_CHUNK_MASK;
}

static bool includes(const struct xa_node *node, unsigned long index)
{
    return (index >> node->shift) <= XA_CHUNK_MASK;
}

static struct xa_node *leaf_at(const struct xarray *xa, unsigned long index)
{
    struct xa_node *node = rcu_dereference(xa->xa_head);
    if (!node || !includes(node, index)) return NULL;
    while (node && node->shift)
        node = rcu_dereference(node->slots[slot_at(index, node->shift)]);
    return node;
}

static void *load_raw(const struct xarray *xa, unsigned long index)
{
    struct xa_node *leaf = leaf_at(xa, index);
    return leaf ? rcu_dereference(leaf->slots[index & XA_CHUNK_MASK]) : NULL;
}

void *xa_load(struct xarray *xa, unsigned long index)
{
    rcu_read_lock();
    void *value = load_raw(xa, index);
    rcu_read_unlock();
    return xa_is_zero(value) ? NULL : value;
}
EXPORT_SYMBOL(xa_load);

static struct xa_node *new_node(unsigned int shift, gfp_t gfp)
{
    struct xa_node *node = kzalloc(sizeof(*node), (gfp & ~__GFP_DIRECT_RECLAIM) | __GFP_NOWARN);
    if (node) node->shift = shift;
    return node;
}

static void prune(struct xarray *xa, struct xa_node *node)
{
    while (node && !node->present) {
        struct xa_node *parent = node->parent;
        if (parent) {
            rcu_assign_pointer(parent->slots[node->offset], NULL);
            __atomic_fetch_and(&parent->present, ~(1UL << node->offset), __ATOMIC_RELEASE);
        } else {
            rcu_assign_pointer(xa->xa_head, NULL);
        }
        kfree_rcu(node, rcu);
        node = parent;
    }
}

static struct xa_node *grow_path(struct xarray *xa, unsigned long index, gfp_t gfp)
{
    struct xa_node *root = rcu_access_pointer(xa->xa_head);
    if (xa->xa_flags & XA_FLAGS_ACCOUNT) gfp |= __GFP_ACCOUNT;
    if (!root) {
        unsigned int shift = 0;
        while ((index >> shift) > XA_CHUNK_MASK) shift += XA_CHUNK_SHIFT;
        root = new_node(shift, gfp);
        if (!root) return NULL;
        rcu_assign_pointer(xa->xa_head, root);
    }
    while (!includes(root, index)) {
        struct xa_node *parent = new_node(root->shift + XA_CHUNK_SHIFT, gfp);
        if (!parent) return NULL;
        parent->slots[0] = root;
        parent->present = 1;
        for (unsigned m = 0; m <= XA_MARK_MAX; ++m) parent->marks[m] = !!root->marks[m];
        root->parent = parent;
        root->offset = 0;
        rcu_assign_pointer(xa->xa_head, parent);
        root = parent;
    }
    struct xa_node *node = root;
    while (node->shift) {
        unsigned int offset = slot_at(index, node->shift);
        struct xa_node *next = node->slots[offset];
        if (!next) {
            next = new_node(node->shift - XA_CHUNK_SHIFT, gfp);
            if (!next) {
                prune(xa, node);
                return NULL;
            }
            next->parent = node;
            next->offset = offset;
            rcu_assign_pointer(node->slots[offset], next);
            __atomic_fetch_or(&node->present, 1UL << offset, __ATOMIC_RELEASE);
        }
        node = next;
    }
    return node;
}

static void update_mark(struct xarray *xa, struct xa_node *node, unsigned int offset,
                        xa_mark_t mark, bool set)
{
    if (mark > XA_MARK_MAX || !node || !node->slots[offset]) return;
    while (node) {
        unsigned long bit = 1UL << offset;
        if (set) {
            if (__atomic_fetch_or(&node->marks[mark], bit, __ATOMIC_RELEASE) & bit) return;
        } else {
            unsigned long old = __atomic_fetch_and(&node->marks[mark], ~bit, __ATOMIC_RELEASE);
            if (old != bit) return;
        }
        offset = node->offset;
        node = node->parent;
    }
    if (set) __atomic_fetch_or(&xa->xa_flags, XA_FLAGS_MARK(mark), __ATOMIC_RELEASE);
    else __atomic_fetch_and(&xa->xa_flags, ~XA_FLAGS_MARK(mark), __ATOMIC_RELEASE);
}

void *__xa_erase(struct xarray *xa, unsigned long index)
{
    struct xa_node *node = leaf_at(xa, index);
    unsigned int offset = index & XA_CHUNK_MASK;
    if (!node || !node->slots[offset]) return NULL;
    void *old = node->slots[offset];
    for (unsigned m = 0; m <= XA_MARK_MAX; ++m) update_mark(xa, node, offset, m, false);
    rcu_assign_pointer(node->slots[offset], NULL);
    __atomic_fetch_and(&node->present, ~(1UL << offset), __ATOMIC_RELEASE);
    prune(xa, node);
    return xa_is_zero(old) ? NULL : old;
}
EXPORT_SYMBOL(__xa_erase);

void *xa_erase(struct xarray *xa, unsigned long index)
{
    unsigned long flags;
    xa_lock_irqsave(xa, flags);
    void *old = __xa_erase(xa, index);
    xa_unlock_irqrestore(xa, flags);
    return old;
}
EXPORT_SYMBOL(xa_erase);

void *__xa_store(struct xarray *xa, unsigned long index, void *value, gfp_t gfp)
{
    if (!value) {
        if (!(xa->xa_flags & XA_FLAGS_TRACK_FREE)) return __xa_erase(xa, index);
        value = XA_ZERO_ENTRY;
    }
    if (xa_is_internal(value) && !xa_is_zero(value)) return xa_mk_internal(-EINVAL);
    struct xa_node *node = grow_path(xa, index, gfp);
    if (!node) return xa_mk_internal(-ENOMEM);
    unsigned int offset = index & XA_CHUNK_MASK;
    void *old = node->slots[offset];
    rcu_assign_pointer(node->slots[offset], value);
    __atomic_fetch_or(&node->present, 1UL << offset, __ATOMIC_RELEASE);
    return xa_is_zero(old) ? NULL : old;
}
EXPORT_SYMBOL(__xa_store);

void *xa_store(struct xarray *xa, unsigned long index, void *value, gfp_t gfp)
{
    unsigned long flags;
    xa_lock_irqsave(xa, flags);
    void *old = __xa_store(xa, index, value, gfp);
    xa_unlock_irqrestore(xa, flags);
    return old;
}
EXPORT_SYMBOL(xa_store);

void *__xa_cmpxchg(struct xarray *xa, unsigned long index, void *old, void *value, gfp_t gfp)
{
    void *found = load_raw(xa, index);
    if (found != old) return xa_is_zero(found) ? NULL : found;
    if (!value) return __xa_erase(xa, index);
    return __xa_store(xa, index, value, gfp);
}
EXPORT_SYMBOL(__xa_cmpxchg);

int __xa_insert(struct xarray *xa, unsigned long index, void *value, gfp_t gfp)
{
    if (load_raw(xa, index)) return -EBUSY;
    return xa_err(__xa_store(xa, index, value ? value : XA_ZERO_ENTRY, gfp));
}
EXPORT_SYMBOL(__xa_insert);

static int alloc_id(struct xarray *xa, u32 *id, void *entry, struct xa_limit limit, gfp_t gfp)
{
    unsigned long pos = limit.min;
    if (!pos && (xa->xa_flags & XA_FLAGS_ZERO_BUSY)) ++pos;
    while (pos <= limit.max) {
        struct xa_node *node = leaf_at(xa, pos);
        unsigned long occupied = node ? node->present : 0;
        unsigned long free = ~occupied & (~0UL << (pos & XA_CHUNK_MASK));
        pos &= ~XA_CHUNK_MASK;
        if (!free) {
            pos += XA_CHUNK_SIZE;
            continue;
        }
        pos += __builtin_ctzl(free);
        if (pos > limit.max) break;
        *id = pos;
        return __xa_insert(xa, pos, entry, gfp);
    }
    return -EBUSY;
}

int __xa_alloc(struct xarray *xa, u32 *id, void *entry, struct xa_limit limit, gfp_t gfp)
{
    return alloc_id(xa, id, entry, limit, gfp);
}
EXPORT_SYMBOL(__xa_alloc);

int __xa_alloc_cyclic(struct xarray *xa, u32 *id, void *entry, struct xa_limit limit,
                      u32 *next, gfp_t gfp)
{
    u32 start = *next > limit.min ? *next : limit.min;
    int ret = alloc_id(xa, id, entry, XA_LIMIT(start, limit.max), gfp);
    bool wrapped = xa->xa_flags & XA_FLAGS_ALLOC_WRAPPED;
    if (ret == -EBUSY && start != limit.min) {
        wrapped = true;
        ret = alloc_id(xa, id, entry, limit, gfp);
    }
    if (ret) return ret;
    *next = *id + 1;
    xa->xa_flags &= ~XA_FLAGS_ALLOC_WRAPPED;
    if (!*next) xa->xa_flags |= XA_FLAGS_ALLOC_WRAPPED;
    return wrapped ? 1 : 0;
}
EXPORT_SYMBOL(__xa_alloc_cyclic);

void __xa_set_mark(struct xarray *xa, unsigned long index, xa_mark_t mark)
{
    update_mark(xa, leaf_at(xa, index), index & XA_CHUNK_MASK, mark, true);
}
EXPORT_SYMBOL(__xa_set_mark);

void __xa_clear_mark(struct xarray *xa, unsigned long index, xa_mark_t mark)
{
    update_mark(xa, leaf_at(xa, index), index & XA_CHUNK_MASK, mark, false);
}
EXPORT_SYMBOL(__xa_clear_mark);

void xa_set_mark(struct xarray *xa, unsigned long index, xa_mark_t mark)
{
    unsigned long flags;
    xa_lock_irqsave(xa, flags);
    __xa_set_mark(xa, index, mark);
    xa_unlock_irqrestore(xa, flags);
}
EXPORT_SYMBOL(xa_set_mark);

void xa_clear_mark(struct xarray *xa, unsigned long index, xa_mark_t mark)
{
    unsigned long flags;
    xa_lock_irqsave(xa, flags);
    __xa_clear_mark(xa, index, mark);
    xa_unlock_irqrestore(xa, flags);
}
EXPORT_SYMBOL(xa_clear_mark);

bool xa_get_mark(struct xarray *xa, unsigned long index, xa_mark_t mark)
{
    if (mark > XA_MARK_MAX) return false;
    rcu_read_lock();
    struct xa_node *node = leaf_at(xa, index);
    bool set = node && (__atomic_load_n(&node->marks[mark], __ATOMIC_ACQUIRE) &
                        (1UL << (index & XA_CHUNK_MASK)));
    rcu_read_unlock();
    return set;
}
EXPORT_SYMBOL(xa_get_mark);

/* Descend only into populated subtrees whose upper bound reaches start.
 * The largest x86-64 key needs at most eleven radix levels. */
static void *find_slot(struct xa_node *node, unsigned long base, unsigned long *start,
                       unsigned long last, xa_mark_t mark)
{
    unsigned long *mask = mark == XA_PRESENT ? &node->present : &node->marks[mark];
    unsigned long candidates = __atomic_load_n(mask, __ATOMIC_ACQUIRE);
    if (*start > base) candidates &= ~0UL << slot_at(*start, node->shift);
    while (candidates) {
        unsigned int offset = __builtin_ctzl(candidates);
        candidates &= candidates - 1;
        unsigned long key = base | ((unsigned long)offset << node->shift);
        if (key > last) break;
        void *slot = rcu_dereference(node->slots[offset]);
        if (!slot || xa_is_zero(slot)) continue;
        if (node->shift) {
            void *entry = find_slot(slot, key, start, last, mark);
            if (entry) return entry;
        } else {
            *start = key;
            return slot;
        }
    }
    return NULL;
}

void *xa_find(struct xarray *xa, unsigned long *index, unsigned long max, xa_mark_t filter)
{
    if (*index > max || (filter != XA_PRESENT && filter > XA_MARK_MAX)) return NULL;
    rcu_read_lock();
    struct xa_node *root = rcu_dereference(xa->xa_head);
    void *entry = root && includes(root, *index) ? find_slot(root, 0, index, max, filter) : NULL;
    rcu_read_unlock();
    return entry;
}
EXPORT_SYMBOL(xa_find);

void *xa_find_after(struct xarray *xa, unsigned long *index, unsigned long max, xa_mark_t filter)
{
    if (*index >= max) return NULL;
    unsigned long start = *index + 1;
    void *entry = xa_find(xa, &start, max, filter);
    if (entry) *index = start;
    return entry;
}
EXPORT_SYMBOL(xa_find_after);

unsigned int xa_extract(struct xarray *xa, void **dst, unsigned long start, unsigned long max,
                        unsigned int n, xa_mark_t filter)
{
    unsigned int count = 0;
    while (count < n && start <= max) {
        void *entry = xa_find(xa, &start, max, filter);
        if (!entry) break;
        dst[count++] = entry;
        if (start == max) break;
        ++start;
    }
    return count;
}
EXPORT_SYMBOL(xa_extract);

static void free_subtree(struct xa_node *node)
{
    if (!node) return;
    if (node->shift) {
        unsigned long mask = node->present;
        while (mask) {
            free_subtree(node->slots[__builtin_ctzl(mask)]);
            mask &= mask - 1;
        }
    }
    kfree_rcu(node, rcu);
}

void xa_destroy(struct xarray *xa)
{
    unsigned long flags;
    xa_lock_irqsave(xa, flags);
    struct xa_node *root = rcu_replace_pointer(xa->xa_head, NULL, true);
    for (unsigned i = 0; i <= XA_MARK_MAX; ++i) xa->xa_flags &= ~XA_FLAGS_MARK(i);
    if (xa->xa_flags & XA_FLAGS_TRACK_FREE) xa->xa_flags |= XA_FLAGS_MARK(XA_FREE_MARK);
    xa_unlock_irqrestore(xa, flags);
    free_subtree(root);
}
EXPORT_SYMBOL(xa_destroy);
