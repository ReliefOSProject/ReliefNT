/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"

/** @brief Rotate one ChaCha word by a fixed quarter-round displacement. */
static uint32_t rol32(uint32_t word, unsigned int count)
{
    return (word << count) | (word >> (32u - count));
}

/** @brief Apply the ChaCha quarter round from RFC 8439, section 2.1. */
static void quarter_round(uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d)
{
    *a += *b; *d = rol32(*d ^ *a, 16);
    *c += *d; *b = rol32(*b ^ *c, 12);
    *a += *b; *d = rol32(*d ^ *a, 8);
    *c += *d; *b = rol32(*b ^ *c, 7);
}

void random_chacha_block(const uint8_t key[32], uint64_t counter, uint8_t output[64])
{
    uint32_t state[16] = {0x61707865u, 0x3320646eu, 0x79622d32u, 0x6b206574u};
    uint32_t work[16];

    for (unsigned int i = 0; i < 8; ++i) {
        const uint8_t *word = key + i * 4;
        state[4 + i] = (uint32_t)word[0] | (uint32_t)word[1] << 8 |
            (uint32_t)word[2] << 16 | (uint32_t)word[3] << 24;
    }
    state[12] = (uint32_t)counter;
    state[13] = (uint32_t)(counter >> 32);
    __builtin_memcpy(work, state, sizeof(work));

    for (unsigned int round = 0; round < 10; ++round) {
        quarter_round(&work[0], &work[4], &work[8], &work[12]);
        quarter_round(&work[1], &work[5], &work[9], &work[13]);
        quarter_round(&work[2], &work[6], &work[10], &work[14]);
        quarter_round(&work[3], &work[7], &work[11], &work[15]);
        quarter_round(&work[0], &work[5], &work[10], &work[15]);
        quarter_round(&work[1], &work[6], &work[11], &work[12]);
        quarter_round(&work[2], &work[7], &work[8], &work[13]);
        quarter_round(&work[3], &work[4], &work[9], &work[14]);
    }

    for (unsigned int i = 0; i < 16; ++i) {
        uint32_t word = state[i] + work[i];
        for (unsigned int byte = 0; byte < 4; ++byte)
            output[i * 4 + byte] = (uint8_t)(word >> (byte * 8));
    }
    random_memzero(work, sizeof(work));
    random_memzero(state, sizeof(state));
}
