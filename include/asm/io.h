/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_ASM_IO_H
#define RELIEFNT_ASM_IO_H
#include <linux/types.h>

/* x86 port operations use the Linux value, port argument order. */
u8 inb(u16 port);
u16 inw(u16 port);
u32 inl(u16 port);
void outb(u8 value, u16 port);
void outw(u16 value, u16 port);
void outl(u32 value, u16 port);
void insw(u16 port, void *buf, unsigned long count);
void outsw(u16 port, const void *buf, unsigned long count);

/* x86 UC mappings provide device ordering. Keep normal memory references
 * on the correct side of a descriptor publication or completion read. */
void __iomem *ioremap(resource_size_t offset, unsigned long size);
void __iomem *ioremap_wc(resource_size_t offset, unsigned long size);
void __iomem *ioremap_uc(resource_size_t offset, unsigned long size);
void iounmap(volatile void __iomem *addr);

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

static inline uint64_t readq(const volatile void __iomem *addr)
{
    uint64_t value = *(const volatile uint64_t *)addr;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return value;
}
static inline void writeq(uint64_t value, volatile void __iomem *addr)
{
    __atomic_thread_fence(__ATOMIC_RELEASE);
    *(volatile uint64_t *)addr = value;
}

/* x86 UC accesses with compiler ordering left to the caller. */
static inline u8 readb_relaxed(const volatile void __iomem *addr)
{
    return *(const volatile u8 *)addr;
}
static inline void writeb_relaxed(u8 value, volatile void __iomem *addr)
{
    *(volatile u8 *)addr = value;
}
static inline u16 readw_relaxed(const volatile void __iomem *addr)
{
    return *(const volatile u16 *)addr;
}
static inline void writew_relaxed(u16 value, volatile void __iomem *addr)
{
    *(volatile u16 *)addr = value;
}
static inline u32 readl_relaxed(const volatile void __iomem *addr)
{
    return *(const volatile u32 *)addr;
}
static inline void writel_relaxed(u32 value, volatile void __iomem *addr)
{
    *(volatile u32 *)addr = value;
}
static inline u64 readq_relaxed(const volatile void __iomem *addr)
{
    return *(const volatile u64 *)addr;
}
static inline void writeq_relaxed(u64 value, volatile void __iomem *addr)
{
    *(volatile u64 *)addr = value;
}

/* UC framebuffer aliases require scalar I/O copies without SIMD state. */
static inline void __memcpy_io(volatile void *dst, const volatile void *src, size_t bytes)
{
    size_t count = bytes / 4;
    __asm__ volatile("cld; rep movsl" : "+D"(dst), "+S"(src), "+c"(count) :: "memory", "cc");
    count = bytes % 4;
    __asm__ volatile("rep movsb" : "+D"(dst), "+S"(src), "+c"(count) :: "memory");
}
static inline void memcpy_toio(volatile void __iomem *dst, const void *src, size_t bytes)
{
    __memcpy_io(dst, src, bytes);
}
static inline void memcpy_fromio(void *dst, const volatile void __iomem *src, size_t bytes)
{
    __memcpy_io(dst, src, bytes);
}
static inline void memset_io(volatile void __iomem *dst, int value, size_t bytes)
{
    __asm__ volatile("cld; rep stosb" : "+D"(dst), "+c"(bytes) : "a"((u8)value) : "memory", "cc");
}
#endif
