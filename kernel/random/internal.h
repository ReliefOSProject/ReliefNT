/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_RANDOM_INTERNAL_H
#define RELIEFNT_RANDOM_INTERNAL_H

#include "sha3.h"

/** @brief Generate one SHA3-256 seed with CPU timing jitter and health tests. */
bool random_jitter_seed(uint8_t seed[SHA3_256_BYTES]);

/** @brief Generate one ChaCha20 block using the 64-bit counter, with nonce zero. */
void random_chacha_block(const uint8_t key[32], uint64_t counter, uint8_t output[64]);

#endif
