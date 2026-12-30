/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_IO_64_NONATOMIC_LO_HI_H
#define _LINUX_IO_64_NONATOMIC_LO_HI_H
#include <linux/io.h>

static inline u64 lo_hi_readq(const volatile void __iomem *addr)
{
    u64 low = readl(addr);
    return low | ((u64)readl(addr + sizeof(u32)) << 32);
}
static inline void lo_hi_writeq(u64 value, volatile void __iomem *addr)
{
    writel((u32)value, addr);
    writel(value >> 32, addr + sizeof(u32));
}
static inline u64 lo_hi_readq_relaxed(const volatile void __iomem *addr)
{
    u64 low = readl_relaxed(addr);
    return low | ((u64)readl_relaxed(addr + sizeof(u32)) << 32);
}
static inline void lo_hi_writeq_relaxed(u64 value, volatile void __iomem *addr)
{
    writel_relaxed((u32)value, addr);
    writel_relaxed(value >> 32, addr + sizeof(u32));
}
#endif
