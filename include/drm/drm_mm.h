/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _DRM_MM_H_
#define _DRM_MM_H_
#include <linux/list.h>
#include <linux/rbtree.h>

enum drm_mm_insert_mode {
    DRM_MM_INSERT_BEST = 0, DRM_MM_INSERT_LOW, DRM_MM_INSERT_HIGH, DRM_MM_INSERT_EVICT,
    DRM_MM_INSERT_ONCE = 1U << 31,
    DRM_MM_INSERT_HIGHEST = DRM_MM_INSERT_HIGH | DRM_MM_INSERT_ONCE,
    DRM_MM_INSERT_LOWEST = DRM_MM_INSERT_LOW | DRM_MM_INSERT_ONCE,
};

#define DRM_MM_NODE_ALLOCATED_BIT 0
#define DRM_MM_NODE_SCANNED_BIT 1

/** @brief Intrusive allocation. Initialize to zero and retain until removal. */
struct drm_mm_node {
    unsigned long color;
    u64 start, size;
    struct drm_mm *mm;
    struct list_head node_list, hole_stack;
    struct rb_node rb, rb_hole_size, rb_hole_addr;
    u64 __subtree_last, hole_size, subtree_max_hole;
    unsigned long flags;
};

/** @brief Address space with caller-provided serialization and optional guard bands. */
struct drm_mm {
    void (*color_adjust)(const struct drm_mm_node *node, unsigned long color, u64 *start, u64 *end);
    struct list_head hole_stack;
    struct drm_mm_node head_node;
    struct rb_root_cached interval_tree, holes_size;
    struct rb_root holes_addr;
    unsigned long scan_active;
};

#define drm_mm_nodes(mm) (&(mm)->head_node.node_list)
#define drm_mm_for_each_node(pos, mm) list_for_each_entry(pos, drm_mm_nodes(mm), node_list)
#define drm_mm_for_each_node_safe(pos, next, mm) \
    list_for_each_entry_safe(pos, next, drm_mm_nodes(mm), node_list)
#define drm_mm_for_each_hole(pos, mm, first, end) \
    for ((pos) = list_first_entry(&(mm)->hole_stack, struct drm_mm_node, hole_stack); \
         &(pos)->hole_stack != &(mm)->hole_stack && \
             (((first) = drm_mm_hole_node_start(pos)), ((end) = drm_mm_hole_node_end(pos)), true); \
         (pos) = list_next_entry(pos, hole_stack))
#define drm_mm_for_each_node_in_range(pos, mm, first, end) \
    for ((pos) = __drm_mm_interval_first(mm, first, (end) - 1); \
         (pos) != &(mm)->head_node && (pos)->start < (end); (pos) = list_next_entry(pos, node_list))

static inline bool drm_mm_node_allocated(const struct drm_mm_node *node)
{
    return node->flags & (1UL << DRM_MM_NODE_ALLOCATED_BIT);
}
static inline bool drm_mm_initialized(const struct drm_mm *mm) { return !!mm->hole_stack.next; }
static inline bool drm_mm_clean(const struct drm_mm *mm) { return list_empty(drm_mm_nodes(mm)); }
static inline bool drm_mm_hole_follows(const struct drm_mm_node *node) { return node->hole_size; }
static inline u64 drm_mm_hole_node_start(const struct drm_mm_node *node)
{
    return node->start + node->size;
}
static inline u64 drm_mm_hole_node_end(const struct drm_mm_node *node)
{
    return drm_mm_hole_node_start(node) + node->hole_size;
}

void drm_mm_init(struct drm_mm *mm, u64 start, u64 size);
void drm_mm_takedown(struct drm_mm *mm);
int drm_mm_reserve_node(struct drm_mm *mm, struct drm_mm_node *node);
void drm_mm_remove_node(struct drm_mm_node *node);
struct drm_mm_node *__drm_mm_interval_first(const struct drm_mm *mm, u64 start, u64 last);
int drm_mm_insert_node_in_range(struct drm_mm *mm, struct drm_mm_node *node, u64 size,
                                u64 alignment, unsigned long color, u64 start, u64 end,
                                enum drm_mm_insert_mode mode);
static inline int drm_mm_insert_node_generic(struct drm_mm *mm, struct drm_mm_node *node,
                                             u64 size, u64 alignment, unsigned long color,
                                             enum drm_mm_insert_mode mode)
{
    return drm_mm_insert_node_in_range(mm, node, size, alignment, color, 0, ~0ULL, mode);
}
static inline int drm_mm_insert_node(struct drm_mm *mm, struct drm_mm_node *node, u64 size)
{
    return drm_mm_insert_node_generic(mm, node, size, 0, 0, DRM_MM_INSERT_BEST);
}
#endif
