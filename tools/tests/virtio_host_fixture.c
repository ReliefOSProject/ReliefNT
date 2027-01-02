/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <linux/virtio_config.h>

/* A coherent, identity DMA domain lets the device model read and write the
 * driver's actual wire descriptors without emulating a PCI transport. */
void *kernel_malloc(size_t size) { return calloc(1, size); }
void kernel_free(void *memory) { free(memory); }
uint64_t mm_virt_to_phys(const void *memory) { return (uintptr_t)memory; }

void *dma_alloc_coherent(struct device *dev, size_t size, dma_addr_t *handle, gfp_t flags)
{
    (void)dev;
    (void)flags;
    void *memory = aligned_alloc(PAGE_SIZE, (size + PAGE_SIZE - 1) & PAGE_MASK);
    if (memory) {
        memset(memory, 0, size);
        *handle = (uintptr_t)memory;
    }
    return memory;
}

void dma_free_coherent(struct device *dev, size_t size, void *memory, dma_addr_t handle)
{
    (void)dev;
    (void)size;
    assert(handle == (uintptr_t)memory);
    free(memory);
}

dma_addr_t dma_map_single(struct device *dev, void *memory, size_t size, enum dma_data_direction dir)
{
    (void)dev;
    assert(memory && size && dir != DMA_NONE);
    return (uintptr_t)memory;
}

void dma_unmap_single(struct device *dev, dma_addr_t address, size_t size, enum dma_data_direction dir)
{
    (void)dev;
    assert(address && size && dir != DMA_NONE);
}

void virtio_check_driver_offered_feature(const struct virtio_device *dev, unsigned int bit)
{
    if (!dev->dev.driver) return;
    const struct virtio_driver *driver = drv_to_virtio(dev->dev.driver);
    for (unsigned int i = 0; i < driver->feature_table_size; ++i)
        if (driver->feature_table[i] == bit) return;
    assert(!"driver queried a feature outside its table");
}
