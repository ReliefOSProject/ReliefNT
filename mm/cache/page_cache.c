/* File-page cache. Only proven reloadable, unmodified pages may be discarded. */
#include <reliefnt/export.h>
#include <reliefnt/proc_stats.h>
#include <reliefnt/lock.h>
#include <reliefnt/console.h>
#include <reliefnt/heap.h>
#include <reliefnt/mm.h>
#include <reliefnt/memcg.h>
#include <reliefnt/page_cache.h>
#include <linux/errno.h>

extern int storage_sync_file(const struct storage_node *, uint64_t, uint64_t) __attribute__((weak));
extern bool syscall_mm_unmap_file_page(const struct storage_node *, uint64_t, uint64_t,
    bool (*exclude)(const struct address_space *, uint64_t)) __attribute__((weak));

#define PAGE_CACHE_MAX 4096u
#define PAGE_CACHE_OVERFLOW_ENTRIES 64u
#define PAGE_CACHE_PAGE_SIZE 4096ULL
enum cache_writeback_state {
    CACHE_WB_NONE,
    CACHE_WB_SYNC,
    CACHE_WB_WRITTEN,
    CACHE_WB_ASYNC,
    CACHE_WB_REDIRTY,
};

#define PAGE_CACHE_BUFFERED_MAX_PAGES (256u * 1024u * 1024u / PAGE_CACHE_PAGE_SIZE)

struct page_cache_overflow;
struct page_cache_entry;
struct cache_tree_link { struct page_cache_entry *left, *right; int height; };
struct page_cache_entry {
    uint8_t used;
    uint8_t clean;
    uint8_t retired;
    uint8_t size_authoritative;
    uint8_t dirty;
    uint8_t writeback;
    bool stale;
    bool key_size_uniform;
    uint32_t idle_limit;
    uint32_t refs;
    uint32_t valid_bytes;
    uint64_t phys;
    uint64_t offset;
    struct storage_node node;
    struct page_cache_overflow *owner;
    struct page_cache_entry *free_next;
    struct page_cache_entry *dirty_next, *dirty_prev;
    struct page_cache_entry *idle_next, *idle_prev;
    struct cache_tree_link key_tree, phys_tree;
};

/* Overflow holds pinned and dirty pages and extends idle buffered-read
 * capacity. Frame-only reclaim keeps empty chunks available for reuse. */
struct page_cache_overflow {
    struct page_cache_overflow *next, *prev, *available_next, *available_prev;
    struct page_cache_entry *free_head;
    uint32_t used;
    struct page_cache_entry entries[PAGE_CACHE_OVERFLOW_ENTRIES];
};

static struct page_cache_entry entries[PAGE_CACHE_MAX];
static struct page_cache_overflow *overflow;
static struct page_cache_overflow *available_overflow;
static struct page_cache_entry *fixed_free, *key_root, *phys_root;
static struct page_cache_entry *dirty_head, *dirty_tail;
static struct page_cache_entry *idle_head, *idle_tail;
static struct page_cache_report cache_report;
#ifdef RELIEFNT_CACHE_PROBE
/** @brief Test-only observer for cache work; absent from production builds.
 * @param kind Index, availability or candidate category chosen by the caller.
 * No cache ownership transfers; fixture instrumentation must not reenter cache.
 */
extern void page_cache_test_probe(unsigned kind);
#define CACHE_PROBE(kind) page_cache_test_probe(kind)
#else
#define CACHE_PROBE(kind) ((void)0)
#endif
static struct kernel_spinlock cache_lock;
static uint32_t cache_hits;
/* The cursor is protected by cache_lock. Every chunk unlink advances it before
 * the chunk is freed, so no unowned overflow pointer survives retirement. */
static struct page_cache_overflow *pressure_chunk;
static uint32_t pressure_fixed_index, pressure_chunk_index;
static bool pressure_in_overflow, pressure_cycle_pending;
static uint64_t pressure_epoch;

/** @brief Advance a pressure cursor before an overflow owner is unlinked.
 * @param chunk Chunk being removed under cache_lock. No allocation or callback.
 */
static void pressure_forget_chunk(struct page_cache_overflow *chunk)
{
    if (!pressure_in_overflow || pressure_chunk != chunk) return;
    pressure_chunk = chunk->next;
    pressure_chunk_index = 0;
    if (!pressure_chunk) {
        pressure_in_overflow = false;
        pressure_fixed_index = 0;
        pressure_cycle_pending = true;
    }
}

/** @brief Recognize a supported clustered-file identity flag combination.
 * @param flags File flags. @return FAT/exFAT kind, or zero for unknown flags.
 */
static uint32_t clustered_kind(uint32_t flags)
{
    if (flags == STORAGE_NODE_FLAG_FAT32) return STORAGE_NODE_FLAG_FAT32;
    if (flags == STORAGE_NODE_FLAG_EXFAT ||
        flags == (STORAGE_NODE_FLAG_EXFAT | STORAGE_NODE_FLAG_EXFAT_NOFAT)) return STORAGE_NODE_FLAG_EXFAT;
    return 0;
}

/** @brief Compare stable inode incarnations, ignoring mutable clustered fields.
 * @param a First key. @param b Second key. @return Nonzero for one incarnation.
 */
int page_cache_same_inode(const struct storage_node *a, const struct storage_node *b)
{
    if (!a || !b || a->type != b->type || a->volume_id != b->volume_id ||
        a->mount_generation != b->mount_generation) return 0;
    uint32_t clustered = clustered_kind(a->flags);
    if (clustered && clustered == clustered_kind(b->flags) && a->inode_generation && b->inode_generation)
        return a->inode_generation == b->inode_generation;
    return a->flags == b->flags && a->first_cluster == b->first_cluster &&
           a->inode_generation == b->inode_generation && a->entry_id == b->entry_id;
}

/** @brief Remove an entry from the writeback list while holding cache_lock. */
static void clear_dirty(struct page_cache_entry *entry)
{
    if (!entry->dirty) return;
    if (entry->dirty_prev) entry->dirty_prev->dirty_next = entry->dirty_next;
    else dirty_head = entry->dirty_next;
    if (entry->dirty_next) entry->dirty_next->dirty_prev = entry->dirty_prev;
    else dirty_tail = entry->dirty_prev;
    entry->dirty_next = entry->dirty_prev = NULL;
    entry->dirty = 0;
    --cache_report.dirty;
}

/** @brief Move a failed page behind its peers for bounded background retry. */
static void defer_dirty(struct page_cache_entry *entry)
{
    if (entry == dirty_tail) return;
    if (entry->dirty_prev) entry->dirty_prev->dirty_next = entry->dirty_next;
    else dirty_head = entry->dirty_next;
    entry->dirty_next->dirty_prev = entry->dirty_prev;
    entry->dirty_prev = dirty_tail;
    entry->dirty_next = NULL;
    dirty_tail->dirty_next = entry;
    dirty_tail = entry;
}

/* Both indexes are intrusive AVL trees, so a lookup/insert/removal holds the
 * IRQ-safe lock for logarithmic rather than capacity-proportional work. The
 * identity ordering deliberately normalizes exactly the clustered identities
 * which page_cache_same_inode treats as equal; mutable file sizes are not keys. */
/** @brief Compare unsigned scalar keys without subtraction overflow.
 * @param a First key value. @param b Second key value.
 * @return Negative, zero or positive according to key order. No state changes.
 */
static int compare_u64(uint64_t a, uint64_t b) { return a < b ? -1 : a > b; }
/** @brief Order stable inode identities and aligned file-page offsets.
 * @param a Nonnull borrowed first inode key. @param ao Its aligned byte offset.
 * @param b Nonnull borrowed second inode key. @param bo Its aligned byte offset.
 * @return Negative, zero or positive; equality matches page_cache_same_inode plus
 * offset. Callers stabilize keys; cache_lock protects resident entry keys.
 * Mutable file size is ignored and no ownership or data changes occur.
 */
static int compare_key(const struct storage_node *a, uint64_t ao,
                       const struct storage_node *b, uint64_t bo)
{
    int c;
    if ((c=compare_u64(a->volume_id,b->volume_id)) ||
        (c=compare_u64(a->type,b->type)) ||
        (c=compare_u64(a->mount_generation,b->mount_generation))) return c;
    uint32_t ak=clustered_kind(a->flags), bk=clustered_kind(b->flags);
    bool ac=ak && a->inode_generation, bc=bk && b->inode_generation;
    if ((c=compare_u64(ac,bc))) return c;
    if (ac) {
        if ((c=compare_u64(ak,bk)) || (c=compare_u64(a->inode_generation,b->inode_generation))) return c;
    } else if ((c=compare_u64(a->flags,b->flags)) ||
               (c=compare_u64(a->first_cluster,b->first_cluster)) ||
               (c=compare_u64(a->inode_generation,b->inode_generation)) ||
               (c=compare_u64(a->entry_id,b->entry_id))) return c;
    return compare_u64(ao,bo);
}

/** @brief Select an entry's intrusive index links under cache_lock.
 * @param entry Nonnull cache-owned entry. @param physical Select physical
 * index if true, identity index otherwise. @return Borrowed links valid only
 * while the entry and cache_lock remain held; no ownership transfer.
 */
static struct cache_tree_link *tree_link(struct page_cache_entry *entry, bool physical)
{ CACHE_PROBE(physical ? 2 : 1); return physical ? &entry->phys_tree : &entry->key_tree; }
/** @brief Read one subtree's cached AVL height under cache_lock.
 * @param entry Borrowed subtree root, nullable. @param physical Index selector.
 * @return Zero for NULL or the root's stored height; no ownership change.
 */
