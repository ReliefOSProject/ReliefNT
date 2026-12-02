/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_POSIX_ACL_H
#define RELIEFNT_POSIX_ACL_H

#include <reliefnt/types.h>

#define POSIX_ACL_ACCESS_NAME "system.posix_acl_access"
#define POSIX_ACL_DEFAULT_NAME "system.posix_acl_default"
#define POSIX_ACL_XATTR_VERSION 2u

/* Linux's little-endian xattr ABI, native on ReliefNT's x86-64 targets. */
enum posix_acl_tag {
    ACL_USER_OBJ = 1, ACL_USER = 2, ACL_GROUP_OBJ = 4, ACL_GROUP = 8,
    ACL_MASK = 16, ACL_OTHER = 32
};

struct posix_acl_entry {
    uint16_t tag, perm;
    uint32_t id;
};

struct posix_acl_xattr {
    uint32_t version;
    struct posix_acl_entry entries[];
};

/** @brief Recognize the two Linux POSIX ACL extended attributes. */
static inline bool posix_acl_name(const char *name)
{
    return !__builtin_strcmp(name, POSIX_ACL_ACCESS_NAME) ||
           !__builtin_strcmp(name, POSIX_ACL_DEFAULT_NAME);
}

/** @brief Return whether the entry requires a UID or GID qualifier. */
static inline bool posix_acl_named(uint16_t tag)
{
    return tag == ACL_USER || tag == ACL_GROUP;
}

#endif
