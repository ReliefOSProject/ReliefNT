/* SPDX-License-Identifier: Apache-2.0 */
#include <drm/drm_vma_manager.h>
#include <linux/export.h>
#include <linux/slab.h>

void drm_vma_offset_manager_init(struct drm_vma_offset_manager *mgr, unsigned long start,
                                 unsigned long size)
{
    rwlock_init(&mgr->vm_lock);
    drm_mm_init(&mgr->vm_addr_space_mm, start, size);
}
EXPORT_SYMBOL(drm_vma_offset_manager_init);

void drm_vma_offset_manager_destroy(struct drm_vma_offset_manager *mgr)
{
    drm_mm_takedown(&mgr->vm_addr_space_mm);
}
EXPORT_SYMBOL(drm_vma_offset_manager_destroy);

/** @brief Resolve a contained range. Pin the owning object before unlocking. */
struct drm_vma_offset_node *drm_vma_offset_lookup_locked(struct drm_vma_offset_manager *mgr,
                                                         unsigned long start, unsigned long pages)
{
    struct drm_mm *mm = &mgr->vm_addr_space_mm;
    struct drm_mm_node *range = __drm_mm_interval_first(mm, start, start);
    if (range == &mm->head_node || pages > range->size - (start - range->start))
        return NULL;
    return container_of(range, struct drm_vma_offset_node, vm_node);
}
EXPORT_SYMBOL(drm_vma_offset_lookup_locked);

int drm_vma_offset_add(struct drm_vma_offset_manager *mgr, struct drm_vma_offset_node *node,
                       unsigned long pages)
{
    write_lock(&mgr->vm_lock);
    int ret = drm_mm_node_allocated(&node->vm_node) ? 0 :
              drm_mm_insert_node(&mgr->vm_addr_space_mm, &node->vm_node, pages);
    write_unlock(&mgr->vm_lock);
    return ret;
}
EXPORT_SYMBOL(drm_vma_offset_add);

void drm_vma_offset_remove(struct drm_vma_offset_manager *mgr, struct drm_vma_offset_node *node)
{
    write_lock(&mgr->vm_lock);
    if (drm_mm_node_allocated(&node->vm_node)) {
        drm_mm_remove_node(&node->vm_node);
        node->vm_node = (struct drm_mm_node){0};
    }
    write_unlock(&mgr->vm_lock);
}
EXPORT_SYMBOL(drm_vma_offset_remove);

static struct rb_node **find_file(struct drm_vma_offset_node *node, struct drm_file *tag,
                                  struct rb_node **parent)
{
    struct rb_node **link = &node->vm_files.rb_node;
    *parent = NULL;
    while (*link) {
        struct drm_file *other = rb_entry(*link, struct drm_vma_offset_file, vm_rb)->vm_tag;
        if (other == tag) break;
        *parent = *link;
        link = (uintptr_t)other < (uintptr_t)tag ? &(*link)->rb_right : &(*link)->rb_left;
    }
    return link;
}

static int grant(struct drm_vma_offset_node *node, struct drm_file *tag, bool once)
{
    struct drm_vma_offset_file *entry = kmalloc(sizeof(*entry), GFP_KERNEL);
    struct rb_node *parent;
    int ret = 0;
    write_lock(&node->vm_lock);
    struct rb_node **slot = find_file(node, tag, &parent);
    if (*slot) {
        if (!once) ++rb_entry(*slot, struct drm_vma_offset_file, vm_rb)->vm_count;
    } else if (entry) {
        entry->vm_tag = tag;
        entry->vm_count = 1;
        rb_link_node(&entry->vm_rb, parent, slot);
        rb_insert_color(&entry->vm_rb, &node->vm_files);
        entry = NULL;
    } else {
        ret = -ENOMEM;
    }
    write_unlock(&node->vm_lock);
    kfree(entry);
    return ret;
}

/** @brief Account one grant per handle, independent of any existing VMAs. */
int drm_vma_node_allow(struct drm_vma_offset_node *node, struct drm_file *tag)
{
    return grant(node, tag, false);
}
EXPORT_SYMBOL(drm_vma_node_allow);

int drm_vma_node_allow_once(struct drm_vma_offset_node *node, struct drm_file *tag)
{
    return grant(node, tag, true);
}
EXPORT_SYMBOL(drm_vma_node_allow_once);

void drm_vma_node_revoke(struct drm_vma_offset_node *node, struct drm_file *tag)
{
    struct rb_node *parent;
    write_lock(&node->vm_lock);
    struct rb_node *slot = *find_file(node, tag, &parent);
    struct drm_vma_offset_file *entry = rb_entry_safe(slot, struct drm_vma_offset_file, vm_rb);
    if (entry && !--entry->vm_count) rb_erase(slot, &node->vm_files);
    else entry = NULL;
    write_unlock(&node->vm_lock);
    kfree(entry);
}
EXPORT_SYMBOL(drm_vma_node_revoke);

bool drm_vma_node_is_allowed(struct drm_vma_offset_node *node, struct drm_file *tag)
{
    struct rb_node *parent;
    read_lock(&node->vm_lock);
    bool allowed = !!*find_file(node, tag, &parent);
    read_unlock(&node->vm_lock);
    return allowed;
}
EXPORT_SYMBOL(drm_vma_node_is_allowed);
