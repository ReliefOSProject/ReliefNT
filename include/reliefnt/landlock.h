/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LANDLOCK_H
#define RELIEFNT_LANDLOCK_H

#include <reliefnt/task/types.h>
#include <linux/landlock.h>
#include <linux/errno.h>

#define LANDLOCK_FS_FILE (LANDLOCK_ACCESS_FS_EXECUTE | LANDLOCK_ACCESS_FS_READ_FILE | \
                         LANDLOCK_ACCESS_FS_WRITE_FILE | LANDLOCK_ACCESS_FS_TRUNCATE)
#define LANDLOCK_FS_ALL ((LANDLOCK_ACCESS_FS_TRUNCATE << 1) - 1)

#ifdef CONFIG_SECURITY_LANDLOCK
/** @brief Retain immutable sandbox ancestry for an unpublished child.
 * @param child Unpublished task without a domain reference.
 * @param parent Borrowed execution-owned parent with a live domain. */
void landlock_inherit(struct task_struct *child, const struct task_struct *parent);
/** @brief Detach and release a retiring thread's immutable sandbox ancestry.
 * @param task Quiescent task under execution ownership, required. */
void landlock_release(struct task_struct *task);
/** @brief Compute filesystem rights denied by any layer at a retained path.
 * @param task Borrowed execution-owned caller, nullable for kernel access.
 * @param path Borrowed resolved path. Invalid paths fail closed in a domain.
 * @param access Requested rights, including any OFD rights being captured.
 * @return Denied subset of access. Performs no allocation, user access or
 * provider I/O. Ancestry traversal stops once the requested grants are found. */
uint64_t landlock_denied_access(const struct task_struct *task, const struct path *path, uint64_t access);
/** @brief Check pathname access against all immutable filesystem layers.
 * @param task Borrowed caller, nullable for kernel access.
 * @param path Actual resolved inode with its live mount ancestry.
 * @param access Requested LANDLOCK_ACCESS_FS bits.
 * @return Zero or EACCES. Preopened OFDs retain their captured rights. */
int landlock_check_access(const struct task_struct *task, const struct path *path, uint64_t access);
/** @brief Authorize link or rename without widening any layer's access.
 * @param task Borrowed caller under execution ownership.
 * @param old_parent Original source directory, required.
 * @param source Actual source inode, required.
 * @param new_parent Original target directory, required.
 * @param target Existing replacement inode, or NULL for a missing member.
 * @param rename True for rename, false for hardlink.
 * @param flags Linux renameat2 flags, zero for link.
 * @return Zero, EACCES for missing ordinary rights, or EXDEV for reparenting. */
int landlock_check_refer(const struct task_struct *task, const struct path *old_parent,
    const struct path *source, const struct path *new_parent,
    const struct path *target, bool rename, uint32_t flags);
/** @brief Map an inode mode to the directory-content creation permission.
 * @param mode Full Linux S_IF* inode type.
 * @return Matching MAKE right, or zero for an unsupported type. */
uint64_t landlock_make_access(uint32_t mode);
/** @brief Enforce the Landlock ancestry rule for ptrace and remote MM access.
 * @param caller Borrowed tracer or remote-memory caller.
 * @param target Borrowed target task with a pinned domain.
 * @return True for an unconstrained caller or a target in its domain subtree. */
bool landlock_ptrace_allowed(const struct task_struct *caller, const struct task_struct *target);
/** @brief Implement a native Linux Landlock syscall.
 * @param task Current execution-owned user thread.
 * @param number One of the three native Landlock syscall numbers.
 * @param a0 First syscall argument. @param a1 Second syscall argument.
 * @param a2 Third syscall argument. @param a3 Fourth syscall argument.
 * @return Descriptor, ABI version, zero, negative errno or usercopy retry. */
int64_t landlock_syscall(struct task_struct *task, uint64_t number,
                         uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3);
#else
/** @copydoc landlock_inherit */
static inline void landlock_inherit(struct task_struct *child, const struct task_struct *parent)
{ (void)child; (void)parent; }
/** @copydoc landlock_release */
static inline void landlock_release(struct task_struct *task) { (void)task; }
/** @copydoc landlock_denied_access */
static inline uint64_t landlock_denied_access(const struct task_struct *task, const struct path *path, uint64_t access)
{ (void)task; (void)path; (void)access; return 0; }
/** @copydoc landlock_check_access */
static inline int landlock_check_access(const struct task_struct *task, const struct path *path, uint64_t access)
{ (void)task; (void)path; (void)access; return 0; }
/** @copydoc landlock_check_refer */
static inline int landlock_check_refer(const struct task_struct *task, const struct path *old_parent,
    const struct path *source, const struct path *new_parent,
    const struct path *target, bool rename, uint32_t flags)
{ (void)task; (void)old_parent; (void)source; (void)new_parent; (void)target; (void)rename; (void)flags; return 0; }
/** @copydoc landlock_make_access */
static inline uint64_t landlock_make_access(uint32_t mode) { (void)mode; return 0; }
/** @copydoc landlock_ptrace_allowed */
static inline bool landlock_ptrace_allowed(const struct task_struct *caller, const struct task_struct *target)
{ (void)caller; (void)target; return true; }
/** @copydoc landlock_syscall */
static inline int64_t landlock_syscall(struct task_struct *task, uint64_t number,
    uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3)
{ (void)task; (void)number; (void)a0; (void)a1; (void)a2; (void)a3; return -ENOSYS; }
#endif
#endif
