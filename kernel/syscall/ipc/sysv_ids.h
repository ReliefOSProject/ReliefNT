/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_SYSV_IDS_H
#define RELIEFNT_SYSV_IDS_H

#include <reliefnt/heap.h>
#include <linux/errno.h>

#define IPC_ID_BITS 15u
#define IPC_ID_SLOTS (1u << IPC_ID_BITS)
#define IPC_ID_MASK (IPC_ID_SLOTS - 1)
#define IPC_CHUNK_BITS 8u
#define IPC_CHUNK_SLOTS (1u << IPC_CHUNK_BITS)

struct ipc_id_chunk {
    unsigned count;
    void *objects[IPC_CHUNK_SLOTS];
};

struct ipc_id_table {
    struct ipc_id_chunk *chunks[IPC_ID_SLOTS / IPC_CHUNK_SLOTS];
    uint32_t count, cursor, sequence;
};

struct sysv_msg_state {
    struct ipc_id_table ids;
    uint64_t bytes, messages;
};

struct sysv_sem_state {
    struct ipc_id_table ids;
    uint32_t semaphores;
};

struct sysv_shm_state {
    struct ipc_id_table ids;
    uint64_t pages;
};

/** @brief Borrow the object in a validated IPC index. Execution ownership required. */
static inline void *ipc_id_get(const struct ipc_id_table *table, uint32_t index)
{
    const struct ipc_id_chunk *chunk = table->chunks[index >> IPC_CHUNK_BITS];
    return chunk ? chunk->objects[index & (IPC_CHUNK_SLOTS - 1)] : NULL;
}

/** @brief Return the next live object and advance the cursor past its index. */
static inline void *ipc_id_next(const struct ipc_id_table *table, uint32_t *cursor)
{
    while (*cursor < IPC_ID_SLOTS) {
        uint32_t index = *cursor;
        if (!table->chunks[index >> IPC_CHUNK_BITS]) {
            *cursor = ((index >> IPC_CHUNK_BITS) + 1) << IPC_CHUNK_BITS;
            continue;
        }
        ++*cursor;
        void *object = ipc_id_get(table, index);
        if (object) return object;
    }
    return NULL;
}

/** @brief Allocate a generation-bearing ID and publish its object together. */
static inline int32_t ipc_id_add(struct ipc_id_table *table, void *object)
{
    if (table->count >= IPC_ID_SLOTS) return -LINUX_ENOSPC;
    uint32_t limit = table->count * 3 / 2;
    if (limit < 64) limit = 64;
    if (limit > IPC_ID_SLOTS) limit = IPC_ID_SLOTS;
    uint32_t index = table->cursor < limit ? table->cursor : 0;
    while (ipc_id_get(table, index)) {
        if (++index == limit) index = 0;
    }
    struct ipc_id_chunk **chunk = &table->chunks[index >> IPC_CHUNK_BITS];
    if (!*chunk) {
        *chunk = kernel_malloc(sizeof(**chunk));
        if (!*chunk) return -LINUX_ENOMEM;
        **chunk = (struct ipc_id_chunk){0};
    }
    if (index < table->cursor && ++table->sequence >= (INT32_MAX >> IPC_ID_BITS))
        table->sequence = 0;
    table->cursor = index + 1;
    (*chunk)->objects[index & (IPC_CHUNK_SLOTS - 1)] = object;
    ++(*chunk)->count;
    ++table->count;
    return (int32_t)((table->sequence << IPC_ID_BITS) | index);
}

/** @brief Remove an occupied IPC index and reclaim an empty chunk. */
static inline void ipc_id_remove(struct ipc_id_table *table, uint32_t index)
{
    struct ipc_id_chunk **chunk = &table->chunks[index >> IPC_CHUNK_BITS];
    (*chunk)->objects[index & (IPC_CHUNK_SLOTS - 1)] = NULL;
    if (!--(*chunk)->count) {
        kernel_free(*chunk);
        *chunk = NULL;
    }
    --table->count;
}

/** @brief Return the largest occupied index, or zero for an empty table. */
static inline int ipc_id_max(const struct ipc_id_table *table)
{
    uint32_t limit = IPC_ID_SLOTS;
    while (limit) {
        uint32_t index = limit - 1;
        if (!table->chunks[index >> IPC_CHUNK_BITS])
            limit = index & ~(IPC_CHUNK_SLOTS - 1);
        else if (ipc_id_get(table, index)) return (int)index;
        else --limit;
    }
    return 0;
}

void sysv_msg_namespace_clear(struct sysv_msg_state *state);
void sysv_sem_namespace_clear(struct sysv_sem_state *state);
void sysv_shm_namespace_clear(struct sysv_shm_state *state);

#endif
