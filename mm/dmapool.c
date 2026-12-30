/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/dmapool.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>

struct dma_block {
    struct dma_block *next;
    dma_addr_t dma;
} __attribute__((packed));

struct dma_page {
    struct list_head node;
    void *cpu;
    dma_addr_t dma;
};

struct dma_pool {
    spinlock_t lock;
    struct device *dev;
    struct list_head pools, pages;
    struct dma_block *free;
    size_t allocation, align, boundary;
    size_t nr_active, nr_blocks, nr_pages;
    unsigned int size;
    char name[32];
};

static DEFINE_MUTEX(pools_lock);
static DEFINE_MUTEX(pools_reg_lock);

static ssize_t pools_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    int used = sysfs_emit(buf, "poolinfo - 0.1\n");
    struct dma_pool *pool;
    mutex_lock(&pools_lock);
    list_for_each_entry(pool, &dev->dma_pools, pools) {
        unsigned long flags;
        spin_lock_irqsave(&pool->lock, flags);
        used += sysfs_emit_at(buf, used, "%-16s %4zu %4zu %4u %2zu\n", pool->name,
                              pool->nr_active, pool->nr_blocks, pool->size, pool->nr_pages);
        spin_unlock_irqrestore(&pool->lock, flags);
    }
    mutex_unlock(&pools_lock);
    return used;
}
static DEVICE_ATTR_RO(pools);

/** @copydoc dma_pool_create */
struct dma_pool *dma_pool_create(const char *name, struct device *dev, size_t size,
                                 size_t align, size_t boundary)
{
    if (!name || !dev || !size || size > 0x7fffffff) return NULL;
    if (!align) align = 1;
    if ((align & (align - 1)) || align > 0x7fffffff) return NULL;
    if (size < sizeof(struct dma_block)) size = sizeof(struct dma_block);
    size = (size + align - 1) & ~(align - 1);
    if (boundary && (boundary < size || (boundary & (boundary - 1)))) return NULL;

    struct dma_pool *pool = kzalloc(sizeof(*pool), GFP_KERNEL);
    if (!pool) return NULL;
    spin_lock_init(&pool->lock);
    INIT_LIST_HEAD(&pool->pages);
    pool->dev = dev;
    pool->size = size;
    pool->align = align;
    pool->boundary = boundary;
    pool->allocation = size < PAGE_SIZE ? PAGE_SIZE : size;
    /* The direct allocator promises page alignment. Larger alignments and
     * boundaries need room to skip a partial hardware window. */
    if (align > PAGE_SIZE || (boundary && size > PAGE_SIZE))
        pool->allocation += size;
    strscpy(pool->name, name, sizeof(pool->name));

    mutex_lock(&pools_reg_lock);
    if (list_empty(&dev->dma_pools) && device_create_file(dev, &dev_attr_pools)) {
        mutex_unlock(&pools_reg_lock);
        kfree(pool);
        return NULL;
    }
    mutex_lock(&pools_lock);
    list_add(&pool->pools, &dev->dma_pools);
    mutex_unlock(&pools_lock);
    mutex_unlock(&pools_reg_lock);
    return pool;
}
EXPORT_SYMBOL(dma_pool_create);

static void pool_add_page(struct dma_pool *pool, struct dma_page *page)
{
    size_t offset = -page->dma & (pool->align - 1);
    while (offset <= pool->allocation - pool->size) {
        dma_addr_t addr = page->dma + offset;
        if (pool->boundary) {
            size_t left = pool->boundary - (addr & (pool->boundary - 1));
            if (left < pool->size) {
                offset += left;
                continue;
            }
        }
        struct dma_block *block = page->cpu + offset;
        block->dma = addr;
        block->next = pool->free;
        pool->free = block;
        pool->nr_blocks++;
        offset += pool->size;
    }
    list_add(&page->node, &pool->pages);
    pool->nr_pages++;
}

/** @copydoc dma_pool_alloc */
void *dma_pool_alloc(struct dma_pool *pool, gfp_t flags, dma_addr_t *handle)
{
    unsigned long irqflags;
    spin_lock_irqsave(&pool->lock, irqflags);
    if (!pool->free) {
        spin_unlock_irqrestore(&pool->lock, irqflags);
        struct dma_page *page = kmalloc(sizeof(*page), flags);
        if (!page) return NULL;
        page->cpu = dma_alloc_coherent(pool->dev, pool->allocation, &page->dma, flags);
        if (!page->cpu) {
            kfree(page);
            return NULL;
        }
        spin_lock_irqsave(&pool->lock, irqflags);
        pool_add_page(pool, page);
    }
    struct dma_block *block = pool->free;
    pool->free = block->next;
    pool->nr_active++;
    *handle = block->dma;
    spin_unlock_irqrestore(&pool->lock, irqflags);
    if (flags & __GFP_ZERO) memset(block, 0, pool->size);
    return block;
}
EXPORT_SYMBOL(dma_pool_alloc);

/** @copydoc dma_pool_free */
void dma_pool_free(struct dma_pool *pool, void *cpu, dma_addr_t handle)
{
    struct dma_block *block = cpu;
    unsigned long flags;
    spin_lock_irqsave(&pool->lock, flags);
    block->dma = handle;
    block->next = pool->free;
    pool->free = block;
    pool->nr_active--;
    spin_unlock_irqrestore(&pool->lock, flags);
}
EXPORT_SYMBOL(dma_pool_free);

/** @copydoc dma_pool_destroy */
void dma_pool_destroy(struct dma_pool *pool)
{
    if (!pool) return;
    mutex_lock(&pools_reg_lock);
    mutex_lock(&pools_lock);
    list_del(&pool->pools);
    mutex_unlock(&pools_lock);
    if (list_empty(&pool->dev->dma_pools)) device_remove_file(pool->dev, &dev_attr_pools);
    mutex_unlock(&pools_reg_lock);

    if (pool->nr_active) dev_err(pool->dev, "DMA pool %s still in use\n", pool->name);
    struct dma_page *page, *next;
    list_for_each_entry_safe(page, next, &pool->pages, node) {
        list_del(&page->node);
        if (!pool->nr_active)
            dma_free_coherent(pool->dev, pool->allocation, page->cpu, page->dma);
        kfree(page);
    }
    kfree(pool);
}
EXPORT_SYMBOL(dma_pool_destroy);

static void dmam_pool_release(void *data) { dma_pool_destroy(data); }

struct dma_pool *dmam_pool_create(const char *name, struct device *dev, size_t size,
                                  size_t align, size_t boundary)
{
    struct dma_pool *pool = dma_pool_create(name, dev, size, align, boundary);
    if (pool && devm_add_action_or_reset(dev, dmam_pool_release, pool)) return NULL;
    return pool;
}
EXPORT_SYMBOL(dmam_pool_create);

void dmam_pool_destroy(struct dma_pool *pool)
{
    if (pool) devm_release_action(pool->dev, dmam_pool_release, pool);
}
EXPORT_SYMBOL(dmam_pool_destroy);
