/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_CAPABILITY_H
#define RELIEFNT_LINUX_CAPABILITY_H
#include <uapi/linux/capability.h>
#include <linux/types.h>
struct user_namespace;
struct file;
typedef struct { u64 val; } kernel_cap_t;
#define CAP_VALID_MASK ((1ULL << (CAP_LAST_CAP + 1)) - 1)
#define CAP_EMPTY_SET ((kernel_cap_t){0})
#define CAP_FULL_SET ((kernel_cap_t){CAP_VALID_MASK})
static inline bool cap_valid(int cap) { return (unsigned)cap <= CAP_LAST_CAP; }
static inline bool cap_raised(kernel_cap_t set, int cap)
{
    return cap_valid(cap) && (set.val & (1ULL << cap));
}
static inline bool cap_issubset(kernel_cap_t a, kernel_cap_t b) { return !(a.val & ~b.val); }
static inline bool cap_isclear(kernel_cap_t set) { return !set.val; }
bool capable(int cap);
bool ns_capable(struct user_namespace *ns, int cap);
bool file_ns_capable(const struct file *file, struct user_namespace *ns, int cap);
#endif
