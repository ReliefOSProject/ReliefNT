/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_RANDOM_SHA3_H
#define RELIEFNT_RANDOM_SHA3_H

#include <reliefnt/types.h>

#define SHA3_256_BYTES 32u

struct sha3_256 {
    uint64_t lanes[25];
    unsigned int offset;
};

/** @brief Add bytes to a zero-initialized SHA3-256 sponge. */
void sha3_256_update(struct sha3_256 *hash, const void *data, size_t length);
/** @brief Finalize a SHA3-256 sponge and erase the consumed state. */
void sha3_256_final(struct sha3_256 *hash, uint8_t output[SHA3_256_BYTES]);
/** @brief Erase sensitive data without allowing the compiler to elide the stores. */
void random_memzero(void *data, size_t length);

#endif
