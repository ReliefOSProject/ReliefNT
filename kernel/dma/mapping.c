/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/dma-mapping.h>
#include <linux/export.h>
#include <reliefnt/dma.h>
#include <reliefnt/mm.h>

static u64 bus_limit(const struct device *dev, u64 mask)
{
    return dev->bus_dma_limit && dev->bus_dma_limit < mask ? dev->bus_dma_limit : mask;
}

/** @brief Allocate zeroed coherent pages in the device's direct DMA aperture.
 * @param dev Live device with a negotiated coherent mask.
 * @param size Nonzero requested bytes. @param handle Bus address on success.
 * @param gfp The physical page allocator is non-sleeping for all supported flags.
 * @return Owned CPU mapping or NULL. The handle is not a CPU pointer.
 */
void *dma_alloc_coherent(struct device *dev, size_t size, dma_addr_t *handle, gfp_t gfp)
{
    (void)gfp;
    if (!dev || !handle || !dev->coherent_dma_mask) return NULL;
    struct dma_buffer buffer = {0};
    if (dma_buffer_alloc(&buffer, size, bus_limit(dev, dev->coherent_dma_mask))) return NULL;
    __builtin_memset(buffer.cpu, 0, buffer.capacity);
    *handle = buffer.physical;
    return buffer.cpu;
}
EXPORT_SYMBOL(dma_alloc_coherent);

/** @brief Return a coherent allocation after the device has stopped accessing it.
 * @param dev Allocating device. @param size Original requested bytes.
 * @param cpu_addr Original CPU address. @param handle Original DMA address.
 */
void dma_free_coherent(struct device *dev, size_t size, void *cpu_addr, dma_addr_t handle)
{
    if (!dev || !cpu_addr || !size || size > (u64)UINT32_MAX * 4096 ||
        !handle || (handle & 4095) || mm_phys_to_virt(handle) != cpu_addr)
        return;
    mm_free_pages(handle, (uint32_t)((size + 4095) / 4096));
}
EXPORT_SYMBOL(dma_free_coherent);

/** @brief Map a caller-pinned contiguous kernel buffer for direct DMA.
 * @param dev DMA owner. @param cpu_addr Start of the kernel buffer.
 * @param size Byte count. @param dir Transfer direction.
 * @return Bus address or DMA_MAPPING_ERROR for a hole, overflow or mask violation.
 * No IOMMU or bounce buffer is installed. Callers retain pages until unmap.
 */
dma_addr_t dma_map_single(struct device *dev, void *cpu_addr, size_t size,
                          enum dma_data_direction dir)
{
    if (!dev || !dev->dma_mask || !cpu_addr || !size || !valid_dma_direction(dir) ||
        size - 1 > UINTPTR_MAX - (uintptr_t)cpu_addr)
        return DMA_MAPPING_ERROR;
    u64 mask = bus_limit(dev, *dev->dma_mask);
    dma_addr_t first = mm_virt_to_phys(cpu_addr);
    if (!first || first > mask || size - 1 > mask - first) return DMA_MAPPING_ERROR;
    for (size_t offset = 4096 - ((uintptr_t)cpu_addr & 4095); offset < size; offset += 4096) {
        if (mm_virt_to_phys((uint8_t *)cpu_addr + offset) != first + offset)
            return DMA_MAPPING_ERROR;
    }
    dma_sync_single_for_device(dev, first, size, dir);
    return first;
}
EXPORT_SYMBOL(dma_map_single);

/** @brief Order coherent CPU writes before publishing a descriptor to hardware.
 * @param dev DMA owner. @param addr Live bus address. @param size Mapped extent.
 * @param dir Original transfer direction. Does not complete device work.
 */
void dma_sync_single_for_device(struct device *dev, dma_addr_t addr, size_t size,
                                enum dma_data_direction dir)
{
    (void)dev; (void)addr; (void)size; (void)dir;
    __atomic_thread_fence(__ATOMIC_RELEASE);
}
EXPORT_SYMBOL(dma_sync_single_for_device);

/** @brief Order CPU reads after observing completion on coherent x86 hardware.
 * @param dev DMA owner. @param addr Live bus address. @param size Mapped extent.
 * @param dir Original direction. No waiting or ownership changes.
 */
void dma_sync_single_for_cpu(struct device *dev, dma_addr_t addr, size_t size,
                             enum dma_data_direction dir)
{
    (void)dev; (void)addr; (void)size; (void)dir;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
}
EXPORT_SYMBOL(dma_sync_single_for_cpu);

/** @brief Finish the direct mapping after the controller has completed DMA.
 * @param dev DMA owner. @param addr Bus address. @param size Original byte count.
 * @param dir Original direction. The caller may now release its pages.
 */
void dma_unmap_single(struct device *dev, dma_addr_t addr, size_t size,
                      enum dma_data_direction dir)
{
    dma_sync_single_for_cpu(dev, addr, size, dir);
}
EXPORT_SYMBOL(dma_unmap_single);