static int tree_height(struct page_cache_entry *entry, bool physical)
{ return entry ? tree_link(entry,physical)->height : 0; }
/** @brief Record whether a key subtree shares one authoritative EOF.
 * @param entry Nonnull subtree root under cache_lock.
 * Only whole pages qualify. A later write can extend the valid byte count
 * of a partial page, which still needs to be checked on the next refresh.
 */
static void update_key_size_uniform(struct page_cache_entry *entry)
{
    const struct page_cache_entry *left = entry->key_tree.left;
    const struct page_cache_entry *right = entry->key_tree.right;
    entry->key_size_uniform = entry->size_authoritative &&
        entry->node.size >= entry->offset &&
        entry->node.size - entry->offset >= PAGE_CACHE_PAGE_SIZE &&
        (!left || (left->key_size_uniform && left->node.size == entry->node.size)) &&
        (!right || (right->key_size_uniform && right->node.size == entry->node.size));
}

/** @brief Recompute AVL metadata from the node's children under cache_lock.
 * @param entry Nonnull borrowed node. @param physical Index selector.
 * Updates height and, for the key index, the shared EOF summary.
 */
static void tree_height_update(struct page_cache_entry *entry, bool physical)
{
    struct cache_tree_link *link=tree_link(entry,physical);
    int left=tree_height(link->left,physical), right=tree_height(link->right,physical);
    link->height=1+(left>right ? left : right);
    if (!physical) update_key_size_uniform(entry);
}
/** @brief Rotate an AVL subtree left while cache_lock protects its links.
 * @param root Nonnull borrowed root with a right child. @param physical Index selector.
 * @return New subtree root; links and heights change without frame/ref transfer.
 */
static struct page_cache_entry *tree_rotate_left(struct page_cache_entry *root, bool physical)
{
    struct cache_tree_link *link=tree_link(root,physical);
    struct page_cache_entry *next=link->right;
    struct cache_tree_link *other=tree_link(next,physical);
    link->right=other->left; other->left=root;
    tree_height_update(root,physical); tree_height_update(next,physical); return next;
}
/** @brief Rotate an AVL subtree right while cache_lock protects its links.
 * @param root Nonnull borrowed root with a left child. @param physical Index selector.
 * @return New subtree root; links and heights change without frame/ref transfer.
 */
static struct page_cache_entry *tree_rotate_right(struct page_cache_entry *root, bool physical)
{
    struct cache_tree_link *link=tree_link(root,physical);
    struct page_cache_entry *next=link->left;
    struct cache_tree_link *other=tree_link(next,physical);
    link->left=other->right; other->right=root;
    tree_height_update(root,physical); tree_height_update(next,physical); return next;
}
/** @brief Restore an AVL subtree's balance after a link change under cache_lock.
 * @param root Borrowed root, nullable. @param physical Index selector.
 * @return Balanced root or NULL; updates only index links/heights without
 * allocation, frame release or reference transfer.
 */
static struct page_cache_entry *tree_balance(struct page_cache_entry *root, bool physical)
{
    if (!root) return NULL;
    struct cache_tree_link *link=tree_link(root,physical);
    tree_height_update(root,physical);
    int balance=tree_height(link->left,physical)-tree_height(link->right,physical);
    if (balance>1) {
        struct cache_tree_link *child=tree_link(link->left,physical);
        if (tree_height(child->right,physical)>tree_height(child->left,physical))
            link->left=tree_rotate_left(link->left,physical);
        return tree_rotate_right(root,physical);
    }
    if (balance < -1) {
        struct cache_tree_link *child=tree_link(link->right,physical);
        if (tree_height(child->left,physical)>tree_height(child->right,physical))
            link->right=tree_rotate_right(link->right,physical);
        return tree_rotate_left(root,physical);
    }
    return root;
}
/** @brief Compare two cache entries in one selected index under cache_lock.
 * @param a Nonnull borrowed first entry. @param b Nonnull borrowed second entry.
 * @param physical Select frame ordering if true, file-page key otherwise.
 * @return Negative, zero or positive; neither entry is mutated or retained.
 */
static int tree_compare(const struct page_cache_entry *a, const struct page_cache_entry *b,
                        bool physical)
{
    return physical ? compare_u64(a->phys,b->phys) : compare_key(&a->node,a->offset,&b->node,b->offset);
}
/** @brief Insert one unlinked entry into an AVL index under cache_lock.
 * @param root Borrowed current subtree root, nullable.
 * @param entry Nonnull cache-owned entry with a unique key and unlinked
 * selected-index links. @param physical Index selector.
 * @return New subtree root. Updates links/heights only; no allocation,
 * physical frame ownership, cache reference or other index is changed.
 */
static struct page_cache_entry *tree_insert(struct page_cache_entry *root,
                                             struct page_cache_entry *entry, bool physical)
{
    if (!root) { tree_link(entry,physical)->height=1; return entry; }
    struct cache_tree_link *link=tree_link(root,physical);
    if (tree_compare(entry,root,physical)<0) link->left=tree_insert(link->left,entry,physical);
    else link->right=tree_insert(link->right,entry,physical);
    return tree_balance(root,physical);
}
/** @brief Remove the smallest indexed node from a nonempty subtree.
 * @param root Nonnull borrowed subtree root under cache_lock.
 * @param minimum Required output receiving the detached borrowed node.
 * @param physical Index selector. @return New subtree root, possibly NULL;
 * selected links/heights change but cache, frame and reference ownership do not.
 */
static struct page_cache_entry *tree_take_min(struct page_cache_entry *root,
                                               struct page_cache_entry **minimum, bool physical)
{
    struct cache_tree_link *link=tree_link(root,physical);
    if (!link->left) { *minimum=root; return link->right; }
    link->left=tree_take_min(link->left,minimum,physical); return tree_balance(root,physical);
}
/** @brief Remove the entry with a unique matching key from an AVL subtree.
 * @param root Borrowed root under cache_lock, nullable.
 * @param entry Nonnull borrowed entry identifying the key to remove.
 * @param physical Index selector. @return Rebalanced root, possibly NULL;
 * selected links/heights change without allocation or frame/ref transfer.
 */
static struct page_cache_entry *tree_remove(struct page_cache_entry *root,
                                             struct page_cache_entry *entry, bool physical)
{
    if (!root) return NULL;
    struct cache_tree_link *link=tree_link(root,physical);
    int c=tree_compare(entry,root,physical);
    if (c<0) link->left=tree_remove(link->left,entry,physical);
    else if (c>0) link->right=tree_remove(link->right,entry,physical);
    else {
        struct page_cache_entry *left=link->left, *right=link->right;
        if (!right) return left;
        struct page_cache_entry *replacement;
        right=tree_take_min(right,&replacement,physical);
        struct cache_tree_link *r=tree_link(replacement,physical);
        r->left=left; r->right=right; return tree_balance(replacement,physical);
    }
    return tree_balance(root,physical);
}

/** @brief Find a resident identity while cache_lock is held.
 * @param node Nonnull borrowed file key. @param offset Aligned page offset.
 * @return Borrowed entry or NULL; its address is valid only while cache_lock
 * remains held. No entry reference or physical frame ownership is acquired.
 * Every size snapshot of an inode shares one resident page and write identity.
 */
static struct page_cache_entry *find_entry(const struct storage_node *node,
                                           uint64_t offset)
{
    struct page_cache_entry *entry=key_root;
    while (entry) {
        CACHE_PROBE(1);
        int c=compare_key(node,offset,&entry->node,entry->offset);
        if (!c) return entry;
        entry=c<0 ? entry->key_tree.left : entry->key_tree.right;
    }
    return NULL;
}

/* Lower bound in the live identity index. Caller holds cache_lock. */
static struct page_cache_entry *find_key_at_or_after(const struct storage_node *node,
                                                     uint64_t offset)
{
    struct page_cache_entry *entry = key_root, *first = NULL;
    while (entry) {
        CACHE_PROBE(1);
        if (compare_key(&entry->node, entry->offset, node, offset) >= 0) {
            first = entry;
            entry = entry->key_tree.left;
        } else entry = entry->key_tree.right;
    }
    return first;
}

/** @brief Find the first cached page of an inode at or beyond offset. */
static struct page_cache_entry *find_at_or_after(const struct storage_node *node,
                                                  uint64_t offset)
{
    struct page_cache_entry *entry = find_key_at_or_after(node, offset);
    return entry && page_cache_same_inode(&entry->node, node) ? entry : NULL;
}

/** @brief Bound an inode size to the valid prefix of one file page.
 * @param size Logical file size. @param offset Aligned file page offset.
 * @return Number of bytes within EOF, at most one page.
 */
static uint32_t page_valid_bytes(uint64_t size,uint64_t offset)
{
    if (size <= offset) return 0;
    return size-offset < PAGE_CACHE_PAGE_SIZE ? (uint32_t)(size-offset) : PAGE_CACHE_PAGE_SIZE;
}

/** @brief Determine how much of a resident page this snapshot may request.
 * @param entry Resident entry under cache_lock. @param node Request snapshot.
 * @return Valid byte prefix, bounded by a known authoritative resize.
 */
static uint32_t requested_bytes(const struct page_cache_entry *entry,const struct storage_node *node)
{
    uint64_t size=node->size;
    if (entry->size_authoritative && size>entry->node.size) size=entry->node.size;
    return page_valid_bytes(size,entry->offset);
}

/** @brief Test whether an inode has any lookup-visible cached page.
 * @param node Borrowed stable inode key. @return Nonzero while resident.
 * IRQ-safe, without retaining a frame; storage execution serializes metadata
 * eviction against file-page publication and terminal inode retirement. The
 * identity index excludes retired entries and bounds the search logarithmically.
 */
