/* SPDX-License-Identifier: Zlib */
#ifndef RELIEFNT_INFLATE_H
#define RELIEFNT_INFLATE_H

#include <stddef.h>
#include <stdint.h>

#define INFLATE_WINDOW_SIZE 32768u

typedef int (*inflate_sink)(void *context, const uint8_t *bytes, size_t length);

/** @brief Decode one raw RFC 1951 stream with a caller-provided history window. */
int inflate_stream(const uint8_t *bytes, size_t size, uint8_t *window,
                   inflate_sink sink, void *context, size_t *consumed);

/** @brief Decode one complete RFC 1950 stream into bounded caller memory. */
int zlib_inflate(const uint8_t *bytes, size_t size, uint8_t *output,
                 size_t capacity, uint32_t *length);

#endif
