/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __LINUX_UNALIGNED_H
#define __LINUX_UNALIGNED_H
#include <linux/types.h>
#include <linux/byteorder/generic.h>

#define __get_unaligned_t(type, ptr) \
    (((const struct __attribute__((packed)) { type item; } *)(ptr))->item)
#define __put_unaligned_t(type, val, ptr) \
    do { ((struct __attribute__((packed)) { type item; } *)(ptr))->item = (val); } while (0)
#define get_unaligned(ptr) __get_unaligned_t(__typeof__(*(ptr)), ptr)
#define put_unaligned(val, ptr) __put_unaligned_t(__typeof__(*(ptr)), val, ptr)

static inline u16 get_unaligned_le16(const void *ptr)
{
    return le16_to_cpu(__get_unaligned_t(__le16, ptr));
}
static inline void put_unaligned_le16(u16 value, void *ptr)
{
    __put_unaligned_t(__le16, cpu_to_le16(value), ptr);
}

static inline u32 get_unaligned_le32(const void *ptr)
{
    return le32_to_cpu(__get_unaligned_t(__le32, ptr));
}
static inline void put_unaligned_le32(u32 value, void *ptr)
{
    __put_unaligned_t(__le32, cpu_to_le32(value), ptr);
}

static inline u64 get_unaligned_le64(const void *ptr)
{
    return le64_to_cpu(__get_unaligned_t(__le64, ptr));
}
static inline void put_unaligned_le64(u64 value, void *ptr)
{
    __put_unaligned_t(__le64, cpu_to_le64(value), ptr);
}

static inline u32 get_unaligned_le24(const void *ptr)
{
    const u8 *bytes = ptr;
    u32 value = 0;
    for (unsigned int i = 0; i < 3; i++)
        value |= (u32)bytes[i] << (8 * i);
    return value;
}
static inline void put_unaligned_le24(u32 value, void *ptr)
{
    u8 *bytes = ptr;
    for (unsigned int i = 0; i < 3; i++)
        bytes[i] = value >> (8 * i);
}

static inline u64 get_unaligned_le48(const void *ptr)
{
    const u8 *bytes = ptr;
    u64 value = 0;
    for (unsigned int i = 0; i < 6; i++)
        value |= (u64)bytes[i] << (8 * i);
    return value;
}
static inline void put_unaligned_le48(u64 value, void *ptr)
{
    u8 *bytes = ptr;
    for (unsigned int i = 0; i < 6; i++)
        bytes[i] = value >> (8 * i);
}

static inline u16 get_unaligned_be16(const void *ptr)
{
    return be16_to_cpu(__get_unaligned_t(__be16, ptr));
}
static inline void put_unaligned_be16(u16 value, void *ptr)
{
    __put_unaligned_t(__be16, cpu_to_be16(value), ptr);
}

static inline u32 get_unaligned_be32(const void *ptr)
{
    return be32_to_cpu(__get_unaligned_t(__be32, ptr));
}
static inline void put_unaligned_be32(u32 value, void *ptr)
{
    __put_unaligned_t(__be32, cpu_to_be32(value), ptr);
}

static inline u64 get_unaligned_be64(const void *ptr)
{
    return be64_to_cpu(__get_unaligned_t(__be64, ptr));
}
static inline void put_unaligned_be64(u64 value, void *ptr)
{
    __put_unaligned_t(__be64, cpu_to_be64(value), ptr);
}

static inline u32 get_unaligned_be24(const void *ptr)
{
    const u8 *bytes = ptr;
    u32 value = 0;
    for (unsigned int i = 0; i < 3; i++)
        value |= (u32)bytes[2 - i] << (8 * i);
    return value;
}
static inline void put_unaligned_be24(u32 value, void *ptr)
{
    u8 *bytes = ptr;
    for (unsigned int i = 0; i < 3; i++)
        bytes[2 - i] = value >> (8 * i);
}

static inline u64 get_unaligned_be48(const void *ptr)
{
    const u8 *bytes = ptr;
    u64 value = 0;
    for (unsigned int i = 0; i < 6; i++)
        value |= (u64)bytes[5 - i] << (8 * i);
    return value;
}
static inline void put_unaligned_be48(u64 value, void *ptr)
{
    u8 *bytes = ptr;
    for (unsigned int i = 0; i < 6; i++)
        bytes[5 - i] = value >> (8 * i);
}
#endif