int page_cache_has_inode(const struct storage_node *node)
{
    if (!node) return 0;
    uint64_t flags; int found = 0;
    kernel_spin_lock_irqsave(&cache_lock, &flags);
    /* The lower bound of (inode, 0) is either this inode's first cached page
     * or a different inode. There need not be a page at offset zero: sparse
     * mappings, overflow slots and pinned/dirty pages all use the same index. */
    found = find_at_or_after(node, 0) != NULL;
    kernel_spin_unlock_irqrestore(&cache_lock, flags);
    return found;
}

/** @brief Find a resident physical frame while cache_lock is held.
 * @param phys Aligned frame. @return Borrowed entry or NULL, valid only while
 * cache_lock remains held. No frame or entry reference is acquired.
 */
static struct page_cache_entry *find_phys(uint64_t phys)
{
    struct page_cache_entry *entry=phys_root;
    while (entry) {
        CACHE_PROBE(2);
        int c=compare_u64(phys,entry->phys);
        if (!c) return entry;
        entry=c<0 ? entry->phys_tree.left : entry->phys_tree.right;
    }
    return NULL;
}

/** @brief Decide whether a successful full-page load has an authoritative disk source.
 * @param node File key. @return True for a known disk filesystem, excluding pseudo files.
 * Callers must supply a loader that exactly reconstructs the file page. Unknown,
 * flagless, tmpfs, memfd and mixed device identities remain non-discardable.
 */
static bool reloadable_node(const struct storage_node *node)
{
    uint32_t flags = node->flags;
    return node->type == RELIEFOS_FS_TYPE_FILE &&
           (flags == STORAGE_NODE_FLAG_FUSE ||
            flags == STORAGE_NODE_FLAG_FAT32 || flags == STORAGE_NODE_FLAG_EXT2 ||
            flags == STORAGE_NODE_FLAG_EXFAT ||
            flags == (STORAGE_NODE_FLAG_EXFAT | STORAGE_NODE_FLAG_EXFAT_NOFAT));
}

/** @brief Test the complete eviction predicate under cache_lock.
 * @param entry Cache slot. @return True only for an idle, proven clean frame.
 */
static bool reclaimable(const struct page_cache_entry *entry)
{
    return entry->used && !entry->retired && entry->clean && entry->refs == 0;
}

/* Only unreferenced, reclaimable pages participate in the eviction order. */
static void idle_add(struct page_cache_entry *entry)
{
    entry->idle_prev = idle_tail;
    entry->idle_next = NULL;
    if (idle_tail) idle_tail->idle_next = entry;
    else idle_head = entry;
    idle_tail = entry;
    ++cache_report.reclaimable;
}

static void idle_remove(struct page_cache_entry *entry)
{
    if (entry->idle_prev) entry->idle_prev->idle_next = entry->idle_next;
    else idle_head = entry->idle_next;
    if (entry->idle_next) entry->idle_next->idle_prev = entry->idle_prev;
    else idle_tail = entry->idle_prev;
    entry->idle_next = entry->idle_prev = NULL;
    --cache_report.reclaimable;
}

/* Free fixed slots and overflow owners with free slots are linked directly.
 * All list changes and indexed entry/counter changes require cache_lock. */
/** @brief Link a previously unlisted overflow chunk with available slots.
 * @param chunk Nonnull cache-owned chunk with a nonempty free list.
 * Caller holds cache_lock; list links change without allocation or ownership transfer.
 */
static void available_add(struct page_cache_overflow *chunk)
{
    chunk->available_prev=NULL; chunk->available_next=available_overflow;
    if (available_overflow) available_overflow->available_prev=chunk;
    available_overflow=chunk;
}
/** @brief Unlink a chunk from the available-overflow list under cache_lock.
 * @param chunk Nonnull cache-owned, currently listed chunk. Clears its list
 * links but does not free the chunk, detach entries or transfer ownership.
 */
static void available_remove(struct page_cache_overflow *chunk)
{
    if (chunk->available_prev) chunk->available_prev->available_next=chunk->available_next;
    else available_overflow=chunk->available_next;
    if (chunk->available_next) chunk->available_next->available_prev=chunk->available_prev;
    chunk->available_next=chunk->available_prev=NULL;
}
/** @brief Publish a newly allocated empty overflow chunk under cache_lock.
 * @param chunk Nonnull zero-initialized, exclusively owned spare metadata.
 * Initializes its entry free list and transfers it to cache ownership; no
 * frames or references are acquired and no allocation occurs under the lock.
 */
static void overflow_link(struct page_cache_overflow *chunk)
{
    chunk->prev=NULL; chunk->next=overflow;
    if (overflow) overflow->prev=chunk;
    overflow=chunk; chunk->free_head=NULL;
    for (uint32_t i=0;i<PAGE_CACHE_OVERFLOW_ENTRIES;++i) {
        struct page_cache_entry *entry=&chunk->entries[i];
        *entry=(struct page_cache_entry){.owner=chunk,.free_next=chunk->free_head};
        chunk->free_head=entry;
    }
    available_add(chunk);
}
/** @brief Remove an empty overflow owner from both cache lists.
 * @param chunk Nonnull cache-owned chunk with zero used entries and a free list.
 * Caller holds cache_lock. Advances any scanner cursor before unlinking; the
 * caller owns the detached metadata and frees it only after releasing the lock.
 */
static void overflow_unlink(struct page_cache_overflow *chunk)
{
    pressure_forget_chunk(chunk);
    available_remove(chunk);
    if (chunk->prev) chunk->prev->next=chunk->next; else overflow=chunk->next;
    if (chunk->next) chunk->next->prev=chunk->prev;
}
/** @brief Reserve an existing free slot while cache_lock remains held.
 * @param owner Required output receiving the overflow owner or NULL for fixed
 * capacity; also set to NULL on miss. @return Borrowed reserved entry or NULL.
 * Updates free lists and overflow occupancy; caller publishes the entry before
 * unlocking. No frame, heap allocation or external reference is acquired.
 */
static struct page_cache_entry *take_free(struct page_cache_overflow **owner)
{
    CACHE_PROBE(3);
    if (fixed_free) {
        struct page_cache_entry *entry=fixed_free;
        fixed_free=entry->free_next; *owner=NULL; return entry;
    }
    CACHE_PROBE(3);
    struct page_cache_overflow *chunk=available_overflow;
    if (!chunk) { *owner=NULL; return NULL; }
    CACHE_PROBE(3);
    struct page_cache_entry *entry=chunk->free_head;
    chunk->free_head=entry->free_next;
    CACHE_PROBE(3);
    if (!chunk->free_head) available_remove(chunk);
    ++chunk->used; *owner=chunk; return entry;
}
/** @brief Remove an indexed entry and return its frame without releasing it.
 * @param entry Live entry under cache_lock. @param idle_clean The caller's
 * already checked reclaimable state; retired entries always pass false.
 * @return Former cache frame; caller releases it after dropping cache_lock.
 * Removes both live indexes as applicable, updates counters and returns the
 * slot to its fixed/overflow free list; does not free a frame or chunk itself.
 */
static uint64_t detach_entry(struct page_cache_entry *entry, bool idle_clean)
{
    uint64_t phys=entry->phys;
    struct page_cache_overflow *owner=entry->owner;
    --cache_report.resident;
    if (idle_clean) idle_remove(entry);
    clear_dirty(entry);
    if (!entry->retired) key_root=tree_remove(key_root,entry,false);
    phys_root=tree_remove(phys_root,entry,true);
    if (owner) {
        if (!owner->free_head) available_add(owner);
        *entry=(struct page_cache_entry){.owner=owner,.free_next=owner->free_head};
        owner->free_head=entry; --owner->used;
    } else {
        *entry=(struct page_cache_entry){.free_next=fixed_free}; fixed_free=entry;
    }
    return phys;
}

/* Terminal releases can also return an empty metadata chunk to the heap. */
static uint64_t detach_and_trim(struct page_cache_entry *entry,
                                struct page_cache_overflow **empty)
{
    struct page_cache_overflow *owner = entry->owner;
    uint64_t physical = detach_entry(entry, reclaimable(entry));
    if (owner && !owner->used) {
        overflow_unlink(owner);
        *empty = owner;
    }
    return physical;
}

/** @brief Hide one cache identity without invalidating existing frame pins.
 * @param entry Nonnull cache-owned live or already-retired entry under cache_lock.
 * Removes its identity index once and adjusts reclaimability; physical index,
 * dirty state and frame ownership persist until the last reference is released.
 */
static void retire_entry(struct page_cache_entry *entry)
{
    if (entry->retired) return;
    if (reclaimable(entry)) idle_remove(entry);
    key_root=tree_remove(key_root,entry,false); entry->retired=1;
}

/** @brief Retain an entry without ever wrapping a live count to zero.
 * @param entry Nonnull live entry under cache_lock. A reclaimable entry leaves
 * that counter before its reference is acquired; saturation pins it forever.
 */
static void retain_entry(struct page_cache_entry *entry)
{
    if (reclaimable(entry)) idle_remove(entry);
    if (entry->refs != UINT32_MAX) ++entry->refs;
}

/** @brief Find space under cache_lock without evicting for a fault or its neighbors.
 * @param fault Forbid eviction. @param read_limit Optional admission limit in pages.
 * @return A free or replaceable slot, or NULL when none is available.
 */
static struct page_cache_entry *find_slot(bool fault, uint32_t read_limit)
{
    if (read_limit && cache_report.reclaimable >= read_limit) return fault ? NULL : idle_head;
    CACHE_PROBE(3);
    if (fixed_free) return fixed_free;
    CACHE_PROBE(3);
    if (available_overflow) return available_overflow->free_head;
    return fault || read_limit ? NULL : idle_head;
}

