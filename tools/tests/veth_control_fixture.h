/* SPDX-License-Identifier: Apache-2.0 */
/* Hardware and task-side dependencies for the rtnetlink host fixtures. */
#ifndef RELIEFNT_TEST_VETH_CONTROL_FIXTURE_H
#define RELIEFNT_TEST_VETH_CONTROL_FIXTURE_H

int kernel_random_fill(void *buffer, size_t length)
{
    static uint8_t id;
    memset(buffer, ++id, length);
    return 0;
}

int netdev_allocate_ifindex(uint32_t requested, uint32_t *out)
{
    static uint32_t next = 4;
    *out = requested ? requested : next++;
    return 0;
}

void net_arp_forget_interface(struct net_namespace *ns, uint32_t index)
{ (void)ns; (void)index; }

void net_ipv6_detached_on(struct net_namespace *ns, uint32_t index)
{ (void)ns; (void)index; }

int task_fd_descriptor_flags(struct task *task, int fd)
{ (void)task; (void)fd; return -LINUX_EBADF; }

bool nsfs_path_net_namespace(const struct vfs_path *path, struct net_namespace **out)
{ (void)path; *out = NULL; return false; }

struct task *pid_namespace_find_task(const struct pid_namespace *viewer, uint32_t pid, bool threads)
{ (void)viewer; (void)pid; (void)threads; return NULL; }
#endif
