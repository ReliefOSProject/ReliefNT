/* SPDX-License-Identifier: Apache-2.0 */
#include <drm/ttm/ttm_bo.h>
#include <linux/export.h>
#include <drm/ttm/ttm_tt.h>
#include <linux/vmalloc.h>

int ttm_mem_io_reserve(struct ttm_device *bdev, struct ttm_resource *mem)
{
    if (mem->bus.addr || mem->bus.offset) return 0;
    mem->bus.is_iomem = false;
    return bdev->funcs->io_mem_reserve ? bdev->funcs->io_mem_reserve(bdev, mem) : 0;
}
EXPORT_SYMBOL(ttm_mem_io_reserve);

void ttm_mem_io_free(struct ttm_device *bdev, struct ttm_resource *mem)
{
    if (!mem || (!mem->bus.addr && !mem->bus.offset)) return;
    if (bdev->funcs->io_mem_free) bdev->funcs->io_mem_free(bdev, mem);
    mem->bus = (struct ttm_bus_placement){0};
}
EXPORT_SYMBOL(ttm_mem_io_free);

static int map_io(struct ttm_buffer_object *bo, struct ttm_resource *mem,
                  void __iomem **ptr)
{
    int ret = ttm_mem_io_reserve(bo->bdev, mem);
    if (ret) return ret;
    if (!mem->bus.is_iomem) return -EINVAL;
    if (mem->bus.addr) *ptr = mem->bus.addr;
    else if (mem->bus.caching == ttm_write_combined) *ptr = ioremap_wc(mem->bus.offset, mem->size);
    else *ptr = ioremap(mem->bus.offset, mem->size);
    return *ptr ? 0 : -ENOMEM;
}

static void unmap_io(struct ttm_resource *mem, void __iomem *ptr)
{
    if (ptr && !mem->bus.addr) iounmap(ptr);
}

/** @brief Synchronously move an idle BO. Do not publish the destination until
 * every required mapping is established and all bytes have been transferred. */
int ttm_bo_move_memcpy(struct ttm_buffer_object *bo, struct ttm_operation_ctx *ctx,
                       struct ttm_resource *dest)
{
    struct ttm_device *bdev = bo->bdev;
    struct ttm_resource *src = bo->resource;
    bool src_io = src && !ttm_manager_type(bdev, src->mem_type)->use_tt;
    bool dst_io = !ttm_manager_type(bdev, dest->mem_type)->use_tt;
    bool copy_tt = !src_io && ttm_tt_is_populated(bo->ttm);
    void __iomem *from = NULL, *to = NULL;
    int ret = ttm_bo_wait_ctx(bo, ctx);
    if (ret) return ret;
    if (src_io) {
        ret = map_io(bo, src, &from);
        if (ret) return ret;
    }
    if (dst_io) ret = map_io(bo, dest, &to);
    else if (src_io) ret = ttm_tt_populate(bdev, bo->ttm, ctx);
    if (ret) {
        unmap_io(src, from);
        return ret;
    }

    if (src_io || dst_io) {
        for (size_t i = 0; i < bo->base.size; i += PAGE_SIZE) {
            size_t len = bo->base.size - i;
            if (len > PAGE_SIZE) len = PAGE_SIZE;
            if (!src_io && !copy_tt)
                memset_io((u8 __iomem *)to + i, 0, len);
            else if (dst_io)
                memcpy_toio((u8 __iomem *)to + i, src_io ? (u8 __iomem *)from + i :
                            page_address(bo->ttm->pages[i >> PAGE_SHIFT]), len);
            else
                memcpy_fromio(page_address(bo->ttm->pages[i >> PAGE_SHIFT]),
                              (u8 __iomem *)from + i, len);
        }
    }
    unmap_io(src, from);
    unmap_io(dest, to);
    if (dst_io) {
        ttm_tt_destroy(bdev, bo->ttm);
        bo->ttm = NULL;
    }
    ttm_bo_move_null(bo, dest);
    return 0;
}
EXPORT_SYMBOL(ttm_bo_move_memcpy);

int ttm_bo_vmap(struct ttm_buffer_object *bo, struct iosys_map *map)
{
    struct ttm_resource *res = bo->resource;
    if (!res) return -EINVAL;
    int rc = ttm_mem_io_reserve(bo->bdev, res);
    if (rc) return rc;
    if (res->bus.is_iomem) {
        void __iomem *ptr;
        rc = map_io(bo, res, &ptr);
        if (!rc) iosys_map_set_vaddr_iomem(map, ptr);
        return rc;
    }
    struct ttm_operation_ctx ctx = {0};
    if (!bo->ttm) return -EINVAL;
    rc = ttm_tt_populate(bo->bdev, bo->ttm, &ctx);
    if (rc) return rc;
    void *ptr = vmap(bo->ttm->pages, bo->ttm->num_pages, VM_MAP, PAGE_KERNEL);
    if (!ptr) return -ENOMEM;
    iosys_map_set_vaddr(map, ptr);
    return 0;
}
EXPORT_SYMBOL(ttm_bo_vmap);

void ttm_bo_vunmap(struct ttm_buffer_object *bo, struct iosys_map *map)
{
    if (iosys_map_is_null(map)) return;
    if (map->is_iomem) unmap_io(bo->resource, map->vaddr_iomem);
    else vunmap(map->vaddr);
    iosys_map_clear(map);
}
EXPORT_SYMBOL(ttm_bo_vunmap);