/** @brief Initialize the early boot cache before any users or outstanding frames.
 * @return None; initializes the IRQ-safe lock and all fixed slots.
 */
void page_cache_init(void)
{
    kernel_spin_init(&cache_lock);
    overflow = available_overflow = NULL; fixed_free=key_root=phys_root=NULL;
    dirty_head = dirty_tail = NULL;
    idle_head = idle_tail = NULL;
    cache_report=(struct page_cache_report){0}; cache_hits = 0;
    pressure_chunk = NULL; pressure_fixed_index = pressure_chunk_index = 0;
    pressure_in_overflow = pressure_cycle_pending = false;
    pressure_epoch = 0;
    for (uint32_t i = PAGE_CACHE_MAX; i-- > 0;) {
        entries[i] = (struct page_cache_entry){.free_next=fixed_free}; fixed_free=&entries[i];
    }
    console_info("[memory] file page cache idle_slots=%u page_bytes=%llu idle_capacity_kib=%llu pinned=dynamic\n",
                 PAGE_CACHE_MAX, (unsigned long long)PAGE_CACHE_PAGE_SIZE,
                 (unsigned long long)(PAGE_CACHE_MAX * PAGE_CACHE_PAGE_SIZE / 1024u));
}

/** @brief Find and retain a file page.
 * @param node Borrowed key. @param offset Aligned file offset. @param phys Required result.
 * @return Zero on hit, negative on invalid input or miss; no provider operation.
 */
int page_cache_lookup(const struct storage_node *node, uint64_t offset, uint64_t *phys)
{
    uint64_t flags;
    if (!node || !phys || (offset & (PAGE_CACHE_PAGE_SIZE - 1ULL))) return -1;
    kernel_spin_lock_irqsave(&cache_lock, &flags);
    struct page_cache_entry *entry = find_entry(node, offset);
    if (entry && ((entry->stale && !entry->dirty) ||
                  requested_bytes(entry,node)>entry->valid_bytes)) entry=NULL;
    if (entry) { retain_entry(entry); ++cache_hits; *phys = entry->phys; }
    kernel_spin_unlock_irqrestore(&cache_lock, flags);
    return entry ? 0 : -1;
}

/** @brief Refresh a stale clean page or extend a pinned hit's valid suffix.
 * @param node Requested snapshot. @param existing Retained resident frame.
 * @param loaded Independently owned fully loaded frame.
 * @return Zero or negative if terminal retirement won the publication race.
 * Caller serializes actual file mutation with faults. Copy is cache-locked so
 * concurrent refreshes never overwrite bytes already made valid and writable.
 */
static int merge_loaded_tail(const struct storage_node *node,uint64_t existing,uint64_t loaded)
{
    uint8_t *destination=mm_phys_to_virt(existing), *source=mm_phys_to_virt(loaded);
    if (!destination || !source) return -1;
    uint64_t flags; kernel_spin_lock_irqsave(&cache_lock,&flags);
    struct page_cache_entry *entry=find_phys(existing);
    if (!entry || entry->retired || !page_cache_same_inode(&entry->node,node)) {
        kernel_spin_unlock_irqrestore(&cache_lock,flags); return -1;
    }
    uint32_t end=requested_bytes(entry,node);
    bool refresh = entry->stale && !entry->dirty;
    uint32_t begin = refresh ? 0 : entry->valid_bytes;
    if (end > begin) {
        __builtin_memcpy(destination + begin, source + begin, end - begin);
        entry->valid_bytes=end;
    }
    if (refresh) {
        entry->valid_bytes = end;
        entry->stale = false;
    }
    if (!entry->size_authoritative && node->size>entry->node.size) entry->node.size=node->size;
    kernel_spin_unlock_irqrestore(&cache_lock,flags); return 0;
}

/** @brief Refresh a pinned hit without losing old data on allocation or I/O failure.
 * @param node Requested key. @param loader Complete-page provider, nullable.
 * @param context Borrowed loader state. @param existing Retained resident frame.
 * @param fault True when the caller must defer reclaim to the outer fault boundary.
 * @param phys Required result on success. @return Zero, -ENOMEM for a frame
 * or loader allocation failure, or another negative failure.
 */
static int refresh_hit(const struct storage_node *node,page_cache_loader loader,void *context,
                       uint64_t existing,uint64_t *phys,bool fault)
{
    if (!loader) { page_cache_release(existing); return -1; }
    uint64_t loaded=mm_alloc_accounted_page(NULL, MEMCG_FILE);
    if (!loaded && !fault && page_cache_reclaim(1)) loaded=mm_alloc_accounted_page(NULL, MEMCG_FILE);
    if (!loaded) { page_cache_release(existing); return -ENOMEM; }
    int ret=loader(loaded,context);
    if (ret>=0) ret=merge_loaded_tail(node,existing,loaded);
    mm_free_page(loaded);
    if (ret<0) {
        page_cache_release(existing);
        return ret == -ENOMEM || ret == -EAGAIN ? ret : -1;
    }
    *phys=existing; return 0;
}

struct buffered_page {
    const uint8_t *bytes;
    uint32_t length;
};

/* Fill an already resident suffix without replacing valid mmap data. */
static void extend_buffered_page(struct page_cache_entry *entry,
                                 const struct storage_node *node,
                                 const struct buffered_page *input, uint32_t first)
{
    uint32_t valid = requested_bytes(entry, node);
    uint32_t end = first + input->length;
    if (end > valid) end = valid;
    bool refresh = entry->stale && !entry->dirty;
    uint32_t begin = refresh ? 0 : entry->valid_bytes;
    if (first <= begin && end > begin && (!refresh || end == valid)) {
        uint8_t *page = mm_phys_to_virt(entry->phys);
        __builtin_memcpy(page + begin, input->bytes + (begin - first), end - begin);
        entry->valid_bytes = end;
        entry->stale = false;
    }
}

static uint64_t alloc_buffered_page(const struct buffered_page *input)
{
    if (mm_alloc_file_page_copy)
        return mm_alloc_file_page_copy(input->bytes, input->length);
    /* Standalone cache fixtures provide the ordinary page allocator. */
    uint64_t physical = mm_alloc_accounted_page(NULL, MEMCG_FILE);
    if (physical) {
        uint8_t *page = mm_phys_to_virt(physical);
        __builtin_memcpy(page, input->bytes, input->length);
        if (input->length < PAGE_CACHE_PAGE_SIZE)
            __builtin_memset(page + input->length, 0, PAGE_CACHE_PAGE_SIZE - input->length);
    }
    return physical;
}

/** @brief Load and retain a file page without exposing a partial replacement.
 * @param node Borrowed key. @param offset Aligned file offset.
 * @param loader Provider of the complete reproducible page for a mapping load.
 * @param context Borrowed loader context or fully initialized buffered data.
 * @param fault True to defer all clean replacement and reclaim to fault pressure.
 * @param read_limit Maximum idle clean pages after optional buffered admission,
 * or zero for an ordinary mapping load.
 * @param phys Required output for a retained load, NULL for optional read
 * admission. @return Zero, PAGE_CACHE_FULL,
 * -ENOMEM for a frame/loader allocation failure, or another negative failure.
 * Slot availability is checked before PMM/provider work, then rechecked at
 * publication. A failed load leaves the old entry intact, except a separately
 * committed clean reclaim after PMM exhaustion may already have evicted it.
 */
