/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_UTS_H
#define RELIEFNT_UTS_H
#include <stdint.h>
struct user_namespace;

/** @brief Shared host identity with an immutable credential owner.
 * NULL denotes the permanent initial scope. References are atomic; names use
 * the short UTS lock. Namespace identity assignment requires execution ownership.
 */
struct uts_namespace {
    uint64_t references;
    uint64_t nsfs_inode;
    struct user_namespace *user_ns;
    char hostname[65];
    char domainname[65];
};

/** @brief Copy a live host identity into a new owned namespace.
 * @param source Borrowed source, NULL for the initial scope.
 * @param owner Borrowed user scope retained by the new namespace.
 * @param out Required output, cleared on failure; owns one reference on success.
 * @return Zero, -EINVAL or -ENOMEM. No capability checks or task publication.
 * Caller holds execution ownership outside scheduler_lock.
 */
int uts_namespace_create(const struct uts_namespace *source, struct user_namespace *owner,
                         struct uts_namespace **out);

/** @brief Retain an existing UTS namespace without allocating.
 * @param ns Borrowed live scope, NULL for the permanent initial scope.
 * @return The same pointer with one additional owned reference.
 */
struct uts_namespace *uts_namespace_get(struct uts_namespace *ns);

/** @brief Drop a UTS reference and release its owner on final destruction.
 * @param ns Owned scope reference, nullable for the permanent initial scope.
 * Does not acquire the UTS lock or access task state.
 */
void uts_namespace_put(struct uts_namespace *ns);
/* Native identity; callers may opt into Linux sysname through ReliefNT prctl. */
#define LINUX_UTS_SYSNAME "ReliefNT"
/**
 * @brief Copy the current task's coherent host identity under the UTS spinlock.
 * @param hostname Writable 65-byte kernel buffer for the hostname.
 * @param domainname Writable 65-byte kernel buffer for the NIS domain.
 */
void linux_uts_names(char hostname[65], char domainname[65]);
/** @brief Set a captured name in the current task's UTS namespace.
 * @param name Captured kernel bytes, nullable only when length is zero.
 * @param length Byte count, at most 64; embedded NUL is preserved like Linux.
 * @param domain Nonzero selects the NIS domain, zero selects the hostname.
 * @return Zero or negative EINVAL. Caller checks capability in the UTS owner
 * and captures user memory first. A missing task selects the initial scope.
 */
int linux_uts_set(const char *name, uint32_t length, int domain);
/** @brief Apply a proc sysctl string write to the caller's live UTS scope.
 * @param buffer Captured bytes, nullable only for zero length.
 * @param length Input byte count. @param offset Byte position within the name.
 * @param domain Nonzero selects domainname. @param written Required accepted
 * byte count, cleared on failure. @return Zero or -EINVAL. Copies at most
 * 64 bytes, stopping at NUL/newline; offsets beyond the current name are ignored.
 * Caller checks sysctl DAC and mount policy. One short lock serializes updates.
 */
int linux_uts_write(const void *buffer, uint32_t length, uint64_t offset,
                    int domain, uint32_t *written);
#endif
