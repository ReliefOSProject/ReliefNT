/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_IO_H
#define RELIEFNT_LINUX_IO_H
#include <asm/io.h>

struct device;
void __iomem *devm_ioremap(struct device *dev, resource_size_t offset, resource_size_t size);
void __iomem *devm_ioremap_wc(struct device *dev, resource_size_t offset, resource_size_t size);
void __iomem *devm_ioremap_uc(struct device *dev, resource_size_t offset, resource_size_t size);
void devm_iounmap(struct device *dev, void __iomem *addr);
void devm_ioremap_release(struct device *dev, void *res);

/* As in x86 lib/iomap.c, the low 64K above PIO_OFFSET encodes ports.
 * Real kernel MMIO mappings always use the high virtual address range. */
#define PIO_OFFSET 0x10000UL
static inline void __iomem *ioport_map(unsigned long port, unsigned int nr)
{
    return port <= 0xffff && nr && nr <= 0x10000 - port ?
           (void __iomem *)(PIO_OFFSET + port) : NULL;
}
static inline void ioport_unmap(void __iomem *addr) { (void)addr; }
static inline bool __is_ioport(const volatile void __iomem *addr)
{
    return (uintptr_t)addr - PIO_OFFSET < 0x10000UL;
}
static inline uint8_t ioread8(const volatile void __iomem *addr)
{
    return __is_ioport(addr) ? inb((uint16_t)(uintptr_t)addr) : readb(addr);
}
static inline void iowrite8(uint8_t value, volatile void __iomem *addr)
{
    if (__is_ioport(addr))
        outb(value, (uint16_t)(uintptr_t)addr);
    else
        writeb(value, addr);
}
static inline uint16_t ioread16(const volatile void __iomem *addr)
{
    return __is_ioport(addr) ? inw((uint16_t)(uintptr_t)addr) : readw(addr);
}
static inline void iowrite16(uint16_t value, volatile void __iomem *addr)
{
    if (__is_ioport(addr))
        outw(value, (uint16_t)(uintptr_t)addr);
    else
        writew(value, addr);
}
static inline uint32_t ioread32(const volatile void __iomem *addr)
{
    return __is_ioport(addr) ? inl((uint16_t)(uintptr_t)addr) : readl(addr);
}
static inline void iowrite32(uint32_t value, volatile void __iomem *addr)
{
    if (__is_ioport(addr))
        outl(value, (uint16_t)(uintptr_t)addr);
    else
        writel(value, addr);
}
#endif
