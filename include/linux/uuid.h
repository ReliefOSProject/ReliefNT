/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_UUID_H
#define _LINUX_UUID_H
#include <linux/types.h>
#define UUID_STRING_LEN 36
typedef struct { __u8 b[16]; } guid_t;
typedef struct { __u8 b[16]; } uuid_t;
typedef guid_t uuid_le;
#define GUID_INIT(a, b, c, d0, d1, d2, d3, d4, d5, d6, d7) \
    ((guid_t){{ (u8)(a), (u8)((a) >> 8), (u8)((a) >> 16), (u8)((a) >> 24), \
                (u8)(b), (u8)((b) >> 8), (u8)(c), (u8)((c) >> 8), \
                d0, d1, d2, d3, d4, d5, d6, d7 }})
#define UUID_INIT(a, b, c, d0, d1, d2, d3, d4, d5, d6, d7) \
    ((uuid_t){{ (u8)((a) >> 24), (u8)((a) >> 16), (u8)((a) >> 8), (u8)(a), \
                (u8)((b) >> 8), (u8)(b), (u8)((c) >> 8), (u8)(c), \
                d0, d1, d2, d3, d4, d5, d6, d7 }})
/** @brief Generate a binary version-4 UUID in network byte order. */
void generate_random_uuid(unsigned char uuid[16]);
/** @brief Generate a version-4 GUID in little-endian field order. */
void generate_random_guid(unsigned char guid[16]);
void uuid_gen(uuid_t *uuid);
void guid_gen(guid_t *guid);
bool uuid_is_valid(const char *uuid);
#endif
