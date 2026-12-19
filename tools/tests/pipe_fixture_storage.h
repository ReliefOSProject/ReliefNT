/* SPDX-License-Identifier: Apache-2.0 */
/* Included after the real pipe implementation by its static host fixtures. */
#define PIPE_FIXTURE_STORAGE_BYTES (sizeof(struct pipe_storage) + TASK_PIPE_CAP + \
    TASK_PIPE_CAP / TASK_PIPE_PAGE * sizeof(struct task_pipe_page))

/** @brief Reset a fixture-owned page pool without allocating under the data lock.
 * @param pipe Unpublished fixture pipe. @param memory Aligned static pool storage.
 * @param buffers Static array of TASK_PIPE_CAP / TASK_PIPE_PAGE slots.
 */
static void pipe_fixture_storage_init(struct task_pipe *pipe, void *memory,
                                       struct pipe_buffer *buffers)
{
    struct pipe_storage *storage = memory;
    memset(memory, 0, PIPE_FIXTURE_STORAGE_BYTES);
    storage->references = 1;
    storage->pages = TASK_PIPE_CAP / TASK_PIPE_PAGE;
    for (uint32_t i = 0; i < storage->pages; ++i) {
        storage->page[i].storage = storage;
        storage->page[i].bytes = (uint8_t *)&storage->page[storage->pages] + i * TASK_PIPE_PAGE;
    }
    pipe->storage = storage;
    pipe->buffers = buffers;
    pipe->capacity = TASK_PIPE_CAP;
}
