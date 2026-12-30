/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __LINUX_COMPILER_H
#define __LINUX_COMPILER_H
#define __visible __attribute__((visibility("default")))
#define __used __attribute__((used))
#define __maybe_unused __attribute__((__unused__))
#define __section(name) __attribute__((section(name)))
#define READ_ONCE(x) (*(const volatile __typeof__(x) *)&(x))
#define WRITE_ONCE(x, value) do { (*(volatile __typeof__(x) *)&(x)) = (value); } while (0)
#ifndef barrier
#define barrier() __asm__ __volatile__("" : : : "memory")
#endif
#endif
