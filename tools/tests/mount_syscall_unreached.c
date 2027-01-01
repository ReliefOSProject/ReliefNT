/* SPDX-License-Identifier: Apache-2.0 */
#include <stdlib.h>
#include <linux/uaccess.h>
#include "../../kernel/syscall/internal.h"

/* The fixtures exercise kernel paths and do not call mount syscalls with
 * userspace pathnames or mount_attr arguments. Fail on unexpected entry. */
unsigned long copy_from_user(void *to, const void *from, unsigned long size)
{
    (void)to;
    (void)from;
    (void)size;
    abort();
}

int resolve_user_object_at_flags(struct mnt_namespace *ns, struct task_struct *task,
                                 int32_t dirfd, uint64_t address, bool allow_empty,
                                 bool real_ids, uint32_t flags, struct vfs_lookup_result *out)
{
    (void)ns;
    (void)task;
    (void)dirfd;
    (void)address;
    (void)allow_empty;
    (void)real_ids;
    (void)flags;
    (void)out;
    abort();
}
