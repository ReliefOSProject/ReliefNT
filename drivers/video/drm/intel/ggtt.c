/* SPDX-License-Identifier: Apache-2.0 */
/* Adapted from XJ380m-gpu intel/intel_memory.cpp at 339e78b.
 * One fixed arena suffices for the firmware mode, command ring and copy source.
 */
#include "hd520.h"
#include <reliefnt/heap.h>

#define ARENA_START (128u * HD520_MIB)
#define ARENA_END (384u * HD520_MIB)
#define SCANOUT_ALIGNMENT (256u * 1024u)
#define SCANOUT_TAIL_PAGES 136u

/** @brief Lay out page-aligned ranges with an invalid page after each. */
static uint32_t layout(struct hd520_device *device, uint32_t base)
{
    struct hd520_buffers *buffers = &device->buffers;
    uint32_t frame_pages = (device->display.bytes + HD520_PAGE - 1) / HD520_PAGE;
    buffers->ring_map = (struct hd520_mapping){base, HD520_RING_BYTES / HD520_PAGE, 0, 0};
    base += HD520_RING_BYTES + HD520_PAGE;
    buffers->fence_map = (struct hd520_mapping){base, 1, 0, 0};
    base += 2 * HD520_PAGE;
    buffers->source_map = (struct hd520_mapping){base, frame_pages, 0, 0};
    base += (frame_pages + 1) * HD520_PAGE;
    for (unsigned i = 0; i < 2; ++i) {
        base = (base + SCANOUT_ALIGNMENT - 1) & ~(SCANOUT_ALIGNMENT - 1);
        buffers->scanout_map[i] = (struct hd520_mapping){
            .address = base, .pages = frame_pages + SCANOUT_TAIL_PAGES,
        };
        base += (buffers->scanout_map[i].pages + 1) * HD520_PAGE;
    }
    return base;
}

int hd520_ggtt_prepare(struct hd520_device *device)
{
    struct hd520_buffers *buffers = &device->buffers;
    if (buffers->original_entries)
        return -EBUSY;

    /* The original driver uses 128–384 MiB. Select an invalid span within
     * that window and save the previous values, including nonzero invalid PTEs. */
    uint64_t limit = (uint64_t)(device->ggtt_bytes / sizeof(uint64_t)) * HD520_PAGE;
    if (limit > ARENA_END)
        limit = ARENA_END;
    for (uint32_t base = ARENA_START; base < limit;) {
        uint32_t end = layout(device, base);
        if (end > limit)
            break;
        uint32_t first = base / HD520_PAGE, last = end / HD520_PAGE;
        uint32_t page = first;
        while (page < last && !(device->ggtt[page] & 1))
            ++page;
        if (page < last) {
            base = ((page + 1) * HD520_PAGE + SCANOUT_ALIGNMENT - 1) &
                   ~(SCANOUT_ALIGNMENT - 1);
            continue;
        }

        uint64_t *saved = kernel_malloc((size_t)(last - first) * sizeof(*saved));
        if (!saved)
            return -ENOMEM;
        for (page = first; page < last; ++page) {
            saved[page - first] = device->ggtt[page];
            if (saved[page - first] & 1) {
                kernel_free(saved);
                return -EBUSY;
            }
        }
        buffers->arena_first = first;
        buffers->original_entries = saved;
        return 0;
    }
    return -ENOSPC;
}

/** @brief Order uncached PTE writes before the Gen9 GT translation flush. */
static int invalidate(struct hd520_device *device)
{
    if (!hd520_accessible(device) || !(hd520_read(device, HD520_FORCEWAKE_ACK) & 1))
        return -EIO;
    __asm__ volatile("sfence" ::: "memory");
    hd520_write(device, HD520_GGTT_FLUSH, 1);
    if (hd520_read(device, HD520_GGTT_FLUSH) == UINT32_MAX)
        return -EIO;
    __asm__ volatile("mfence" ::: "memory");
    return 0;
}

