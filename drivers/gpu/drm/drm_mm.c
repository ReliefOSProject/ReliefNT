/* SPDX-License-Identifier: Apache-2.0 */
#include <drm/drm_mm.h>
#include <linux/errno.h>
#include <linux/export.h>

/* Allocated ranges never overlap. Consequently the first range ending
 * after start is the only possible first intersection. */
struct drm_mm_node *__drm_mm_interval_first(const struct drm_mm *mm, u64 start, u64 last)
{
    struct rb_node *n = mm->interval_tree.rb_root.rb_node;
    struct drm_mm_node *hit = (struct drm_mm_node *)&mm->head_node;
    while (n) {
        struct drm_mm_node *entry = rb_entry(n, struct drm_mm_node, rb);
        if (entry->start + entry->size <= start) {
            n = n->rb_right;
        } else {
            if (entry->start <= last) hit = entry;
            n = n->rb_left;
        }
    }
    return hit;
}
EXPORT_SYMBOL(__drm_mm_interval_first);

static void insert_range(struct drm_mm_node *node)
{
    struct rb_root_cached *tree = &node->mm->interval_tree;
    struct rb_node **link = &tree->rb_root.rb_node, *parent = NULL;
    bool leftmost = true;
    while (*link) {
        parent = *link;
        if (node->start < rb_entry(parent, struct drm_mm_node, rb)->start) {
            link = &parent->rb_left;
        } else {
            link = &parent->rb_right;
            leftmost = false;
        }
    }
    rb_link_node(&node->rb, parent, link);
    rb_insert_color_cached(&node->rb, tree, leftmost);
}

/* A hole belongs to the allocation immediately below it. Index the same
 * extent by address, descending size, and recency for eviction placement. */
static void link_hole(struct drm_mm_node *prev)
{
    struct drm_mm *mm = prev->mm;
    u64 start = drm_mm_hole_node_start(prev);
    prev->hole_size = list_next_entry(prev, node_list)->start - start;
    if (!prev->hole_size) return;
    list_add(&prev->hole_stack, &mm->hole_stack);
    struct rb_node *p = NULL, **link = &mm->holes_addr.rb_node;
    while (*link) {
        p = *link;
        struct drm_mm_node *entry = rb_entry(p, struct drm_mm_node, rb_hole_addr);
        link = start < drm_mm_hole_node_start(entry) ? &p->rb_left : &p->rb_right;
    }
    rb_link_node(&prev->rb_hole_addr, p, link);
    rb_insert_color(&prev->rb_hole_addr, &mm->holes_addr);

    link = &mm->holes_size.rb_root.rb_node;
    p = NULL;
    bool first = true;
    while (*link) {
        p = *link;
        struct drm_mm_node *entry = rb_entry(p, struct drm_mm_node, rb_hole_size);
        if (prev->hole_size > entry->hole_size) {
            link = &p->rb_left;
        } else {
            link = &p->rb_right;
            first = false;
        }
    }
    rb_link_node(&prev->rb_hole_size, p, link);
    rb_insert_color_cached(&prev->rb_hole_size, &mm->holes_size, first);
}

static void unlink_hole(struct drm_mm_node *prev)
{
    if (!prev->hole_size) return;
    rb_erase(&prev->rb_hole_addr, &prev->mm->holes_addr);
    rb_erase_cached(&prev->rb_hole_size, &prev->mm->holes_size);
    list_del(&prev->hole_stack);
    prev->hole_size = 0;
}

void drm_mm_init(struct drm_mm *mm, u64 start, u64 size)
{
    *mm = (struct drm_mm){ .head_node = { .mm = mm, .start = start + size, .size = -size } };
    INIT_LIST_HEAD(&mm->hole_stack);
    INIT_LIST_HEAD(drm_mm_nodes(mm));
    link_hole(&mm->head_node);
}
EXPORT_SYMBOL(drm_mm_init);

void drm_mm_takedown(struct drm_mm *mm)
{
    if (!drm_mm_clean(mm)) return;
    unlink_hole(&mm->head_node);
    mm->hole_stack.next = mm->hole_stack.prev = NULL;
}
EXPORT_SYMBOL(drm_mm_takedown);