static int page_cache_load_internal(const struct storage_node *node, uint64_t offset,
                                    page_cache_loader loader, void *context, uint64_t *phys,
                                    bool fault, uint32_t read_limit)
{
    uint64_t flags, page, evicted = 0;
    struct page_cache_overflow *spare = NULL;
    bool attempted = false;
    if (!node || (!phys && !read_limit) || (offset & (PAGE_CACHE_PAGE_SIZE - 1ULL)))
        return -1;

    /* Select available capacity before taking a physical frame. No slot pointer
     * escapes the lock: another caller may pin, invalidate or consume it. */
    for (;;) {
        kernel_spin_lock_irqsave(&cache_lock, &flags);
        struct page_cache_entry *entry = find_entry(node, offset);
        if (entry) {
            if (read_limit) {
                if (!fault) extend_buffered_page(entry, node, context, 0);
                kernel_spin_unlock_irqrestore(&cache_lock, flags);
                kernel_free(spare);
                return 0;
            }
            retain_entry(entry); ++cache_hits;
            bool needs_refresh = (entry->stale && !entry->dirty) ||
                                 requested_bytes(entry,node)>entry->valid_bytes;
            uint64_t existing=entry->phys;
            kernel_spin_unlock_irqrestore(&cache_lock, flags);
            kernel_free(spare);
            if (needs_refresh) return refresh_hit(node,loader,context,existing,phys,fault);
            *phys=existing; return 0;
        }
        if (!loader && !read_limit) {
            kernel_spin_unlock_irqrestore(&cache_lock, flags);
            kernel_free(spare); return -1;
        }
        bool capped = read_limit && cache_report.reclaimable >= read_limit;
        bool available = find_slot(fault, read_limit) || (!capped && spare);
        kernel_spin_unlock_irqrestore(&cache_lock, flags);
        if (available) break;
        if (capped) { kernel_free(spare); return PAGE_CACHE_FULL; }
        if (attempted) return fault ? -ENOMEM : PAGE_CACHE_FULL;
        spare = kernel_malloc(sizeof(*spare));
        if (spare) *spare = (struct page_cache_overflow){0};
        attempted = true;
    }

    page = read_limit ? alloc_buffered_page(context) : mm_alloc_accounted_page(NULL, MEMCG_FILE);
    if (!page) {
        /* A concurrently published hit needs no frame and must not evict. */
        if (phys && !page_cache_lookup(node, offset, phys)) { kernel_free(spare); return 0; }
        if (!fault && !read_limit && page_cache_reclaim(1))
            page = mm_alloc_accounted_page(NULL, MEMCG_FILE);
        if (!page) { kernel_free(spare); return -ENOMEM; }
    }
    int result = read_limit ? 0 : loader(page, context);
    if (result < 0) {
        mm_free_page(page); kernel_free(spare);
        return result == -ENOMEM || result == -EAGAIN ? result : -1;
    }

    for (;;) {
        struct page_cache_overflow *owner;
        kernel_spin_lock_irqsave(&cache_lock, &flags);
        struct page_cache_entry *entry = find_entry(node, offset);
        if (entry) {
            if (read_limit) {
                if (!fault) extend_buffered_page(entry, node, context, 0);
                kernel_spin_unlock_irqrestore(&cache_lock, flags);
                mm_free_page(page);
                kernel_free(spare);
                return 0;
            }
            retain_entry(entry); ++cache_hits;
            bool needs_refresh = (entry->stale && !entry->dirty) ||
                                 requested_bytes(entry,node)>entry->valid_bytes;
            uint64_t existing=entry->phys;
            kernel_spin_unlock_irqrestore(&cache_lock, flags);
            int result=needs_refresh ? merge_loaded_tail(node,existing,page) : 0;
            mm_free_page(page); kernel_free(spare);
            if (result<0) { page_cache_release(existing); return -1; }
            *phys=existing; return 0;
        }
        bool capped = read_limit && cache_report.reclaimable >= read_limit;
        entry = find_slot(fault, read_limit);
        if (!entry && spare && !capped) {
            overflow_link(spare); spare = NULL;
            entry = find_slot(fault, read_limit);
        }
        if (entry) {
            if (entry->used) evicted=detach_entry(entry,true);
            entry=take_free(&owner);
            uint32_t valid = page_valid_bytes(node->size, offset);
            *entry = (struct page_cache_entry){.used = 1,
                .clean = reloadable_node(node) && valid,
                .idle_limit = read_limit,
                .size_authoritative = read_limit != 0,
                .key_size_uniform = read_limit && valid == PAGE_CACHE_PAGE_SIZE,
                .refs = phys ? 1 : 0, .valid_bytes = valid,
                .phys = page, .offset = offset, .node = *node,
                .owner = owner};
            key_root=tree_insert(key_root,entry,false);
            phys_root=tree_insert(phys_root,entry,true);
            ++cache_report.resident;
            if (phys) *phys = page;
            else if (reclaimable(entry)) idle_add(entry);
            kernel_spin_unlock_irqrestore(&cache_lock, flags);
            if (evicted) mm_free_page(evicted);
            kernel_free(spare); return 0;
        }
        kernel_spin_unlock_irqrestore(&cache_lock, flags);
        if (capped) { mm_free_page(page); kernel_free(spare); return PAGE_CACHE_FULL; }
        if (attempted) { mm_free_page(page); return fault ? -ENOMEM : PAGE_CACHE_FULL; }
        spare = kernel_malloc(sizeof(*spare));
        if (spare) *spare = (struct page_cache_overflow){0};
        attempted = true;
    }
}

/** @brief Load a file page with the ordinary replacement/reclaim policy.
 * @param node Borrowed key. @param offset Aligned file offset.
 * @param loader Reproducible page loader. @param context Borrowed loader state.
 * @param phys Required frame result. @return Zero, PAGE_CACHE_FULL, or errno.
 * The caller may hold the normal cache-loading locks; no pointer is retained.
 */
int page_cache_load(const struct storage_node *node, uint64_t offset,
                    page_cache_loader loader, void *context, uint64_t *phys)
{ return page_cache_load_internal(node, offset, loader, context, phys, false, 0); }

/** @brief Load a fault page without unbounded clean-frame replacement/reclaim.
 * @param node Borrowed key. @param offset Aligned file offset.
 * @param loader Reproducible page loader. @param context Borrowed loader state.
 * @param phys Required frame result. @return Zero or negative errno.
 * Fault and loader locks may be held. On resource shortage, the outer fault
 * boundary performs separately budgeted reclaim after those locks are dropped.
 */
int page_cache_load_fault(const struct storage_node *node, uint64_t offset,
                          page_cache_loader loader, void *context, uint64_t *phys)
{ return page_cache_load_internal(node, offset, loader, context, phys, true, 0); }

/** @brief Release one retained cache reference.
 * @param phys Owned aligned cache frame; zero or unknown is a no-op.
 * Ordinary idle clean overflow and stale pages are detached under cache_lock
 * and returned outside it. Buffered overflow pages may stay on the clean
 * eviction list only while the idle budget permits it.
 */
void page_cache_release(uint64_t phys)
{
    uint64_t flags, released = 0;
    struct page_cache_overflow *empty = NULL;
    if (!phys) return;
    kernel_spin_lock_irqsave(&cache_lock, &flags);
    struct page_cache_entry *entry=find_phys(phys);
    if (entry) {
        bool last = entry->refs == 1;
        if (entry->refs && entry->refs != UINT32_MAX) --entry->refs;
        bool now_reclaimable=reclaimable(entry);
        if (last && now_reclaimable) idle_add(entry);
        struct page_cache_overflow *owner=entry->owner;
        bool drop_overflow = owner && cache_report.reclaimable > entry->idle_limit;
        if ((now_reclaimable && (entry->stale || drop_overflow)) ||
            (entry->retired && !entry->refs))
            released = detach_and_trim(entry, &empty);
    }
    kernel_spin_unlock_irqrestore(&cache_lock, flags);
    if (released) mm_free_page(released);
    kernel_free(empty);
}

/** @brief Retain a resident frame without inspecting its backing.
 * @param phys Aligned cache frame. @return Zero on hit, negative otherwise.
 */
int page_cache_retain(uint64_t phys)
{
    uint64_t flags;
    if (!phys) return -1;
    kernel_spin_lock_irqsave(&cache_lock, &flags);
    struct page_cache_entry *entry = find_phys(phys);
    if (entry) retain_entry(entry);
    kernel_spin_unlock_irqrestore(&cache_lock, flags);
    return entry ? 0 : -1;
}

/** @brief Test whether a frame is cache-owned without taking a reference.
 * @param phys Candidate frame. @return Nonzero on a current hit.
 */
int page_cache_owns(uint64_t phys)
{
    uint64_t flags;
    if (!phys) return 0;
    kernel_spin_lock_irqsave(&cache_lock, &flags);
    int found = find_phys(phys) != NULL;
    kernel_spin_unlock_irqrestore(&cache_lock, flags);
    return found;
}

/** @brief Record an actual write or admitted shared-cache write fault.
 * @param phys Aligned held frame; zero and non-cache frames are ignored. For a
 * fault the caller marks dirty before writable publication. The cache lock
 * serializes state; no page reference or writeback ownership moves.
 */
void page_cache_note_write(uint64_t phys)
{
    if (!phys) return;
    uint64_t flags; kernel_spin_lock_irqsave(&cache_lock, &flags);
    struct page_cache_entry *entry = find_phys(phys);
    if (entry && !entry->retired) {
        if (reclaimable(entry)) idle_remove(entry);
        if (!entry->dirty) {
            entry->dirty = 1;
            entry->dirty_prev = dirty_tail;
            if (dirty_tail) dirty_tail->dirty_next = entry;
            else dirty_head = entry;
            dirty_tail = entry;
            ++cache_report.dirty;
        }
        entry->clean = 0;
        if (entry->writeback == CACHE_WB_ASYNC) entry->writeback = CACHE_WB_REDIRTY;
    }
    kernel_spin_unlock_irqrestore(&cache_lock, flags);
}

uint32_t page_cache_read_prefix(const struct storage_node *node, uint64_t offset,
                               void *bytes, uint32_t length, uint32_t *miss)
{
    uint32_t copied = 0;
    *miss = length;
    while (copied < length) {
        uint64_t pos = offset + copied;
        uint64_t base = pos & ~(PAGE_CACHE_PAGE_SIZE - 1);
        uint32_t in_page = pos - base;
        uint64_t flags;
        kernel_spin_lock_irqsave(&cache_lock, &flags);
        struct page_cache_entry *entry = find_entry(node, base);
        uint32_t valid = entry && (!entry->stale || entry->dirty) ? entry->valid_bytes : 0;
        if (valid <= in_page) {
            if (!copied) {
                entry = find_at_or_after(node, base + 1);
                if (entry && entry->offset - pos < length) *miss = entry->offset - pos;
            }
            kernel_spin_unlock_irqrestore(&cache_lock, flags);
            break;
        }
        uint32_t take = valid - in_page;
        if (take > length - copied) take = length - copied;
        const uint8_t *page = mm_phys_to_virt(entry->phys);
        __builtin_memcpy((uint8_t *)bytes + copied, page + in_page, take);
        if (reclaimable(entry) && entry != idle_tail) {
            idle_remove(entry);
            idle_add(entry);
        }
        ++cache_hits;
        kernel_spin_unlock_irqrestore(&cache_lock, flags);
        copied += take;
        if (valid < PAGE_CACHE_PAGE_SIZE) break;
    }
    return copied;
}

/** @brief Bound optional admissions to one eighth of RAM or 256 MiB.
 * @param extra_kib Additional free headroom for an entire speculative window.
 * @return Idle page limit, zero when free memory is low.
 */
