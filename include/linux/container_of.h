/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_CONTAINER_OF_H
#define RELIEFNT_LINUX_CONTAINER_OF_H
#include <stddef.h>
#define container_of(ptr, type, member) ((type *)((char *)(ptr) - offsetof(type, member)))
#define container_of_const(ptr, type, member) \
    _Generic((ptr), const __typeof__(((type *)0)->member) *: \
        (const type *)container_of(ptr, type, member), default: container_of(ptr, type, member))
#endif
