/* SPDX-License-Identifier: Apache-2.0 */
#include "sha3.h"

#define SHA3_256_RATE 136u

static const uint64_t round_constants[24] = {
    0x0000000000000001ULL, 0x0000000000008082ULL, 0x800000000000808aULL,
    0x8000000080008000ULL, 0x000000000000808bULL, 0x0000000080000001ULL,
    0x8000000080008081ULL, 0x8000000000008009ULL, 0x000000000000008aULL,
    0x0000000000000088ULL, 0x0000000080008009ULL, 0x000000008000000aULL,
    0x000000008000808bULL, 0x800000000000008bULL, 0x8000000000008089ULL,
    0x8000000000008003ULL, 0x8000000000008002ULL, 0x8000000000000080ULL,
    0x000000000000800aULL, 0x800000008000000aULL, 0x8000000080008081ULL,
    0x8000000000008080ULL, 0x0000000080000001ULL, 0x8000000080008008ULL,
};

static const uint8_t rotations[25] = {
     0,  1, 62, 28, 27,
    36, 44,  6, 55, 20,
     3, 10, 43, 25, 39,
    41, 45, 15, 21,  8,
    18,  2, 61, 56, 14,
};

/** @brief Rotate a Keccak lane by the given displacement. */
static uint64_t rol64(uint64_t lane, unsigned int count)
{
    return (lane << count) | (lane >> ((64u - count) & 63u));
}

void random_memzero(void *data, size_t length)
{
    volatile uint8_t *p = data;
    while (length--) *p++ = 0;
}

/** @brief Apply Keccak-f[1600] as specified by FIPS 202, sections 3.2–3.4. */
static void permute(uint64_t lanes[25])
{
    uint64_t columns[5], row[25];

    for (unsigned int round = 0; round < 24; ++round) {
        for (unsigned int x = 0; x < 5; ++x)
            columns[x] = lanes[x] ^ lanes[x + 5] ^ lanes[x + 10] ^ lanes[x + 15] ^ lanes[x + 20];

        for (unsigned int x = 0; x < 5; ++x) {
            uint64_t theta = columns[(x + 4) % 5] ^ rol64(columns[(x + 1) % 5], 1);
            for (unsigned int y = 0; y < 5; ++y) {
                unsigned int source = x + 5 * y;
                unsigned int destination = y + 5 * ((2 * x + 3 * y) % 5);
                row[destination] = rol64(lanes[source] ^ theta, rotations[source]);
            }
        }

        for (unsigned int y = 0; y < 25; y += 5)
            for (unsigned int x = 0; x < 5; ++x)
                lanes[y + x] = row[y + x] ^ (~row[y + (x + 1) % 5] & row[y + (x + 2) % 5]);

        lanes[0] ^= round_constants[round];
    }

    random_memzero(columns, sizeof(columns));
    random_memzero(row, sizeof(row));
}

void sha3_256_update(struct sha3_256 *hash, const void *data, size_t length)
{
    const uint8_t *bytes = data;

    while (length--) {
        unsigned int index = hash->offset++;
        hash->lanes[index / 8] ^= (uint64_t)*bytes++ << ((index % 8) * 8);
        if (hash->offset == SHA3_256_RATE) {
            permute(hash->lanes);
            hash->offset = 0;
        }
    }
}

void sha3_256_final(struct sha3_256 *hash, uint8_t output[SHA3_256_BYTES])
{
    unsigned int index = hash->offset;
    hash->lanes[index / 8] ^= UINT64_C(6) << ((index % 8) * 8);
    hash->lanes[SHA3_256_RATE / 8 - 1] ^= UINT64_C(1) << 63;
    permute(hash->lanes);
    for (index = 0; index < SHA3_256_BYTES; ++index)
        output[index] = (uint8_t)(hash->lanes[index / 8] >> ((index % 8) * 8));
    random_memzero(hash, sizeof(*hash));
}
