/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <linux/proc_ns.h>
#include <uapi/linux/sched.h>

/* Provide namespace identities when procfs and nsfs are outside the fixture. */
#ifndef RELIEFNT_TEST_REAL_NAMESPACE_OPERATIONS
const struct proc_ns_operations userns_operations = {
    .name = "user",
    .type = CLONE_NEWUSER,
};
#endif

#define TEST_PROC_INUM_FIRST 0xf0000000U

int proc_alloc_inum(unsigned int *inum)
{
    static unsigned int next = TEST_PROC_INUM_FIRST;
    *inum = next++;
    return 0;
}

void proc_free_inum(unsigned int inum)
{
    assert(inum >= TEST_PROC_INUM_FIRST);
}
