/* SPDX-License-Identifier: Apache-2.0 */
#include "../../block/core/storage_internal.h"
#include <reliefnt/posix_acl.h>
#include <linux/errno.h>

#define EXT_ACL_VERSION 1u

/** @brief Validate canonical ACL entry order, qualifiers and permissions.
 * @param entries Borrowed ordered entries with globally mapped qualifiers.
 * @param count Number of entries. @return True for a valid nonempty ACL.
 */
static bool acl_valid(const struct posix_acl_entry *entries, unsigned count)
{
    if (count < 3 || entries[0].tag != ACL_USER_OBJ || entries[count - 1].tag != ACL_OTHER)
        return false;
    unsigned seen = 0;
    for (unsigned i = 0; i < count; ++i) {
        const struct posix_acl_entry *entry = &entries[i];
        switch (entry->tag) {
        case ACL_USER_OBJ: case ACL_USER: case ACL_GROUP_OBJ:
        case ACL_GROUP: case ACL_MASK: case ACL_OTHER: break;
        default: return false;
        }
        if (entry->perm > 7 || (i && entry->tag < entries[i - 1].tag)) return false;
        if (posix_acl_named(entry->tag)) {
            if (entry->id == UINT32_MAX) return false;
        } else if (seen & entry->tag) {
            return false;
        }
        seen |= entry->tag;
    }
    return (seen & ACL_GROUP_OBJ) && (!(seen & (ACL_USER | ACL_GROUP)) || (seen & ACL_MASK));
}

/** @brief Decode ext's version-1 compact entries into the Linux xattr format.
 * @param raw Borrowed on-disk ACL bytes. @param size Number of bytes.
 * @param result Receives an allocation owned by the caller.
 * @param count Receives the number of validated entries.
 * @return Zero or negative format/allocation errno.
 */
static int acl_decode(const void *raw, uint32_t size, struct posix_acl_xattr **result,
                      unsigned *count)
{
    const uint8_t *start = raw;
    if (size < 4 || ext4_get_le32(start) != EXT_ACL_VERSION) return -EIO;
    unsigned max_entries = (size - 4) / 4;
    struct posix_acl_xattr *acl = kernel_malloc(sizeof(*acl) +
                                               max_entries * sizeof(acl->entries[0]));
    if (!acl) return -ENOMEM;
    acl->version = POSIX_ACL_XATTR_VERSION;
    unsigned n = 0;
    uint32_t offset = 4;
    while (size - offset >= 4) {
        uint16_t tag = ext4_get_le16(start + offset);
        unsigned width = posix_acl_named(tag) ? 8 : 4;
        if (width > size - offset) break;
        acl->entries[n++] = (struct posix_acl_entry){tag, ext4_get_le16(start + offset + 2),
            width == 8 ? ext4_get_le32(start + offset + 4) : UINT32_MAX};
        offset += width;
    }
    if (offset != size || !acl_valid(acl->entries, n)) {
        kernel_free(acl);
        return -EIO;
    }
    *result = acl;
    *count = n;
    return 0;
}

/** @brief Load and decode an access or default ACL for a retained ext inode. */
static int acl_read(struct storage_volume *v, uint64_t ino, const struct ext4_inode_view *in,
                    bool is_default, struct posix_acl_xattr **acl, unsigned *count)
{
    void *raw;
    uint32_t length;
    int rc = storage_ext4_read_acl(v, ino, in, is_default, &raw, &length);
    if (!rc) rc = acl_decode(raw, length, acl, count);
    kernel_free(raw);
    return rc;
}

/** @brief Encode ordered Linux ACL entries and commit them with optional mode bits. */
static int acl_write(struct storage_volume *v, uint64_t ino, bool is_default,
                     const struct posix_acl_entry *entries, unsigned count,
                     const uint16_t *mode)
{
    if (!count) return storage_ext4_write_acl(v, ino, is_default, NULL, 0, mode);
    uint8_t *raw = kernel_malloc(4 + 8 * count);
    if (!raw) return -ENOMEM;
    uint32_t size = 4;
    ext4_put_le32(raw, EXT_ACL_VERSION);
    for (unsigned i = 0; i < count; ++i) {
        ext4_put_le16(raw + size, entries[i].tag);
        ext4_put_le16(raw + size + 2, entries[i].perm);
        size += 4;
        if (posix_acl_named(entries[i].tag)) {
            ext4_put_le32(raw + size, entries[i].id);
            size += 4;
        }
    }
    int rc = storage_ext4_write_acl(v, ino, is_default, raw, size, mode);
    kernel_free(raw);
    return rc;
}

/** @brief Project owner, mask (or owning group) and other entries into st_mode. */
static uint16_t acl_mode(const struct posix_acl_entry *entries, unsigned count, uint16_t mode)
{
    mode &= ~0777u;
    unsigned group = 0;
    for (unsigned i = 0; i < count; ++i) {
        const struct posix_acl_entry *entry = &entries[i];
        switch (entry->tag) {
        case ACL_USER_OBJ: mode |= entry->perm << 6; break;
        case ACL_GROUP_OBJ: case ACL_MASK: group = entry->perm; break;
        case ACL_OTHER: mode |= entry->perm; break;
        }
    }
    return mode | (uint16_t)(group << 3);
}

