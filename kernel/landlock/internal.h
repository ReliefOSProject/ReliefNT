/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LANDLOCK_INTERNAL_H
#define RELIEFNT_LANDLOCK_INTERNAL_H
#include <reliefnt/landlock.h>

struct landlock_rule { struct vfs_path object; uint64_t access; };
struct landlock_ruleset {
    uint64_t handled;
    size_t count, capacity;
    struct landlock_rule *rules;
};
struct landlock_domain {
    struct landlock_domain *parent;
    uint32_t references, depth;
    struct landlock_ruleset policy;
};

/** @brief Allocate a mutable ruleset owned by one canonical ruleset OFD.
 * @param handled Validated nonempty handled mask.
 * @return Owned empty ruleset, or NULL on allocation failure. */
struct landlock_ruleset *landlock_ruleset_new(uint64_t handled);
/** @brief Release a ruleset and all inode/provider pins owned by its rules.
 * @param ruleset Owned ruleset, nullable. Requires execution ownership. */
void landlock_ruleset_free(struct landlock_ruleset *ruleset);
/** @brief Add or union an inode rule, preserving the old policy on failure.
 * @param ruleset Mutable OFD-owned ruleset under execution ownership.
 * @param path Retained real inode, borrowed until its reference is acquired.
 * @param access Validated nonempty allowed mask within handled rights.
 * @return Zero or negative validation/allocation errno. */
int landlock_ruleset_add(struct landlock_ruleset *ruleset, const struct vfs_path *path, uint64_t access);
/** @brief Publish an immutable snapshot as another restriction on this thread.
 * @param task Execution-owned caller with one owned old domain reference.
 * @param ruleset Borrowed mutable ruleset. Subsequent additions affect future installs.
 * @return Zero, ENOMEM or E2BIG at Linux's sixteen-layer limit. Atomic on failure. */
int landlock_restrict(struct task *task, const struct landlock_ruleset *ruleset);
#endif
