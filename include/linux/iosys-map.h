/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_IOSYS_MAP_H
#define RELIEFNT_LINUX_IOSYS_MAP_H
#include <linux/io.h>
#include <linux/types.h>

struct iosys_map {
    union { void *vaddr; void __iomem *vaddr_iomem; };
    bool is_iomem;
};

#define IOSYS_MAP_INIT_VADDR(addr) { .vaddr = (addr) }
#define IOSYS_MAP_INIT_VADDR_IOMEM(addr) { .vaddr_iomem = (addr), .is_iomem = true }

static inline void iosys_map_set_vaddr(struct iosys_map *map, void *addr)
{
    *map = (struct iosys_map)IOSYS_MAP_INIT_VADDR(addr);
}
static inline void iosys_map_set_vaddr_iomem(struct iosys_map *map, void __iomem *addr)
{
    *map = (struct iosys_map)IOSYS_MAP_INIT_VADDR_IOMEM(addr);
}
static inline bool iosys_map_is_null(const struct iosys_map *map)
{
    return map->is_iomem ? !map->vaddr_iomem : !map->vaddr;
}
static inline bool iosys_map_is_set(const struct iosys_map *map)
{
    return !iosys_map_is_null(map);
}
static inline void iosys_map_clear(struct iosys_map *map)
{
    iosys_map_set_vaddr(map, NULL);
}
static inline void iosys_map_incr(struct iosys_map *map, size_t bytes)
{
    if (map->is_iomem) map->vaddr_iomem = (u8 __iomem *)map->vaddr_iomem + bytes;
    else map->vaddr = (u8 *)map->vaddr + bytes;
}
static inline void iosys_map_memcpy_to(struct iosys_map *map, size_t offset,
                                       const void *src, size_t len)
{
    if (!map->is_iomem) {
        __builtin_memcpy((u8 *)map->vaddr + offset, src, len);
        return;
    }
    memcpy_toio((u8 __iomem *)map->vaddr_iomem + offset, src, len);
}
static inline void iosys_map_memcpy_from(void *dst, const struct iosys_map *map,
                                         size_t offset, size_t len)
{
    if (!map->is_iomem) {
        __builtin_memcpy(dst, (const u8 *)map->vaddr + offset, len);
        return;
    }
    memcpy_fromio(dst, (const u8 __iomem *)map->vaddr_iomem + offset, len);
}
#endif
