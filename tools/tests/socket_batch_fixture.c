/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/fdtable.h>
#include <linux/file.h>
#include <stdlib.h>

/* The standalone socket fixture supplies its own small descriptor table. */
unsigned int sysctl_nr_open_max = NR_OPEN_DEFAULT;

/* The shared namespace code can export a detached mount as an FD.
 * Socket batch tests should never enter those mount syscall paths. */
int get_unused_fd_flags(unsigned int flags)
{
    (void)flags;
    abort();
}

void put_unused_fd(unsigned int fd)
{
    (void)fd;
    abort();
}

void fd_install(unsigned int fd, struct file *file)
{
    (void)fd;
    (void)file;
    abort();
}