static uint32_t buffered_read_limit(uint32_t extra_kib)
{
    uint64_t memory_kib = mm_total_memory_kib();
    uint64_t pages = memory_kib / (8 * (PAGE_CACHE_PAGE_SIZE / 1024));
    uint32_t limit = pages < PAGE_CACHE_BUFFERED_MAX_PAGES ? pages : PAGE_CACHE_BUFFERED_MAX_PAGES;
    uint64_t floor = memory_kib / 32;
    if (floor < 1024) floor = 1024;
    return limit && mm_free_memory_kib() > floor + extra_kib ? limit : 0;
}

/** @copydoc page_cache_read_window */
uint32_t page_cache_read_window(const struct storage_node *node, uint64_t offset,
                                uint64_t *start)
{
    if (!node || !start || (offset & (PAGE_CACHE_PAGE_SIZE - 1)) ||
        offset >= node->size || node->size - offset < PAGE_CACHE_PAGE_SIZE ||
        !reloadable_node(node)) return 0;
    uint32_t limit = buffered_read_limit(PAGE_CACHE_READ_WINDOW / 1024);
    if (!limit) return 0;
    uint64_t base = offset & ~((uint64_t)PAGE_CACHE_READ_WINDOW - 1);
    uint64_t end = node->size & ~(PAGE_CACHE_PAGE_SIZE - 1);
    if (end - base > PAGE_CACHE_READ_WINDOW) end = base + PAGE_CACHE_READ_WINDOW;
    uint64_t first = offset, last = offset + PAGE_CACHE_PAGE_SIZE, flags;
    kernel_spin_lock_irqsave(&cache_lock, &flags);
    if (cache_report.reclaimable + (end - base) / PAGE_CACHE_PAGE_SIZE <= limit &&
        !find_entry(node, offset)) {
        while (first > base && !find_entry(node, first - PAGE_CACHE_PAGE_SIZE))
            first -= PAGE_CACHE_PAGE_SIZE;
        while (last < end && !find_entry(node, last)) last += PAGE_CACHE_PAGE_SIZE;
    }
    kernel_spin_unlock_irqrestore(&cache_lock, flags);
    *start = first;
    return last - first > PAGE_CACHE_PAGE_SIZE ? (uint32_t)(last - first) : 0;
}

/** @copydoc page_cache_store_neighbors */
void page_cache_store_neighbors(const struct storage_node *node, uint64_t start,
                                const void *data, uint32_t length, uint64_t offset)
{
    if (!node || !data || !reloadable_node(node) || length > PAGE_CACHE_READ_WINDOW ||
        ((start | length | offset) & (PAGE_CACHE_PAGE_SIZE - 1)) ||
        offset < start || offset - start >= length ||
        start >= node->size || length > node->size - start) return;
    uint32_t limit = buffered_read_limit(length / 1024);
    if (!limit) return;
    for (uint32_t pos = 0; pos < length; pos += PAGE_CACHE_PAGE_SIZE) {
        if (start + pos == offset) continue;
        struct buffered_page load = {.bytes = (const uint8_t *)data + pos,
                                     .length = PAGE_CACHE_PAGE_SIZE};
        if (page_cache_load_internal(node, start + pos, NULL, &load, NULL, true, limit))
            break;
    }
}

/** @copydoc page_cache_store_read */
void page_cache_store_read(const struct storage_node *node, uint64_t offset,
                           const void *bytes, uint32_t length)
{
    if (!length || length > UINT64_MAX - offset || !reloadable_node(node)) return;
    uint32_t limit = buffered_read_limit(0);
    bool admit = limit != 0;
    const uint8_t *input = bytes;
    while (length) {
        uint64_t base = offset & ~(PAGE_CACHE_PAGE_SIZE - 1);
        uint32_t first = offset - base;
        uint32_t take = PAGE_CACHE_PAGE_SIZE - first;
        if (take > length) take = length;
        struct buffered_page load = {.bytes = input, .length = take};

        /* A new page must represent every file byte through the current EOF.
         * A short or unaligned read can still complete a resident suffix. */
        if (admit && !first && take == page_valid_bytes(node->size, base)) {
            if (page_cache_load_internal(node, base, NULL, &load, NULL, false, limit))
                admit = false;
        } else {
            uint64_t flags;
            kernel_spin_lock_irqsave(&cache_lock, &flags);
            struct page_cache_entry *entry = find_entry(node, base);
            if (entry) extend_buffered_page(entry, node, &load, first);
            kernel_spin_unlock_irqrestore(&cache_lock, flags);
        }
        offset += take;
        input += take;
        length -= take;
    }
}

/** @brief Reconcile resident pages with a committed native file transfer. */
static void copy_cached_range(const struct storage_node *node, uint64_t offset,
                              void *read, const void *write, uint32_t length)
{
    if (!length || length > UINT64_MAX - offset || !reloadable_node(node)) return;
    uint64_t end = offset + length;
    uint64_t cursor = offset & ~(PAGE_CACHE_PAGE_SIZE - 1);
    while (cursor < end) {
        uint64_t flags;
        kernel_spin_lock_irqsave(&cache_lock, &flags);
        struct page_cache_entry *entry = read && !dirty_head ? NULL :
            find_at_or_after(node, cursor);
        if (!entry || entry->offset >= end) {
            kernel_spin_unlock_irqrestore(&cache_lock, flags);
            return;
        }
        uint64_t first = offset > entry->offset ? offset : entry->offset;
        uint64_t page_end = entry->offset + (read ? entry->valid_bytes :
                                              page_valid_bytes(end, entry->offset));
        uint64_t last = page_end < end ? page_end : end;
        if (first < last && (write || entry->dirty)) {
            retain_entry(entry);
            uint64_t physical = entry->phys;
            size_t at = first - offset, in_page = first - entry->offset;
            uint64_t base = entry->offset;
            kernel_spin_unlock_irqrestore(&cache_lock, flags);
            uint8_t *cached = mm_phys_to_virt(physical);
            if (read) {
                __builtin_memmove((uint8_t *)read + at, cached + in_page, last - first);
            } else {
                __builtin_memmove(cached + in_page, (const uint8_t *)write + at, last - first);
                kernel_spin_lock_irqsave(&cache_lock, &flags);
                if (in_page <= entry->valid_bytes && last - entry->offset > entry->valid_bytes)
                    entry->valid_bytes = last - entry->offset;
                kernel_spin_unlock_irqrestore(&cache_lock, flags);
            }
            page_cache_release(physical);
            cursor = base > UINT64_MAX - PAGE_CACHE_PAGE_SIZE ? end :
                base + PAGE_CACHE_PAGE_SIZE;
            continue;
        }
        cursor = entry->offset > UINT64_MAX - PAGE_CACHE_PAGE_SIZE ? end :
            entry->offset + PAGE_CACHE_PAGE_SIZE;
        kernel_spin_unlock_irqrestore(&cache_lock, flags);
    }
}

void page_cache_read_overlay(const struct storage_node *node, uint64_t offset,
                             void *buffer, uint32_t length)
{ copy_cached_range(node, offset, buffer, NULL, length); }

void page_cache_write_update(const struct storage_node *node, uint64_t offset,
                             const void *buffer, uint32_t length)
{ copy_cached_range(node, offset, NULL, buffer, length); }

bool page_cache_writeback_pending(uint64_t phys)
{
    uint64_t flags;
    kernel_spin_lock_irqsave(&cache_lock, &flags);
    struct page_cache_entry *entry = find_phys(phys);
    bool pending = entry && entry->writeback;
    kernel_spin_unlock_irqrestore(&cache_lock, flags);
    return pending;
}

#ifdef CONFIG_FUSE_FS
/** @copydoc page_cache_async_begin */
bool page_cache_async_begin(const struct storage_node *node, uint64_t start, uint64_t end,
                            struct page_cache_async_page *out)
{
    uint64_t flags;
    kernel_spin_lock_irqsave(&cache_lock, &flags);
    for (struct page_cache_entry *entry = dirty_head; entry; entry = entry->dirty_next) {
        if (entry->retired || entry->writeback || entry->offset >= end ||
            (entry->offset < start && start - entry->offset >= PAGE_CACHE_PAGE_SIZE) ||
            !page_cache_same_inode(node, &entry->node)) continue;
        retain_entry(entry);
        entry->writeback = CACHE_WB_ASYNC;
        *out = (struct page_cache_async_page){entry->offset, entry->phys, entry->valid_bytes};
        kernel_spin_unlock_irqrestore(&cache_lock, flags);
        return true;
    }
    kernel_spin_unlock_irqrestore(&cache_lock, flags);
    return false;
}

/** @copydoc page_cache_async_end */
void page_cache_async_end(uint64_t physical, bool success)
{
    uint64_t flags;
    kernel_spin_lock_irqsave(&cache_lock, &flags);
    struct page_cache_entry *entry = find_phys(physical);
    if (success && entry->writeback == CACHE_WB_ASYNC) {
        clear_dirty(entry);
        entry->stale = false;
        entry->clean = !entry->retired;
    }
    entry->writeback = CACHE_WB_NONE;
    kernel_spin_unlock_irqrestore(&cache_lock, flags);
    page_cache_release(physical);
}
#endif

