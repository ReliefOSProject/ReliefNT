/* SPDX-License-Identifier: Apache-2.0 */
#include "archive.h"
#include <reliefnt/heap.h>
#include <linux/errno.h>

#ifdef CONFIG_RD_GZIP
#include "../../lib/decompress/inflate.h"
#endif
#ifdef CONFIG_RD_ZSTD
#define ZSTD_STATIC_LINKING_ONLY
#include "../../lib/decompress/zstd/zstd.h"
#endif

static uint32_t get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

#if defined(CONFIG_RD_GZIP) || defined(CONFIG_RD_ZSTD)
/** @brief Deliver decoded bytes without allowing nested compression. */
static int decoded_data(struct initramfs_parser *parser, const uint8_t *bytes, size_t size)
{
    return initramfs_feed(parser, bytes, &size, false);
}
#endif

#ifdef CONFIG_RD_GZIP
struct gzip_stream {
    struct initramfs_parser *parser;
    uint32_t crc, size, table[256];
};

static uint32_t gzip_crc(const struct gzip_stream *stream, uint32_t crc,
                         const uint8_t *bytes, size_t size)
{
    for (size_t i = 0; i < size; ++i)
        crc = stream->table[(crc ^ bytes[i]) & 255] ^ (crc >> 8);
    return crc;
}

static int gzip_output(void *context, const uint8_t *bytes, size_t size)
{
    struct gzip_stream *stream = context;
    stream->crc = gzip_crc(stream, stream->crc, bytes, size);
    stream->size += size;
    return decoded_data(stream->parser, bytes, size);
}

/** @brief Decode an RFC 1952 member and verify header CRC, data CRC and ISIZE. */
static int decode_gzip(struct initramfs_parser *parser, const uint8_t *bytes, size_t size,
                       size_t *consumed)
{
    if (size < 18 || bytes[2] != 8 || (bytes[3] & 0xe0)) return -ENOEXEC;
    unsigned flags = bytes[3];
    size_t position = 10;
    if (flags & 4u) {
        size_t extra = (size_t)bytes[position] | (size_t)bytes[position + 1] << 8;
        position += 2;
        if (extra > size - position) return -ENOEXEC;
        position += extra;
    }
    for (unsigned bit = 8; bit <= 16; bit <<= 1) {
        if (!(flags & bit)) continue;
        while (position < size && bytes[position]) ++position;
        if (position == size) return -ENOEXEC;
        ++position;
    }
    if (size - position < ((flags & 2u) ? 10u : 8u)) return -ENOEXEC;

    struct gzip_stream stream = {.parser = parser, .crc = UINT32_MAX};
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t crc = i;
        for (unsigned j = 0; j < 8; ++j)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320u : 0);
        stream.table[i] = crc;
    }
    if (flags & 2u) {
        uint16_t expected = (uint16_t)bytes[position] | (uint16_t)bytes[position + 1] << 8;
        uint16_t crc = ~gzip_crc(&stream, UINT32_MAX, bytes, position);
        if (crc != expected) return -EBADMSG;
        position += 2;
    }

    uint8_t *window = kernel_malloc(INFLATE_WINDOW_SIZE);
    if (!window) return -ENOMEM;
    size_t deflate_size;
    int rc = inflate_stream(bytes + position, size - position - 8, window,
                             gzip_output, &stream, &deflate_size);
    kernel_free(window);
    if (rc) return rc;
    position += deflate_size;
    if (get_u32(bytes + position) != ~stream.crc ||
        get_u32(bytes + position + 4) != stream.size) return -EBADMSG;
    *consumed = position + 8;
    return 0;
}
#endif

#ifdef CONFIG_RD_ZSTD
/** @brief Decode exactly one Zstandard frame without buffering its archive. */
static int decode_zstd(struct initramfs_parser *parser, const uint8_t *bytes, size_t size,
                       size_t *consumed)
{
    ZSTD_DCtx *stream = ZSTD_createDCtx();
    if (!stream) return -ENOMEM;
    size_t chunk_size = ZSTD_DStreamOutSize();
    uint8_t *chunk = kernel_malloc(chunk_size);
    if (!chunk) {
        ZSTD_freeDCtx(stream);
        return -ENOMEM;
    }
    size_t remaining = ZSTD_DCtx_setParameter(stream, ZSTD_d_windowLogMax, ZSTD_WINDOWLOG_MAX);
    ZSTD_inBuffer input = {bytes, size, 0};
    int rc = 0;
    if (!ZSTD_isError(remaining)) {
        do {
            size_t previous = input.pos;
            ZSTD_outBuffer output = {chunk, chunk_size, 0};
            remaining = ZSTD_decompressStream(stream, &output, &input);
            if (ZSTD_isError(remaining)) break;
            rc = decoded_data(parser, chunk, output.pos);
            if (!rc && remaining && !output.pos && input.pos == previous) rc = -ENOEXEC;
        } while (!rc && remaining);
    }
    if (ZSTD_isError(remaining))
        rc = ZSTD_getErrorCode(remaining) == ZSTD_error_memory_allocation ? -ENOMEM : -EBADMSG;
    if (!rc) *consumed = input.pos;
    kernel_free(chunk);
    ZSTD_freeDCtx(stream);
    return rc;
}
#endif

/** @brief Dispatch one compressed member, leaving the following archive bytes. */
static int decode_member(struct initramfs_parser *parser, const uint8_t *bytes,
                         size_t size, size_t *consumed)
{
    if (size >= 2 && bytes[0] == 0x1f && bytes[1] == 0x8b) {
#ifdef CONFIG_RD_GZIP
        return decode_gzip(parser, bytes, size, consumed);
#else
        return -EOPNOTSUPP;
#endif
    }
    if (size >= 4) {
        uint32_t magic = get_u32(bytes);
        if (magic == 0xfd2fb528u || (magic & 0xfffffff0u) == 0x184d2a50u) {
#ifdef CONFIG_RD_ZSTD
            return decode_zstd(parser, bytes, size, consumed);
#else
            return -EOPNOTSUPP;
#endif
        }
    }
    (void)parser;
    (void)consumed;
    return -ENOEXEC;
}

int initramfs_decode(const void *image, size_t length,
                     const struct initramfs_visitor *visitor, void *context)
{
    if (!image && length) return -EINVAL;
    struct initramfs_parser *parser = kernel_malloc(sizeof(*parser));
    if (!parser) return -ENOMEM;
    *parser = (struct initramfs_parser){.visitor = visitor, .context = context};
    const uint8_t *input = image;
    int rc = 0;
    while (length) {
        size_t consumed = length;
        rc = initramfs_feed(parser, input, &consumed, true);
        if (rc <= 0) break;
        input += consumed;
        length -= consumed;
        unsigned alignment = parser->alignment;
        parser->alignment = 0;
        rc = decode_member(parser, input, length, &consumed);
        if (rc) break;
        if (parser->state != INITRAMFS_PADDING || parser->padding) {
            rc = -ENOEXEC;
            break;
        }
        parser->alignment = (alignment + consumed) & 3u;
        input += consumed;
        length -= consumed;
    }
    if (!rc && parser->state != INITRAMFS_PADDING) rc = -ENOEXEC;
    kernel_free(parser);
    return rc;
}
