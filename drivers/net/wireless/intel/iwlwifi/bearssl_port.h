/* SPDX-License-Identifier: MIT */
/* Minimal freestanding declarations for the pinned BearSSL 0.6 AES subset.
 * Upstream copyright and terms are retained in LICENSE.bearssl and each file.
 */
#ifndef RELIEFNT_IWL9000_BEARSSL_PORT_H
#define RELIEFNT_IWL9000_BEARSSL_PORT_H

#include "bearssl_block.h"

/** @brief Erase an upstream temporary key schedule with observable stores.
 * @param storage Required writable bytes. @param size Byte count.
 */
static inline void bearssl_port_clear(void *storage, size_t size)
{
    volatile unsigned char *bytes = storage;
    for (size_t i = 0; i < size; ++i) bytes[i] = 0;
}

/** @brief Decode four unaligned little-endian bytes for BearSSL.
 * @param source Four readable bytes. @return Host-order word.
 */
static inline uint32_t br_dec32le(const void *source)
{
    const unsigned char *bytes = source;
    return (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 |
           (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
}

/** @brief Encode a BearSSL word without alignment assumptions.
 * @param destination Four writable bytes. @param value Host-order word.
 */
static inline void br_enc32le(void *destination, uint32_t value)
{
    unsigned char *bytes = destination;
    for (unsigned i = 0; i < 4; ++i) bytes[i] = (unsigned char)(value >> (i * 8));
}

/** @brief Apply the upstream constant-time bitsliced AES substitution.
 * @param words Eight mutable bitslice words.
 */
void br_aes_ct_bitslice_Sbox(uint32_t *words);

/** @brief Change between the upstream word and bitslice representations.
 * @param words Eight mutable words.
 */
void br_aes_ct_ortho(uint32_t *words);

/** @brief Generate upstream compressed AES encryption round keys.
 * @param schedule Required 60-word output. @param key AES key bytes.
 * @param size Key length. @return AES round count, zero for an invalid size.
 */
unsigned br_aes_ct_keysched(uint32_t *schedule, const void *key, size_t size);

/** @brief Expand compressed upstream keys into the bitslice round schedule.
 * @param expanded Required 120-word output. @param rounds Valid AES round count.
 * @param compressed Previously generated compressed schedule.
 */
void br_aes_ct_skey_expand(uint32_t *expanded, unsigned rounds, const uint32_t *compressed);

/** @brief Encrypt two bitsliced blocks with the upstream constant-time core.
 * @param rounds Valid AES round count. @param schedule Expanded round keys.
 * @param words Eight mutable bitslice words.
 */
void br_aes_ct_bitslice_encrypt(unsigned rounds, const uint32_t *schedule, uint32_t *words);

#endif