int page_cache_writeback(uint32_t volume, const struct storage_node *node,
                         uint64_t start, uint64_t end, uint32_t budget,
                         const struct page_cache_writeback_ops *ops, void *context)
{
    uint64_t flags;
    uint32_t selected = 0;
    kernel_spin_lock_irqsave(&cache_lock, &flags);
    for (struct page_cache_entry *entry = dirty_head; entry && selected < budget;
         entry = entry->dirty_next) {
        if (entry->retired || entry->writeback || !reloadable_node(&entry->node) ||
            entry->node.volume_id != volume || entry->offset >= end ||
            (entry->offset < start && start - entry->offset >= PAGE_CACHE_PAGE_SIZE) ||
            (node && !page_cache_same_inode(node, &entry->node))) continue;
        entry->writeback = CACHE_WB_SYNC;
        ++selected;
    }
    kernel_spin_unlock_irqrestore(&cache_lock, flags);
    if (!selected) return 0;

    /* The execution writer excludes new write faults across the shootdown and
     * I/O. Dirty entries cannot be reclaimed and the writer pins their keys. */
    ops->protect(volume, node, start, end);
    int error = 0;
    for (struct page_cache_entry *entry = dirty_head; entry; entry = entry->dirty_next) {
        if (entry->writeback != CACHE_WB_SYNC) continue;
        const void *bytes = mm_phys_to_virt(entry->phys);
        int rc = entry->valid_bytes ?
            ops->write(&entry->node, entry->offset, bytes, entry->valid_bytes) : 0;
        if (!rc) entry->writeback = CACHE_WB_WRITTEN;
        else if (!error) error = rc;
    }
    int sync_error = ops->sync(context);

    kernel_spin_lock_irqsave(&cache_lock, &flags);
    struct page_cache_entry *last = dirty_tail;
    for (struct page_cache_entry *entry = dirty_head, *next; entry; entry = next) {
        next = entry->dirty_next;
        bool was_last = entry == last;
        if (entry->writeback == CACHE_WB_WRITTEN && !sync_error) {
            clear_dirty(entry);
            entry->stale = false;
            entry->clean = !entry->retired && reloadable_node(&entry->node);
            if (reclaimable(entry)) idle_add(entry);
        } else if (entry->writeback == CACHE_WB_SYNC || entry->writeback == CACHE_WB_WRITTEN) {
            defer_dirty(entry);
        }
        if (entry->writeback == CACHE_WB_SYNC || entry->writeback == CACHE_WB_WRITTEN)
            entry->writeback = CACHE_WB_NONE;
        if (was_last) break;
    }
    kernel_spin_unlock_irqrestore(&cache_lock, flags);
    return error ? error : sync_error ? sync_error : 1;
}

/** @brief Read incrementally maintained frame domains without equating unknown with dirty.
 * @param out Required snapshot, NULL ignored. Cache lock only; no page pin,
 * heap allocation or provider operation occurs.
 */
void page_cache_report(struct page_cache_report *out)
{
    if (!out) return;
    uint64_t flags;
    kernel_spin_lock_irqsave(&cache_lock, &flags);
    *out = cache_report;
    kernel_spin_unlock_irqrestore(&cache_lock, flags);
}

/** @brief Count idle proven-clean data frames under the cache lock.
 * @return Snapshot of pages eligible at that instant; no reference is acquired.
 */
uint64_t page_cache_reclaimable_pages(void)
{
    uint64_t flags, count;
    kernel_spin_lock_irqsave(&cache_lock, &flags);
    count=cache_report.reclaimable;
    kernel_spin_unlock_irqrestore(&cache_lock, flags);
    return count;
}

/** @brief Detach one eligible frame under cache_lock.
 * @return Detached physical frame to release after unlocking, or zero; overflow
 * metadata remains cache-owned and available for reuse.
 */
static uint64_t detach_clean(void)
{
    return idle_head ? detach_entry(idle_head, true) : 0;
}

/** @brief Return up to budget_pages clean, unreferenced data frames to PMM.
 * @param budget_pages Maximum physical data pages to return. @return Pages actually returned.
 * IRQ-safe and non-sleeping: no provider or heap operation; each frame is
 * detached under cache_lock and its sole PMM reference is released afterward.
 */
uint64_t page_cache_reclaim(uint64_t budget_pages)
{
    uint64_t reclaimed = 0;
    while (reclaimed < budget_pages) {
        uint64_t flags;
        kernel_spin_lock_irqsave(&cache_lock, &flags);
        uint64_t phys = detach_clean();
        kernel_spin_unlock_irqrestore(&cache_lock, flags);
        if (!phys) break;
        mm_free_page(phys); ++reclaimed;
    }
    return reclaimed;
}

/** @brief Inspect a bounded set of cache slots and return actual free frames.
 * @param budget Maximum inspected slots, capped at 32. @param inspected
 * Optional work count. @param cycle_complete Optional full-pass indicator.
 * @param candidates Optional count of resident, non-retired entries visited.
 * @return Pages whose last PMM reference was actually released. The persistent
 * cursor is protected by cache_lock; PMM release occurs outside that lock.
 */
uint32_t page_cache_pressure_scan_count(uint32_t budget, uint32_t *inspected,
                                       bool *cycle_complete, uint32_t *candidates)
{
    uint32_t work = 0, freed = 0, resident = 0;
    bool complete = false;
    if (inspected) *inspected = 0;
    if (cycle_complete) *cycle_complete = false;
    if (candidates) *candidates = 0;
    if (budget > 32) budget = 32;
    while (work < budget && !complete) {
        uint64_t flags, physical = 0;
        kernel_spin_lock_irqsave(&cache_lock, &flags);
        if (pressure_cycle_pending) {
            pressure_cycle_pending = false;
            complete = true;
        } else {
            struct page_cache_entry *entry;
            struct page_cache_overflow *owner = NULL;
            if (!pressure_in_overflow) {
                entry = &entries[pressure_fixed_index++];
                if (pressure_fixed_index == PAGE_CACHE_MAX) {
                    pressure_chunk = overflow;
                    pressure_chunk_index = 0;
                    pressure_in_overflow = pressure_chunk != NULL;
                    if (!pressure_in_overflow) {
                        pressure_fixed_index = 0;
                        complete = true;
                    }
                }
            } else {
                owner = pressure_chunk;
                entry = &owner->entries[pressure_chunk_index++];
                if (pressure_chunk_index == PAGE_CACHE_OVERFLOW_ENTRIES) {
                    pressure_chunk = owner->next;
                    pressure_chunk_index = 0;
                    if (!pressure_chunk) {
                        pressure_in_overflow = false;
                        pressure_fixed_index = 0;
                        complete = true;
                    }
                }
            }
            ++work;
            CACHE_PROBE(4);
            if (entry->used && !entry->retired) ++resident;
            if (reclaimable(entry)) {
                physical = detach_entry(entry,true);
            }
        }
        if (complete) ++pressure_epoch;
        kernel_spin_unlock_irqrestore(&cache_lock, flags);
        if (physical && mm_free_page_reclaimed(physical)) ++freed;
    }
    if (inspected) *inspected = work;
    if (cycle_complete) *cycle_complete = complete;
    if (candidates) *candidates = resident;
    return freed;
}

int page_cache_reclaim_memcg_step(struct cgroup *group, uint64_t *after,
    bool (*exclude)(const struct address_space *, uint64_t))
{
    uint64_t flags, physical = 0, offset = 0;
    struct storage_node node;
    kernel_spin_lock_irqsave(&cache_lock, &flags);
    struct page_cache_entry *next = NULL;
    for (struct page_cache_entry *entry = phys_root; entry;) {
        if (entry->phys > *after) {
            next = entry;
            entry = entry->phys_tree.left;
        } else entry = entry->phys_tree.right;
    }
    if (!next) {
        kernel_spin_unlock_irqrestore(&cache_lock, flags);
        return 0;
    }
    uint64_t previous = *after;
    *after = next->phys;
    if (next->retired || !mm_page_charged_to(next->phys, group)) {
        kernel_spin_unlock_irqrestore(&cache_lock, flags);
        return 1;
    }
    if (reclaimable(next)) {
        physical = detach_entry(next, true);
        kernel_spin_unlock_irqrestore(&cache_lock, flags);
        return mm_free_page_reclaimed(physical) ? 2 : 1;
    }
    if ((!next->clean && !next->dirty) || !reloadable_node(&next->node)) {
        kernel_spin_unlock_irqrestore(&cache_lock, flags);
        return 1;
    }
    physical = next->phys;
    node = next->node;
    offset = next->offset;
    bool dirty = next->dirty;
    retain_entry(next);
    kernel_spin_unlock_irqrestore(&cache_lock, flags);
    int result = dirty && storage_sync_file ? storage_sync_file(&node, offset,
        offset + PAGE_CACHE_PAGE_SIZE) : 0;
    if (!result && syscall_mm_unmap_file_page)
        syscall_mm_unmap_file_page(&node, offset, physical, exclude);
    page_cache_release(physical);
    if (!page_cache_owns(physical)) return 2;
    if (result == -EBUSY || result == -EAGAIN) {
        *after = previous;
        return -EAGAIN;
    }
    kernel_spin_lock_irqsave(&cache_lock, &flags);
    next = find_phys(physical);
    physical = next && reclaimable(next) ? detach_entry(next, true) : 0;
    kernel_spin_unlock_irqrestore(&cache_lock, flags);
    return physical && mm_free_page_reclaimed(physical) ? 2 : 1;
}

/** @brief Inspect a bounded cache slice without requesting candidate totals.
 * @param budget Maximum slots. @param inspected Optional work output.
 * @param cycle_complete Optional completed-cycle output. @return Freed frames.
 */
uint32_t page_cache_pressure_scan(uint32_t budget, uint32_t *inspected,
                                  bool *cycle_complete)
{ return page_cache_pressure_scan_count(budget, inspected, cycle_complete, NULL); }

/** @brief Snapshot the number of shared cache scanner cycle completions.
 * @return Modulo-64-bit sequence under cache_lock. No pointer or page pin is
 * retained, and no allocator, provider operation or sleeping is entered.
 */
uint64_t page_cache_pressure_epoch(void)
{
    uint64_t flags, result;
    kernel_spin_lock_irqsave(&cache_lock, &flags);
    result = pressure_epoch;
    kernel_spin_unlock_irqrestore(&cache_lock, flags);
    return result;
}

