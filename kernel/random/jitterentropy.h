/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_JITTERENTROPY_H
#define RELIEFNT_JITTERENTROPY_H

#define CONFIG_CRYPTO_JITTERENTROPY_MEMORY_BLOCKS 64
#define CONFIG_CRYPTO_JITTERENTROPY_MEMORY_BLOCKSIZE 32

struct rand_data;

void *jent_kvzalloc(unsigned int length);
void jent_kvzfree(void *memory, unsigned int length);
void jent_get_nstime(unsigned long long *out);
int jent_hash_time(void *pool, unsigned long long time, unsigned char *additional,
                   unsigned int length, unsigned long long rounds, unsigned int stuck);
int jent_read_random_block(void *pool, unsigned char *output, unsigned int length);

struct rand_data *jent_entropy_collector_alloc(unsigned int osr, unsigned int flags, void *pool);
void jent_entropy_collector_free(struct rand_data *collector);
int jent_entropy_init(unsigned int osr, unsigned int flags, void *pool, struct rand_data *collector);
int jent_read_entropy(struct rand_data *collector, unsigned char *output, unsigned int length);

#endif
