/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_ARRAY_SIZE_H
#define RELIEFNT_LINUX_ARRAY_SIZE_H

/* Reject a decayed pointer even when its size happens to be divisible by
 * the element size. Preserve integer constant expressions for fixed arrays. */
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]) + \
    0 * sizeof(char[1 - 2 * __builtin_types_compatible_p(__typeof__(a), __typeof__(&(a)[0]))]))

#endif