/** @brief Invalidate the matching clean cache entries under execution ownership.
 * @param volume Backing volume. @param node Optional exact inode identity.
 * @param start First invalid byte. @param end Exclusive byte limit.
 * @param stale_pins Mark clean pinned entries for reload.
 * @param unmap Revoke reclaimable mappings before the next fault.
 */
static void invalidate_entries(uint32_t volume, const struct storage_node *node,
                               uint64_t start, uint64_t end, bool stale_pins, bool unmap)
{
    struct storage_node key = node ? *node : (struct storage_node){.volume_id = volume};
    uint64_t cursor = start & ~(PAGE_CACHE_PAGE_SIZE - 1);
    for (;;) {
        struct page_cache_overflow *empty = NULL;
        uint64_t flags, physical = 0, mapped = 0;
        kernel_spin_lock_irqsave(&cache_lock, &flags);
        struct page_cache_entry *entry = find_key_at_or_after(&key, cursor);
        if (!entry || entry->node.volume_id != volume ||
            (node && (entry->offset >= end || !page_cache_same_inode(&entry->node, node)))) {
            kernel_spin_unlock_irqrestore(&cache_lock, flags);
            break;
        }
        key = entry->node;
        cursor = entry->offset + 1;
        if (reclaimable(entry))
            physical = detach_and_trim(entry, &empty);
        else if (stale_pins && entry->clean) {
            entry->stale = true;
            if (unmap && syscall_mm_unmap_file_page) {
                retain_entry(entry);
                mapped = entry->phys;
            }
        }
        kernel_spin_unlock_irqrestore(&cache_lock, flags);
        if (mapped) {
            syscall_mm_unmap_file_page(&key, cursor - 1, mapped, NULL);
            page_cache_release(mapped);
        }
        if (physical) mm_free_page(physical);
        kernel_free(empty);
    }
}

void page_cache_invalidate_node(const struct storage_node *node)
{
    if (node) invalidate_entries(node->volume_id, node, 0, UINT64_MAX, false, false);
}

void page_cache_invalidate_data(const struct storage_node *node, uint64_t offset, uint64_t length)
{
    if (node && length && length <= UINT64_MAX - offset)
        invalidate_entries(node->volume_id, node, offset, offset + length, true, false);
}

/** @copydoc page_cache_invalidate_mappings */
void page_cache_invalidate_mappings(const struct storage_node *node, uint64_t offset, uint64_t length)
{
    if (node && length && length <= UINT64_MAX - offset)
        invalidate_entries(node->volume_id, node, offset, offset + length, true, true);
}

void page_cache_invalidate_volume(uint32_t volume)
{
    invalidate_entries(volume, NULL, 0, UINT64_MAX, true, false);
}

/* Retire terminal identities while leaving their outstanding physical pins
 * owned. Idle frames and metadata are released without cache_lock. */
static void forget_entries(uint32_t volume, const struct storage_node *node)
{
    struct storage_node key = node ? *node : (struct storage_node){.volume_id = volume};
    for (;;) {
        struct page_cache_overflow *empty = NULL;
        uint64_t flags, physical = 0;
        kernel_spin_lock_irqsave(&cache_lock, &flags);
        struct page_cache_entry *entry = find_key_at_or_after(&key, 0);
        if (!entry || entry->node.volume_id != volume ||
            (node && !page_cache_same_inode(&entry->node, node))) {
            kernel_spin_unlock_irqrestore(&cache_lock, flags);
            break;
        }
        if (entry->refs) retire_entry(entry);
        else physical = detach_and_trim(entry, &empty);
        kernel_spin_unlock_irqrestore(&cache_lock, flags);
        if (physical) mm_free_page(physical);
        kernel_free(empty);
    }
}

void page_cache_forget_node(const struct storage_node *node)
{
    if (node) forget_entries(node->volume_id, node);
}

void page_cache_forget_volume(uint32_t volume)
{
    forget_entries(volume, NULL);
}

/** @brief Apply an already committed zero/punch to resident aliases.
 * @param node Stable inode identity. @param offset Inclusive byte offset.
 * @param length Nonzero, non-overflowing committed range.
 * @return None. Caller serializes the provider mutation with file faults and
 * inode destruction; direct user writes race normally with the operation.
 * Each frame is pinned under cache_lock and cleared through the guaranteed
 * PMM direct map after unlocking; aliases and bytes outside the range survive.
 */
void page_cache_zero_range(const struct storage_node *node, uint64_t offset, uint64_t length)
{
    if (!node || !length || length > UINT64_MAX - offset) return;
    uint64_t flags, cursor = offset & ~(PAGE_CACHE_PAGE_SIZE - 1);
    uint64_t end = offset + length;
    for (;;) {
        kernel_spin_lock_irqsave(&cache_lock, &flags);
        struct page_cache_entry *entry = find_at_or_after(node, cursor);
        if (!entry || entry->offset >= end) {
            kernel_spin_unlock_irqrestore(&cache_lock, flags);
            break;
        }
        retain_entry(entry);
        uint64_t phys = entry->phys, base = entry->offset;
        cursor = base + 1;
        kernel_spin_unlock_irqrestore(&cache_lock, flags);
        uint64_t first = offset > base ? offset - base : 0;
        uint64_t bytes = PAGE_CACHE_PAGE_SIZE - first;
        if (end - (base + first) < bytes) bytes = end - (base + first);
        void *mapping = mm_phys_to_virt(phys);
        __builtin_memset((uint8_t *)mapping + first, 0, (size_t)bytes);
        kernel_spin_lock_irqsave(&cache_lock, &flags);
        uint32_t valid = page_valid_bytes(entry->node.size, entry->offset);
        uint32_t initialized = first + bytes < valid ? first + bytes : valid;
        if (first <= entry->valid_bytes && initialized > entry->valid_bytes)
            entry->valid_bytes = initialized;
        kernel_spin_unlock_irqrestore(&cache_lock, flags);
        page_cache_release(phys);
    }
}

/** @brief Refresh the cached pages of one inode in an identity-index subtree.
 * @param entry Subtree root under cache_lock, nullable.
 * @param node Stable inode key.
 * @param new_size Committed file size.
 * @param shrink In/out flag for a shrink detected against any cached size.
 */
static void resize_inode_pages(struct page_cache_entry *entry,
                               const struct storage_node *node,
                               uint64_t new_size, bool *shrink)
{
    if (!entry) return;
    CACHE_PROBE(1);
    /* A stat before each mmap fault can revisit an already refreshed subtree. */
    if (entry->key_size_uniform && entry->node.size == new_size) return;
    int order = compare_key(node, 0, &entry->node, 0);
    if (order <= 0)
        resize_inode_pages(entry->key_tree.left, node, new_size, shrink);
    if (order == 0) {
        if (entry->node.size > new_size) *shrink = true;
        entry->node.size = new_size;
        entry->size_authoritative = 1;
        uint32_t valid = page_valid_bytes(new_size, entry->offset);
        if (entry->valid_bytes > valid) entry->valid_bytes = valid;
    }
    if (order >= 0)
        resize_inode_pages(entry->key_tree.right, node, new_size, shrink);
    update_key_size_uniform(entry);
}

/** @brief Publish an authoritative file size to all resident pages.
 * @param node Stable inode key. @param old_size Prior committed file size.
 * @param new_size New committed file size. @return None.
 * Caller serializes file faults and mutations. Equal sizes also refresh the
 * authoritative cap. Newly invalid bytes from shrink, including a shrink
 * first detected against a resident entry's prior size, are zeroed;
 * later growth reloads only the newly valid suffix before publishing a mapping.
 */
void page_cache_resize_node(const struct storage_node *node,uint64_t old_size,uint64_t new_size)
{
    if (!node) return;
    bool shrink=new_size<old_size;
    uint64_t flags; kernel_spin_lock_irqsave(&cache_lock,&flags);
    resize_inode_pages(key_root, node, new_size, &shrink);
    kernel_spin_unlock_irqrestore(&cache_lock,flags);
    if (shrink && new_size<UINT64_MAX)
        page_cache_zero_range(node,new_size,UINT64_MAX-new_size);
}

/** @brief Snapshot resident entry and cache-hit counts.
 * @param count Optional resident entry output. @param hits Optional cumulative hit output.
 * @return None; both values are read under the same cache lock.
 */
void page_cache_stats(uint32_t *count, uint32_t *hits)
{
    uint64_t flags;
    kernel_spin_lock_irqsave(&cache_lock, &flags);
    if (count) *count = cache_report.resident > UINT32_MAX ? UINT32_MAX : (uint32_t)cache_report.resident;
    if (hits) *hits = cache_hits;
    kernel_spin_unlock_irqrestore(&cache_lock, flags);
}

/* Native filesystem modules share this core-owned interface. */
EXPORT_SYMBOL(page_cache_invalidate_node);
EXPORT_SYMBOL(page_cache_has_inode);
EXPORT_SYMBOL(page_cache_forget_node);
EXPORT_SYMBOL(page_cache_forget_volume);
EXPORT_SYMBOL(page_cache_resize_node);
EXPORT_SYMBOL(page_cache_zero_range);

/** @brief Snapshot cached and safely reclaimable frame counts in KiB.
 * @param resident Required resident output. @param reclaimable Required output.
 * The maintained counts are sampled together under the cache lock.
 */
void page_cache_memory_kib(uint64_t *resident, uint64_t *reclaimable)
{
    struct page_cache_report report;
    page_cache_report(&report);
    *resident = report.resident > UINT64_MAX / 4 ? UINT64_MAX : report.resident * 4;
    *reclaimable = report.reclaimable > UINT64_MAX / 4 ? UINT64_MAX : report.reclaimable * 4;
}
