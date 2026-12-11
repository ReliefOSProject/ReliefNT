/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_INITRAMFS_ARCHIVE_H
#define RELIEFNT_INITRAMFS_ARCHIVE_H
#include <reliefnt/types.h>
#include <linux/limits.h>

struct initramfs_entry {
    const char *name;
    uint32_t name_length, size, inode, mode, uid, gid, links, mtime;
    uint32_t device_major, device_minor, rdevice_major, rdevice_minor;
};

/* A member's name and metadata remain valid through end(). Body buffers
 * belong to the caller. A NULL start entry announces a TRAILER!!! boundary. */
struct initramfs_visitor {
    int (*start)(void *context, const struct initramfs_entry *entry);
    int (*data)(void *context, uint32_t offset, const uint8_t *bytes, uint32_t length);
    int (*end)(void *context, const struct initramfs_entry *entry);
};

enum initramfs_parse_state { INITRAMFS_PADDING, INITRAMFS_HEADER, INITRAMFS_NAME, INITRAMFS_BODY };

struct initramfs_parser {
    const struct initramfs_visitor *visitor;
    void *context;
    struct initramfs_entry entry;
    enum initramfs_parse_state state;
    uint32_t used, names, name_extent, padding, alignment, expected_sum, data_sum;
    bool crc, trailer;
    uint8_t field[LINUX_PATH_MAX + 3];
};

/** @brief Consume input and deliver complete metadata and bounded body chunks.
 * @param parser Exclusive parser initialized with its visitor/context, or zeroed.
 * @param input Readable input chunk. @param length Available bytes on entry,
 * consumed bytes on success or a format boundary.
 * @param outer True when raw input can encounter a following compressed member.
 * @return Zero when consumed, one at a non-CPIO member boundary, or negative
 * format/checksum/visitor errno. No allocation, I/O or source retention.
 */
int initramfs_feed(struct initramfs_parser *parser, const uint8_t *input,
                   size_t *length, bool outer);

/** @brief Read interleaved raw and compressed Linux initramfs members. */
int initramfs_decode(const void *image, size_t length,
                     const struct initramfs_visitor *visitor, void *context);
#endif
