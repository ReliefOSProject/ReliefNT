/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/heap.h>
#include "jitterentropy.h"
#include "internal.h"

/** @brief Allocate zeroed working memory for a private collector. */
void *jent_kvzalloc(unsigned int length)
{
    return kernel_malloc(length);
}

/** @brief Erase the collector's working memory before freeing it. */
void jent_kvzfree(void *memory, unsigned int length)
{
    if (memory) random_memzero(memory, length);
    kernel_free(memory);
}

/** @brief Measure CPU execution with a serialized timestamp counter. */
void jent_get_nstime(unsigned long long *out)
{
    uint32_t low, high;
    __asm__ volatile("lfence; rdtsc; lfence" : "=a"(low), "=d"(high) :: "memory");
    *out = (unsigned long long)high << 32 | low;
}

/** @brief Run the collector's timing workload and condition nonstuck samples.
 * Only the measured, nonstuck timing delta enters the entropy pool.
 */
int jent_hash_time(void *pool, unsigned long long time, unsigned char *additional,
                   unsigned int length, unsigned long long rounds, unsigned int stuck)
{
    uint8_t work[SHA3_256_BYTES] = {0};

    while (rounds--) {
        struct sha3_256 hash = {0};
        sha3_256_update(&hash, work, sizeof(work));
        sha3_256_update(&hash, additional, length);
        sha3_256_final(&hash, work);
    }
    __asm__ volatile("" : : "m"(work) : "memory");
    random_memzero(work, sizeof(work));
    if (!stuck) sha3_256_update(pool, &time, sizeof(time));
    return 0;
}

/** @brief Extract the conditioned digest and feed it into the next pool. */
int jent_read_random_block(void *pool, unsigned char *output, unsigned int length)
{
    uint8_t digest[SHA3_256_BYTES];
    sha3_256_final(pool, digest);
    sha3_256_update(pool, digest, sizeof(digest));
    __builtin_memcpy(output, digest, length);
    random_memzero(digest, sizeof(digest));
    return 0;
}

/** @brief Run startup tests and obtain one health-checked SHA3-256 seed. */
bool random_jitter_seed(uint8_t seed[SHA3_256_BYTES])
{
    struct sha3_256 pool = {0};
    struct rand_data *collector = jent_entropy_collector_alloc(3, 0, &pool);
    if (!collector) return false;

    int status = jent_entropy_init(0, 0, NULL, collector);
    if (!status) status = jent_read_entropy(collector, seed, SHA3_256_BYTES);
    jent_entropy_collector_free(collector);
    random_memzero(&pool, sizeof(pool));
    return status == 0;
}
