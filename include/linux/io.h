/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_IO_H
#define RELIEFNT_LINUX_IO_H
#include <reliefnt/port.h>

/* x86 UC mappings provide device ordering. Keep normal memory references
 * on the correct side of a descriptor publication or completion read. */
#ifndef __iomem
#define __iomem
#endif
static inline uint8_t readb(const volatile void __iomem *addr)
{
    uint8_t value = *(const volatile uint8_t *)addr;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return value;
}
static inline uint16_t readw(const volatile void __iomem *addr)
{
    uint16_t value = *(const volatile uint16_t *)addr;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return value;
}
static inline uint32_t readl(const volatile void __iomem *addr)
{
    uint32_t value = *(const volatile uint32_t *)addr;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return value;
}
static inline void writeb(uint8_t value, volatile void __iomem *addr)
{
    __atomic_thread_fence(__ATOMIC_RELEASE);
    *(volatile uint8_t *)addr = value;
}
static inline void writew(uint16_t value, volatile void __iomem *addr)
{
    __atomic_thread_fence(__ATOMIC_RELEASE);
    *(volatile uint16_t *)addr = value;
}
static inline void writel(uint32_t value, volatile void __iomem *addr)
{
    __atomic_thread_fence(__ATOMIC_RELEASE);
    *(volatile uint32_t *)addr = value;
}

/* Linux x86 port writes take the value before the port number. */
static inline uint8_t inb(uint16_t port) { return x86_64_inb(port); }
static inline uint16_t inw(uint16_t port) { return x86_64_inw(port); }
static inline uint32_t inl(uint16_t port) { return x86_64_inl(port); }
static inline void outb(uint8_t value, uint16_t port) { x86_64_outb(value, port); }
static inline void outw(uint16_t value, uint16_t port) { x86_64_outw(value, port); }
static inline void outl(uint32_t value, uint16_t port) { x86_64_outl(value, port); }
#endif