/** @brief Gen9 client GGTT PTE with address bits 38:12 and a present bit. */
static uint64_t entry(uint64_t physical, uint32_t page)
{
    return (physical + (uint64_t)page * HD520_PAGE) | 1;
}

int hd520_ggtt_map(struct hd520_device *device, struct hd520_mapping *mapping,
                   uint64_t physical, uint32_t pages)
{
    const struct hd520_buffers *buffers = &device->buffers;
    if (!buffers->original_entries || mapping->mapped || !physical ||
        (physical & (HD520_PAGE - 1)) || !pages || pages > mapping->pages ||
        physical >= HD520_PHY_LIMIT || (uint64_t)pages * HD520_PAGE > HD520_PHY_LIMIT - physical)
        return -EINVAL;
    if (!hd520_accessible(device) || !(hd520_read(device, HD520_FORCEWAKE_ACK) & 1))
        return -EIO;
    uint32_t first = mapping->address / HD520_PAGE;
    const uint64_t *saved = buffers->original_entries + (first - buffers->arena_first);
    for (uint32_t i = 0; i <= pages; ++i)
        if (device->ggtt[first + i] != saved[i])
            return -EIO;

    /* Journal before publishing any write. Failed readback retains the
     * expected physical pages until the engine and display have drained. */
    mapping->physical = physical;
    mapping->mapped = pages;
    for (uint32_t i = 0; i < pages; ++i)
        device->ggtt[first + i] = entry(physical, i);
    __asm__ volatile("sfence" ::: "memory");
    for (uint32_t i = 0; i < pages; ++i)
        if (device->ggtt[first + i] != entry(physical, i))
            return -EIO;
    return invalidate(device);
}

int hd520_ggtt_check(const struct hd520_device *device,
                     const struct hd520_mapping *mapping)
{
    if (!mapping->mapped)
        return -EINVAL;
    uint32_t first = mapping->address / HD520_PAGE;
    for (uint32_t i = 0; i < mapping->mapped; ++i)
        if (device->ggtt[first + i] != entry(mapping->physical, i))
            return -EIO;
    return device->ggtt[first + mapping->mapped] & 1 ? -EIO : 0;
}

/** @brief Restore a drained range, including a retry after a partially posted write. */
int hd520_ggtt_unmap(struct hd520_device *device, struct hd520_mapping *mapping)
{
    if (!mapping->mapped)
        return 0;
    if (!hd520_accessible(device) || !(hd520_read(device, HD520_FORCEWAKE_ACK) & 1))
        return -EIO;
    uint32_t first = mapping->address / HD520_PAGE;
    const struct hd520_buffers *buffers = &device->buffers;
    const uint64_t *saved = buffers->original_entries + (first - buffers->arena_first);
    for (uint32_t i = 0; i < mapping->mapped; ++i) {
        uint64_t value = device->ggtt[first + i];
        if (value != saved[i] && value != entry(mapping->physical, i))
            return -EIO;
    }
    for (uint32_t i = 0; i < mapping->mapped; ++i)
        device->ggtt[first + i] = saved[i];
    __asm__ volatile("sfence" ::: "memory");
    for (uint32_t i = 0; i < mapping->mapped; ++i)
        if (device->ggtt[first + i] != saved[i])
            return -EIO;
    int ret = invalidate(device);
    if (!ret) {
        mapping->mapped = 0;
        mapping->physical = 0;
    }
    return ret;
}

/** @brief Retire every journaled mapping after ring stop and firmware restore. */
int hd520_ggtt_clear(struct hd520_device *device)
{
    struct hd520_buffers *buffers = &device->buffers;
    struct hd520_mapping *ranges[] = {
        &buffers->source_map, &buffers->scanout_map[0], &buffers->scanout_map[1],
        &buffers->ring_map, &buffers->fence_map,
    };
    for (unsigned i = 0; i < sizeof(ranges) / sizeof(ranges[0]); ++i) {
        int ret = hd520_ggtt_unmap(device, ranges[i]);
        if (ret)
            return ret;
    }
    return 0;
}
