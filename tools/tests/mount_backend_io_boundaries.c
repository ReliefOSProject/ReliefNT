/* SPDX-License-Identifier: Apache-2.0 */
/** @file
 * @brief Trap unrelated provider calls from the mount backend's FD tests.
 * The namespace handle has no data plane. Its front ends must answer before
 * reaching socket/terminal providers or user page aliases. The cgroup
 * control test is the only caller with a modeled staged-write input page.
 */
#include "../../kernel/syscall/internal.h"
#include <reliefnt/paging.h>
#include <reliefnt/pipe.h>
#include <reliefnt/serial.h>
#include <assert.h>
#include <stdlib.h>

#define UNREACHED(type, name, args) type name args { abort(); }
UNREACHED(int64_t, syscall_socket_dispatch,
          (uint64_t n, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f))
UNREACHED(int, task_pipe_read, (struct task_file *f, void *b, uint32_t n))
UNREACHED(int, task_pipe_write, (struct task_file *f, const void *b, uint32_t n))
/* Page-transfer paths belong to the production pipe fixture and native probe.
 * These mount tests reject unrelated calls before touching pipe/socket data. */
UNREACHED(struct task_pipe_page *, task_pipe_page_alloc, (struct task_file *f))
UNREACHED(struct task_pipe_page *, task_pipe_page_pin, (struct task *t, uint64_t a, int *e))
UNREACHED(void *, task_pipe_page_bytes, (struct task_pipe_page *p))
UNREACHED(void, task_pipe_page_put, (struct task_pipe_page *p))
UNREACHED(int, task_pipe_reserve, (struct task_file *f, bool w, bool n))
UNREACHED(void, task_pipe_unreserve, (struct task_file *f, bool w, uint32_t owner))
UNREACHED(uint32_t, task_pipe_peek, (struct task_file *f, const void **b))
UNREACHED(uint32_t, task_pipe_peek_vectors, (struct task_file *f, struct iovec *v, uint32_t s, uint32_t n))
UNREACHED(void, task_pipe_consume, (struct task_file *f, uint32_t n))
UNREACHED(int, task_pipe_append, (struct task_file *f, struct task_pipe_page *p, uint32_t o, uint32_t n))
UNREACHED(int, task_pipe_link, (struct task_file *i, struct task_file *o, uint32_t n, bool b, bool d))
UNREACHED(bool, task_socket_is_stream, (const struct task_file *f))
UNREACHED(int, task_socket_splice_read, (struct task_file *f, void *b, uint32_t n, bool nonblocking))
UNREACHED(int, task_socket_read, (struct task_file *f, void *b, uint32_t n))
UNREACHED(int, task_socket_write, (struct task_file *f, const void *b, uint32_t n))
UNREACHED(int, task_socket_vector,
          (struct task_file *f, const struct iovec *v, uint32_t n, uint64_t total, bool write))
UNREACHED(int, task_inet_read, (struct task_file *f, void *b, uint32_t n))
UNREACHED(int, task_inet_write, (struct task_file *f, const void *b, uint32_t n))
UNREACHED(int64_t, task_inet_vector_user,
          (struct task *t, struct task_file *f, uint64_t v, uint32_t n, bool write))
UNREACHED(int64_t, task_signalfd_read, (struct task *t, struct task_file *f, uint64_t a, uint64_t n))
UNREACHED(int64_t, task_signalfd_readv,
          (struct task *t, struct task_file *f, uint64_t a, uint64_t n, uint32_t flags))
UNREACHED(int, sched_signal_user_task, (uint32_t pid, int sig))
UNREACHED(int, task_timerfd_take, (struct task_timerfd *timer, uint64_t *out))
UNREACHED(int, task_shm_read, (struct task_file *f, void *b, uint32_t n))
UNREACHED(int, task_shm_write, (struct task_file *f, const void *b, uint32_t n))
UNREACHED(int, kernel_random_fill, (void *b, size_t n))
UNREACHED(int, kernel_random_wait, (bool nonblocking))
UNREACHED(void, kernel_random_mix, (const void *buffer, size_t length))
UNREACHED(void, task_evdev_bind_vt, (struct task *t, struct task_file *f))
UNREACHED(int, input_evdev_read_vt,
          (uint32_t kind, uint64_t *cursor, void *b, uint32_t n, uint64_t grab, uint32_t vt))
UNREACHED(int, input_evdev_write, (uint32_t kind, const void *b, uint32_t n))
UNREACHED(int, serial_tx_user, (const void *b, size_t n))
UNREACHED(void, console_serial_write_len, (const char *b, size_t n))
UNREACHED(void, console_write_len, (const char *b, size_t n))
UNREACHED(int, user_copy_to_task, (struct task *t, uint64_t a, const void *b, uint64_t n))
UNREACHED(int, user_copy_from_task, (struct task *t, void *b, uint64_t a, uint64_t n))
UNREACHED(uint32_t, mm_page_refcount, (uint64_t phys))
UNREACHED(void, mm_retain_page, (uint64_t phys))
UNREACHED(int, page_cache_retain, (uint64_t phys))
UNREACHED(void, page_cache_release, (uint64_t phys))
UNREACHED(bool, paging_kernel_direct_cache_flags, (uint64_t phys, uint64_t *flags))
UNREACHED(void *, paging_kernel_direct_map, (uint64_t phys))
UNREACHED(void *, paging_ioremap_device_page, (uint64_t phys, uint64_t cache_bits))
#undef UNREACHED

/* Only the cgroup fixture supplies a resident input page for staged writes. */
uint64_t mount_backend_write_page;

/** @brief Resolve the exact modeled host-backed user page, rejecting other I/O. */
uint64_t address_space_user_page_phys(const struct address_space *as,uint64_t address)
{
    assert(as && mount_backend_write_page && (address & ~4095ULL)==mount_backend_write_page);
    return mount_backend_write_page;
}

/** @brief The supplied writable command source is ordinary memory, not MMIO. */
uint64_t address_space_user_page_flags(const struct address_space *as,uint64_t address)
{
    (void)address_space_user_page_phys(as,address);
    return 0;
}

/** @brief Supply a deterministic clock for synchronous regular-file I/O. */
uint64_t time_work_counter_us(void) { return 0; }
