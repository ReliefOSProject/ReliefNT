/* SPDX-License-Identifier: Apache-2.0 */
/* Wire format: Linux driver-api/early-userspace/buffer-format (newc/crc).
 * c_check is the specified unsigned byte sum, not a CRC polynomial. */
#include "archive.h"
#include <linux/errno.h>
#include <linux/limits.h>
#include <linux/stat.h>

/** @brief Compare exactly a known wire-field extent without reading its terminator.
 * @param left Readable length bytes. @param right Readable length bytes.
 * @param length Exact compared bytes. @return True for equality. No locks,
 * allocation, callback or pointer retention; both operands remain caller-owned.
 */
static bool archive_equal(const uint8_t *left,const char *right,size_t length)
{
    for(size_t i=0;i<length;++i)if(left[i]!=(uint8_t)right[i])return false;
    return true;
}

/** @brief Decode one complete eight-byte unsigned ASCII hexadecimal field.
 * @param text Readable eight-byte wire value, no NUL required.
 * @param out Required scalar output, valid only when true is returned.
 * @return False for any nonhex byte; no partial output, arithmetic overflow,
 * allocation, callback or ownership transfer. Upper/lowercase are equivalent.
 */
static bool archive_hex(const uint8_t *text,uint32_t *out)
{
    uint32_t value=0;
    for(unsigned i=0;i<8;++i) {
        uint8_t digit=text[i];
        if(digit>='0' && digit<='9')digit-='0';
        else if(digit>='a' && digit<='f')digit=digit-'a'+10;
        else if(digit>='A' && digit<='F')digit=digit-'A'+10;
        else return false;
        value=(value<<4)|digit;
    }
    *out=value;return true;
}

/** @brief Recognize only standard CPIO/Linux inode types and their data rules.
 * @param mode Full Linux inode type and permission word.
 * @param size Exact wire data bytes. @return True for a supported valid type;
 * symlinks require data and nonregular/nonsymlink nodes require no data.
 * Pure metadata validation, no path resolution, allocation or callback.
 */
static bool archive_type_valid(uint32_t mode,uint32_t size)
{
    uint32_t type=mode&LINUX_S_IFMT;
    if(type==LINUX_S_IFREG)return true;
    if(type==LINUX_S_IFLNK)return size!=0;
    return !size && (type==LINUX_S_IFDIR || type==LINUX_S_IFCHR ||
        type==LINUX_S_IFBLK || type==LINUX_S_IFIFO || type==LINUX_S_IFSOCK);
}

#define CPIO_HEADER_SIZE 110u

/** @brief Decode fixed newc metadata after all 110 header bytes are present. */
static int parse_header(struct initramfs_parser *parser)
{
    const uint8_t *bytes = parser->field;
    parser->crc = archive_equal(bytes, "070702", 6);
    if (!parser->crc && !archive_equal(bytes, "070701", 6)) return -ENOEXEC;
    uint32_t field[13];
    for (unsigned i = 0; i < 13; ++i)
        if (!archive_hex(bytes + 6 + i * 8, &field[i])) return -ENOEXEC;
    uint32_t names = field[11];
    if (!names || names > LINUX_PATH_MAX || (!parser->crc && field[12]))
        return -ENOEXEC;
    parser->entry = (struct initramfs_entry){
        .name = (const char *)parser->field,
        .size = field[6], .inode = field[0], .mode = field[1],
        .uid = field[2], .gid = field[3], .links = field[4], .mtime = field[5],
        .device_major = field[7], .device_minor = field[8],
        .rdevice_major = field[9], .rdevice_minor = field[10],
    };
    parser->names = names;
    parser->name_extent = ((CPIO_HEADER_SIZE + names + 3) & ~3u) - CPIO_HEADER_SIZE;
    parser->expected_sum = field[12];
    parser->data_sum = 0;
    parser->used = 0;
    parser->state = INITRAMFS_NAME;
    return 0;
}

/** @brief Validate a newc name, including dracut's optional NUL padding. */
static int parse_name(struct initramfs_parser *parser)
{
    uint32_t length = 0;
    while (length < parser->names && parser->field[length]) ++length;
    if (length == parser->names) return -ENOEXEC;
    for (uint32_t i = length + 1; i < parser->names; ++i)
        if (parser->field[i]) return -ENOEXEC;
    parser->entry.name_length = length;
    parser->trailer = length == 10 && archive_equal(parser->field, "TRAILER!!!", 10);
    if (parser->trailer ? parser->entry.size != 0 :
        !archive_type_valid(parser->entry.mode, parser->entry.size)) return -ENOEXEC;
    parser->used = 0;
    parser->state = INITRAMFS_BODY;
    if (!parser->visitor || !parser->visitor->start) return 0;
    return parser->visitor->start(parser->context, parser->trailer ? NULL : &parser->entry);
}

int initramfs_feed(struct initramfs_parser *parser, const uint8_t *input,
                   size_t *length, bool outer)
{
    size_t size = *length, position = 0;
    while (position < size ||
           (parser->state == INITRAMFS_BODY && parser->used == parser->entry.size)) {
        if (parser->state == INITRAMFS_PADDING) {
            if (!input[position]) {
                if (parser->padding) --parser->padding;
                ++position;
                continue;
            }
            if (parser->padding) return -ENOEXEC;
            if (input[position] != '0') {
                if (!outer) return -ENOEXEC;
                parser->alignment = (parser->alignment + position) & 3u;
                *length = position;
                return 1;
            }
            if ((parser->alignment + position) & 3u) return -ENOEXEC;
            parser->state = INITRAMFS_HEADER;
        }

        if (parser->state == INITRAMFS_HEADER || parser->state == INITRAMFS_NAME) {
            bool header = parser->state == INITRAMFS_HEADER;
            uint32_t take = (header ? CPIO_HEADER_SIZE : parser->name_extent) - parser->used;
            if (take > size - position) take = size - position;
            __builtin_memcpy(parser->field + parser->used, input + position, take);
            parser->used += take;
            position += take;
            if (parser->used != (header ? CPIO_HEADER_SIZE : parser->name_extent)) break;
            int rc = header ? parse_header(parser) : parse_name(parser);
            if (rc) return rc < 0 ? rc : -EINVAL;
            continue;
        }

        uint32_t take = parser->entry.size - parser->used;
        if (take > size - position) take = size - position;
        if (take) {
            if (parser->crc)
                for (uint32_t i = 0; i < take; ++i) parser->data_sum += input[position + i];
            if (parser->visitor && parser->visitor->data) {
                int rc = parser->visitor->data(parser->context, parser->used, input + position, take);
                if (rc) return rc < 0 ? rc : -EINVAL;
            }
            parser->used += take;
            position += take;
        }
        if (parser->used == parser->entry.size) {
            if (parser->crc && parser->data_sum != parser->expected_sum) return -EBADMSG;
            if (!parser->trailer && parser->visitor && parser->visitor->end) {
                int rc = parser->visitor->end(parser->context, &parser->entry);
                if (rc) return rc < 0 ? rc : -EINVAL;
            }
            parser->padding = (0u - parser->entry.size) & 3u;
            parser->used = 0;
            parser->state = INITRAMFS_PADDING;
        }
    }
    parser->alignment = (parser->alignment + position) & 3u;
    *length = position;
    return 0;
}