static struct drm_mm_node *best_fit(struct drm_mm *mm, u64 size)
{
    struct rb_node *n = mm->holes_size.rb_root.rb_node;
    struct drm_mm_node *best = NULL;
    while (n) {
        struct drm_mm_node *entry = rb_entry(n, struct drm_mm_node, rb_hole_size);
        if (entry->hole_size < size) {
            n = n->rb_left;
        } else {
            best = entry;
            n = n->rb_right;
        }
    }
    return best;
}

static struct drm_mm_node *next_free(struct drm_mm *mm, struct drm_mm_node *prior,
                                     unsigned int mode, u64 size)
{
    if (mode == DRM_MM_INSERT_EVICT) {
        struct list_head *next = prior ? prior->hole_stack.next : mm->hole_stack.next;
        return next == &mm->hole_stack ? NULL : list_entry(next, struct drm_mm_node, hole_stack);
    }
    if (mode == DRM_MM_INSERT_BEST)
        return prior ? rb_entry_safe(rb_prev(&prior->rb_hole_size), struct drm_mm_node,
                                     rb_hole_size) : best_fit(mm, size);
    struct rb_node *entry;
    if (mode == DRM_MM_INSERT_HIGH)
        entry = prior ? rb_prev(&prior->rb_hole_addr) : rb_last(&mm->holes_addr);
    else
        entry = prior ? rb_next(&prior->rb_hole_addr) : rb_first(&mm->holes_addr);
    return rb_entry_safe(entry, struct drm_mm_node, rb_hole_addr);
}

static void occupy(struct drm_mm_node *hole, struct drm_mm_node *node,
                   u64 start, u64 size, unsigned long color)
{
    unlink_hole(hole);
    *node = (struct drm_mm_node){
        .start = start, .size = size, .color = color, .mm = hole->mm,
        .flags = 1UL << DRM_MM_NODE_ALLOCATED_BIT,
    };
    list_add(&node->node_list, &hole->node_list);
    insert_range(node);
    link_hole(hole);
    link_hole(node);
}

/** @brief Place a node in [start, end), with arbitrary byte or page alignment. */
int drm_mm_insert_node_in_range(struct drm_mm *mm, struct drm_mm_node *node, u64 size,
                                u64 alignment, unsigned long color, u64 start, u64 end,
                                enum drm_mm_insert_mode mode)
{
    if (!size || end <= start || end - start < size) return -ENOSPC;
    if (drm_mm_node_allocated(node)) return -EINVAL;
    bool once = mode & DRM_MM_INSERT_ONCE;
    mode &= ~DRM_MM_INSERT_ONCE;
    struct drm_mm_node *hole = NULL;
    while ((hole = next_free(mm, hole, mode, size))) {
        u64 lo = drm_mm_hole_node_start(hole), hi = lo + hole->hole_size;
        if (hi <= start || lo >= end || hole->hole_size < size) continue;
        if (mm->color_adjust) mm->color_adjust(hole, color, &lo, &hi);
        if (lo < start) lo = start;
        if (hi > end) hi = end;
        if (hi > lo && hi - lo >= size) {
            u64 pos = mode == DRM_MM_INSERT_HIGH ? hi - size : lo;
            if (alignment > 1) {
                u64 rem = pos % alignment;
                if (rem) pos = mode == DRM_MM_INSERT_HIGH ? pos - rem : pos + (alignment - rem);
            }
            if (pos >= lo && pos <= hi - size) {
                occupy(hole, node, pos, size, color);
                return 0;
            }
        }
        if (once) break;
    }
    return -ENOSPC;
}
EXPORT_SYMBOL(drm_mm_insert_node_in_range);

int drm_mm_reserve_node(struct drm_mm *mm, struct drm_mm_node *node)
{
    if (node->size > ~0ULL - node->start) return -ENOSPC;
    return drm_mm_insert_node_in_range(mm, node, node->size, 0, node->color,
                                       node->start, node->start + node->size, DRM_MM_INSERT_LOW);
}
EXPORT_SYMBOL(drm_mm_reserve_node);

void drm_mm_remove_node(struct drm_mm_node *node)
{
    struct drm_mm_node *before = list_prev_entry(node, node_list);
    unlink_hole(before);
    unlink_hole(node);
    rb_erase_cached(&node->rb, &node->mm->interval_tree);
    list_del(&node->node_list);
    node->flags &= ~(1UL << DRM_MM_NODE_ALLOCATED_BIT);
    link_hole(before);
}
EXPORT_SYMBOL(drm_mm_remove_node);