/** @brief Apply a mode to the ACL classes, preserving the named entries.
 * @param entries Valid mutable entries. @param count Entry count.
 * @param mode Permission bits to take or intersect.
 * @param intersect True for creation; false to replace affected chmod fields.
 */
static void acl_apply_mode(struct posix_acl_entry *entries, unsigned count, uint16_t mode,
                           bool intersect)
{
    bool masked = entries[count - 2].tag == ACL_MASK;
    for (unsigned i = 0; i < count; ++i) {
        unsigned perm;
        switch (entries[i].tag) {
        case ACL_USER_OBJ: perm = (mode >> 6) & 7; break;
        case ACL_GROUP_OBJ:
            if (masked) continue;
            /* fall through */
        case ACL_MASK: perm = (mode >> 3) & 7; break;
        case ACL_OTHER: perm = mode & 7; break;
        default: continue;
        }
        if (intersect) entries[i].perm &= perm;
        else entries[i].perm = perm;
    }
}

/** @copydoc storage_ext4_get_acl */
int storage_ext4_get_acl(struct storage_volume *v, uint64_t ino, const struct ext4_inode_view *in,
                         bool is_default, void *value, uint32_t capacity, uint32_t *length)
{
    struct posix_acl_xattr *acl;
    unsigned count;
    if ((in->mode & LINUX_S_IFMT) == LINUX_S_IFLNK) return -EOPNOTSUPP;
    int rc = acl_read(v, ino, in, is_default, &acl, &count);
    if (rc) return rc;
    *length = sizeof(*acl) + count * sizeof(acl->entries[0]);
    if (capacity && capacity < *length) rc = -ERANGE;
    else if (capacity) storage_memcpy(value, acl, *length);
    kernel_free(acl);
    return rc;
}

/** @copydoc storage_ext4_set_acl */
int storage_ext4_set_acl(struct storage_volume *v, uint64_t ino, const struct ext4_inode_view *in,
                         bool is_default, const void *value, uint32_t length, bool clear_setgid)
{
    const struct posix_acl_xattr *acl = value;
    if ((in->mode & LINUX_S_IFMT) == LINUX_S_IFLNK) return -EOPNOTSUPP;
    if (length && (length < sizeof(*acl) || (length - sizeof(*acl)) % sizeof(acl->entries[0]) ||
                   acl->version != POSIX_ACL_XATTR_VERSION)) return -EINVAL;
    unsigned count = length ? (length - sizeof(*acl)) / sizeof(acl->entries[0]) : 0;
    if (count && !acl_valid(acl->entries, count)) return -EINVAL;
    if (is_default && (in->mode & LINUX_S_IFMT) != LINUX_S_IFDIR) return count ? -EACCES : 0;
    if (!count && !in->inline_xattrs && !in->file_acl) return 0;
    if (!count || is_default) return acl_write(v, ino, is_default, count ? acl->entries : NULL, count, NULL);
    uint16_t mode = acl_mode(acl->entries, count, in->mode);
    if (clear_setgid) mode &= ~02000u;
    /* Three base entries are completely represented by mode bits. */
    return acl_write(v, ino, false, acl->entries, count == 3 ? 0 : count, &mode);
}

/** @copydoc storage_ext4_chmod_acl */
int storage_ext4_chmod_acl(struct storage_volume *v, uint64_t ino, const struct ext4_inode_view *in,
                           uint16_t mode)
{
    struct posix_acl_xattr *acl;
    unsigned count;
    int rc = acl_read(v, ino, in, false, &acl, &count);
    if (rc) return rc;
    acl_apply_mode(acl->entries, count, mode, false);
    rc = acl_write(v, ino, false, acl->entries, count, &mode);
    kernel_free(acl);
    return rc;
}

/** @copydoc storage_ext4_init_acl */
int storage_ext4_init_acl(struct storage_volume *v, uint64_t parent, const struct ext4_inode_view *dir,
                          uint64_t ino, struct ext4_inode_view *in, uint32_t umask)
{
    if ((in->mode & LINUX_S_IFMT) == LINUX_S_IFLNK)
        return storage_ext4_write_inode(v, ino, in);
    struct posix_acl_xattr *acl;
    unsigned count;
    int rc = acl_read(v, parent, dir, true, &acl, &count);
    if (rc == -ENODATA) {
        in->mode &= ~(umask & 0777u);
        return storage_ext4_write_inode(v, ino, in);
    }
    if (rc) return rc;
    uint16_t requested = in->mode;
    in->mode = (requested & ~0777u) | (acl_mode(acl->entries, count, requested) & requested & 0777u);
    rc = storage_ext4_write_inode(v, ino, in);
    bool directory = (in->mode & LINUX_S_IFMT) == LINUX_S_IFDIR;
    if (!rc && directory) rc = acl_write(v, ino, true, acl->entries, count, NULL);
    if (!rc && count > 3) {
        acl_apply_mode(acl->entries, count, requested, true);
        rc = acl_write(v, ino, false, acl->entries, count, NULL);
    }
    if (!rc && (directory || count > 3)) rc = storage_ext4_read_inode(v, ino, in);
    kernel_free(acl);
    return rc;
}
