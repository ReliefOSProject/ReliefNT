/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_PIPE_H
#define RELIEFNT_PIPE_H

#include <stdint.h>
#include <stdbool.h>

struct task;
struct task_file;
struct task_pipe_page;
struct iovec;

/** @brief Own one writable kernel page for a pipe producer under execution ownership.
 * @param file Retained pipe endpoint whose preallocated pages may be reused.
 * @return Stable owned page or NULL on allocation failure. No pipe data is published.
 */
struct task_pipe_page *task_pipe_page_alloc(struct task_file *file);
/** @brief Retain an original readable user frame across unmap, fork and pipe sharing.
 * @param task Execution-owned user task with the page already swap-prepared.
 * @param address Page-aligned user address.
 * @param error Required negative errno output on failure.
 * @return Owned stable page or NULL. The embedded pin stays at a fixed address.
 */
struct task_pipe_page *task_pipe_page_pin(struct task *task, uint64_t address, int *error);
/** @brief Borrow the direct mapping of a retained page.
 * @param page Live owned page. @return Read/write bytes while the reference is held.
 */
void *task_pipe_page_bytes(struct task_pipe_page *page);
/** @brief Drop one page reference under exclusive execution ownership.
 * @param page Owned page, nullable. Final release drops user-frame pins and frees backing.
 */
void task_pipe_page_put(struct task_pipe_page *page);
/** @brief Reserve pipe consumption or production across a provider wait.
 * @param file Retained endpoint with the appropriate access mode.
 * @param writing True to reserve free page slots, false to reserve readable data.
 * @param nonblocking Make data/space waits return EAGAIN. Reservation conflicts still wait.
 * @return Readable bytes or free-slot bytes, zero for read EOF, errno, or BLOCKED.
 * Requires execution ownership. Registers an interruptible waiter atomically with the check.
 */
int task_pipe_reserve(struct task_file *file, bool writing, bool nonblocking);
/** @brief Release a reservation and wake operations waiting for its owner.
 * @param file Retained endpoint, nullable. @param writing Reservation direction.
 * @param owner Original task ID, including cancellation of a different task.
 * Requires exclusive execution ownership and only retires the specified reservation.
 */
void task_pipe_unreserve(struct task_file *file, bool writing, uint32_t owner);
/** @brief Borrow the first readable page slice while holding its consumption reservation.
 * @param file Retained reserved read endpoint. @param bytes Required borrowed mapping output.
 * @return Contiguous byte count, or zero for an empty pipe. No data is consumed.
 */
uint32_t task_pipe_peek(struct task_file *file, const void **bytes);
/** @brief Borrow several reserved page slices as a single bounded socket message.
 * @param file Retained read endpoint with this task's consumption reservation.
 * @param vectors Required writable array of slots entries.
 * @param slots Maximum occupied slices to describe. @param length Maximum bytes.
 * @return Described byte count. Entries covering those bytes remain valid until
 * consumption or reservation release. Requires exclusive execution ownership.
 */
uint32_t task_pipe_peek_vectors(struct task_file *file, struct iovec *vectors,
                                uint32_t slots, uint32_t length);
/** @brief Consume only bytes accepted by the destination and wake eligible writers.
 * @param file Retained reserved read endpoint. @param count Accepted bytes from the peeked slices.
 * Requires exclusive execution ownership. Final page releases may unregister pins.
 */
void task_pipe_consume(struct task_file *file, uint32_t count);
/** @brief Publish a page slice into an already reserved free pipe slot.
 * @param file Retained reserved write endpoint. @param page Owned page reference.
 * @param offset First byte within the page. @param length Nonzero bounded slice length.
 * @return Accepted length or negative errno. Success transfers the page reference to the pipe.
 * Failure retains caller ownership. Missing readers also receive SIGPIPE.
 */
int task_pipe_append(struct task_file *file, struct task_pipe_page *page,
                     uint32_t offset, uint32_t length);
/** @brief Move or share page slices between distinct pipes without copying their bytes.
 * @param input Retained readable endpoint. @param output Retained writable endpoint.
 * @param length Positive bounded requested byte count. @param nonblocking Data/space wait policy.
 * @param duplicate True for tee, false to consume the source as in splice.
 * @return Accepted bytes, EOF, errno or BLOCKED. Execution ownership orders both pipes.
 * Waits acquire neither reservation, preventing cross-pipe reservation cycles.
 */
int task_pipe_link(struct task_file *input, struct task_file *output, uint32_t length,
                   bool nonblocking, bool duplicate);

#endif
