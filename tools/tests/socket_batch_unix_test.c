#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/if.h>
#include <linux/rtnetlink.h>
#include "../../kernel/syscall/ipc/socket.c"
#include "../../kernel/syscall/ipc/socket_batch.c"

static struct nsproxy namespaces;
static struct task_struct current = {.nsproxy = &namespaces};
static struct task_file *received_file;
static uint32_t received_flags;
static struct unix_socket peers[2];
static struct task_file endpoints[2], passed;
#ifdef CONFIG_SWAP
static struct task_file passed_replacement;
static bool swap_replace_passed;
#endif
static uint64_t readonly;
static unsigned allocations;
static long allocation_budget = -1;
static struct task_file passed_pty;
static struct linux_timespec fixture_realtime = {100, 123456789};
static bool netlink_credentials_fixture;
static bool netlink_pktinfo_fixture;
static unsigned netlink_receive_calls;
static const struct ucred netlink_sender = {41, 1002, 3003};
static bool interface_ioctl_expected;
static struct net *interface_ioctl_scope;
static uint32_t interface_ioctl_request;
static uint64_t interface_ioctl_address;
/** @brief Check UNIX ioctl dispatch without substituting interface policy. */
int net_interface_ioctl(struct net *ns, uint32_t request, uint64_t address)
{
    assert(interface_ioctl_expected && ns == interface_ioctl_scope);
    assert(request == interface_ioctl_request && address == interface_ioctl_address);
    interface_ioctl_expected = false;
    return -LINUX_EOPNOTSUPP;
}
/* AF_UNIX cases must not cross into another socket family's backend. */
int task_udp_recv(struct task_file *f, void *b, uint32_t n, uint32_t flags, uint64_t a, uint64_t l)
{ (void)f; (void)b; (void)n; (void)flags; (void)a; (void)l; abort(); }
int task_udp_send(struct task_file *f, const void *b, uint32_t n, uint32_t flags, uint64_t a, uint32_t l)
{ (void)f; (void)b; (void)n; (void)flags; (void)a; (void)l; abort(); }
short net_socket_poll_fd(int32_t h, uint32_t p, short e)
{ (void)h; (void)p; (void)e; abort(); }
int net_socket_read_view(int32_t handle, struct net_tcp_read_view *view)
{ (void)handle; (void)view; abort(); }
int net_socket_copy_receive(int32_t handle, void *buffer, uint32_t length,
                            uint32_t offset, bool peek)
{ (void)handle; (void)buffer; (void)length; (void)offset; (void)peek; abort(); }
int net_socket_wait_receive(int32_t handle, uint32_t cursor, uint32_t offset)
{ (void)handle; (void)cursor; (void)offset; abort(); }
int task_packet_recv(struct task_file *file, void *data, uint32_t length,
                     uint32_t flags, uint64_t address, uint64_t address_length)
{ (void)file; (void)data; (void)length; (void)flags; (void)address; (void)address_length; abort(); }
int task_packet_send(struct task_file *file, const void *data, uint32_t length,
                     uint32_t flags, uint64_t address, uint32_t address_length)
{ (void)file; (void)data; (void)length; (void)flags; (void)address; (void)address_length; abort(); }
/** @brief Fail if this UNIX fixture inspects a UDP address. */
uint32_t task_udp_address_size(const struct task_file *file)
{ (void)file; abort(); }
/** @brief Fail if this UNIX fixture receives a UDP message. */
int task_udp_recv_ex(struct task_file *file, void *data, uint32_t length, uint32_t flags,
                     void *source, uint32_t *source_length, struct net_udp_rx_info *info)
{ (void)file; (void)data; (void)length; (void)flags; (void)source; (void)source_length; (void)info; abort(); }
#ifndef CONFIG_SWAP /* Swap fixtures supply this boundary separately. */
/** @brief Fail if this UNIX fixture inspects a packet socket address. */
uint32_t task_packet_address_size(const struct task_file *file)
{ (void)file; abort(); }
#endif
/** @brief Fail if this UNIX fixture receives a packet socket message. */
int task_packet_recv_ex(struct task_file *file, void *data, uint32_t length, uint32_t flags,
                        void *source, uint32_t *source_length, struct net_udp_rx_info *info)
{ (void)file; (void)data; (void)length; (void)flags; (void)source; (void)source_length; (void)info; abort(); }
/** @brief Fail if this UNIX fixture sends a netlink message. */
int task_netlink_send(struct task_file *file, const void *data, uint32_t length,
                      uint32_t flags, uint64_t address, uint32_t address_length)
{ (void)file; (void)data; (void)length; (void)flags; (void)address; (void)address_length; abort(); }
/** @brief Fail if this UNIX fixture receives a netlink message. */
int task_netlink_recv(struct task_file *file, void *data, uint32_t length,
                      uint32_t flags, uint64_t address, uint64_t address_length)
{ (void)file; (void)data; (void)length; (void)flags; (void)address; (void)address_length; abort(); }
/** @brief Supply one global sender snapshot for netlink syscall copyout tests. */
int task_netlink_recv_staged(struct task_file *file, void *data, uint32_t length, uint32_t flags,
                             void *source, uint32_t *source_length, struct ucred *credentials)
{
    assert((netlink_credentials_fixture || netlink_pktinfo_fixture) && file->kind == TASK_FILE_KIND_NETLINK);
    assert(flags == (MSG_PEEK | MSG_TRUNC));
    if (!length) {
        assert(!source && !source_length && !credentials);
        return 1;
    }
    ++netlink_receive_calls;
    *(char *)data = 'n';
    *source_length = 0;
    if (source) {
        *(struct sockaddr_nl *)source = (struct sockaddr_nl){.nl_family = AF_NETLINK, .nl_groups = RTMGRP_IPV6_ROUTE};
        *source_length = sizeof(struct sockaddr_nl);
    }
    if (credentials) *credentials = netlink_sender;
    return 1;
}
/** @brief Enable credentials only for the explicit netlink copyout fixture. */
bool task_netlink_passcred(const struct task_file *file)
{ assert(file->kind == TASK_FILE_KIND_NETLINK); return netlink_credentials_fixture; }
/** @brief Enable packet info only for the explicit netlink copyout fixture. */
bool task_netlink_pktinfo(const struct task_file *file)
{ assert(file->kind == TASK_FILE_KIND_NETLINK); return netlink_pktinfo_fixture; }
int net_socket_error(int32_t h, bool c) { (void)h; (void)c; abort(); }
int net_socket_recv(struct reliefos_net_socket_io *r, uint32_t p) { (void)r; (void)p; abort(); }
int net_socket_send(struct reliefos_net_socket_io *r, uint32_t p) { (void)r; (void)p; abort(); }
void *kernel_malloc(size_t size)
{
    if (allocation_budget == 0) return NULL;
    if (allocation_budget > 0) --allocation_budget;
    void *p = malloc(size);
    if (p) ++allocations;
    return p;
}
void kernel_free(void *p) { if (p) { assert(allocations); --allocations; free(p); } }
struct task_struct *sched_current_task(void) { return &current; }
uint32_t sched_current_pid(void) { return current.pid; }
struct task_struct *sched_find(uint32_t pid) { return pid == current.pid ? &current : NULL; }
uint64_t time_ticks(void) { return 100; }
int time_clock_get(int32_t id, struct linux_timespec *out)
{
    if (id == LINUX_CLOCK_REALTIME) *out = fixture_realtime;
    else { assert(id == LINUX_CLOCK_MONOTONIC); *out = (struct linux_timespec){1, 0}; }
    return 0;
}
bool user_range_ok(uint64_t p, uint64_t size) {
#ifdef TASK8_NOSWAP_APERTURE_TEST
    return !size || (p>=RELIEFNT_USER_BASE && p<RELIEFNT_USER_TOP && size<=RELIEFNT_USER_TOP-p);
#else
    return !size || (p >= 4096 && size <= UINT64_MAX - p);
#endif
}
int user_range_readable(uint64_t p, uint64_t size)
{ return user_range_ok(p, size) ? 0 : -LINUX_EFAULT; }
bool user_range_writable(uint64_t p, uint64_t size) { return user_range_ok(p, size) && p != readonly; }
int user_copy_to_task(struct task_struct *task, uint64_t p, const void *source, uint64_t size)
{ assert(task == &current); if (!user_range_writable(p, size)) return -LINUX_EFAULT; memcpy((void *)p, source, size); return 0; }
int user_copy_from_task(struct task_struct *task, void *destination, uint64_t p, uint64_t size)
{
    assert(task == &current);
    if (!user_range_ok(p, size)) return -LINUX_EFAULT;
    memcpy(destination, (const void *)p, size);
    return 0;
}
struct kernel_object_table *kernel_objects(void) { return NULL; }
void *kernel_object_lookup(struct kernel_object_table *table, uint32_t id, enum kernel_object_type type)
{ (void)table; assert(type == KERNEL_OBJECT_SOCKET); return id >= 1 && id <= 2 ? &peers[id - 1] : NULL; }
struct task_file *task_file_for_fd(struct task_struct *task, int fd)
{
    (void)task;
#ifdef CONFIG_SWAP
    if(fd==5 && swap_replace_passed)return &passed_replacement;
#endif
    if (fd == 0)
        return &passed_pty;
    if (fd == 6)
        return received_file;
    return fd == 3 ? &endpoints[0] : fd == 4 ? &endpoints[1] : fd == 5 ? &passed : NULL;
}
struct task_file *task_file_for_io(struct task_struct *task, int fd)
{ return task->syscall_file ? task->syscall_file : task_file_for_fd(task, fd); }

int sched_task_fs_join_namespace(struct task_struct *task, struct mnt_namespace *ns)
{
    (void)task;
    (void)ns;
    abort();
}

struct task_file *task_file_get(struct task_file *file)
{
    assert(file_count(&file->filp) > 0);
    atomic_long_inc(&file->filp.f_count);
    return file;
}

void task_file_put(struct task_file *file)
{
    assert(file_count(&file->filp) > 1);
    atomic_long_dec(&file->filp.f_count);
}

int task_install_fd_reference(struct task_struct *task, int minimum, struct task_file *source,
                              uint32_t flags)
{
    assert(task == &current && minimum == 0 && !received_file);
    received_file = task_file_get(source);
    received_flags = flags;
    return 6;
}

int task_fd_set_descriptor_flags(struct task_struct *task, int fd, uint32_t flags)
{
    assert(task == &current && fd == 6 && received_file);
    received_flags = flags;
    return 0;
}

static void clear_received_file(void)
{
    task_file_put(received_file);
    received_file = NULL;
    received_flags = 0;
}

int kernel_wait_queue_add(struct kernel_wait_queue *queue, struct task_struct *task)
{ task->waiting_queue = queue; return 0; }
uint32_t kernel_wait_queue_wake_all(struct kernel_wait_queue *queue)
{ if (current.waiting_queue == queue) { current.waiting_queue = NULL; current.state = TASK_READY; return 1; } return 0; }
void kernel_wait_queue_remove(struct kernel_wait_queue *queue, struct task_struct *task)
{ if (task->waiting_queue == queue) task->waiting_queue = NULL; }
/* Socket-only fixture cannot own physical storage commands. */
void storage_drain_task_io(uint32_t pid){assert(pid==current.pid);}
/* This fixture exercises socket batching, not global poll waiters. */
void kernel_poll_readiness_notify(void) { }
void sched_block_current(void) { current.state = TASK_BLOCKED; }
void sched_sleep_current_until(uint64_t deadline) { current.wake_tick = deadline; sched_block_current(); }
int sched_signal_user_task(uint32_t pid, int sig) { (void)pid; assert(sig == 13); return 0; }

static int batch(bool receive, struct mmsghdr *messages, unsigned count, unsigned flags)
{
    current.syscall_file = &endpoints[receive];
    return syscall_socket_mmsg(receive, receive ? 4 : 3, (uintptr_t)messages, count, flags, 0);
}

/** @brief Verify per-socket SO_REUSEADDR state and the integer option ABI. */
static void check_unix_reuseaddr(void)
{
    int32_t value = -1;
    socklen_t size = sizeof(value);
    const uintptr_t data = (uintptr_t)&value, length = (uintptr_t)&size;
    assert(!unix_socket_option(&peers[0], false, SOL_SOCKET, SO_REUSEADDR, data, length));
    assert(value == 0 && size == sizeof(value));
    value = -7;
    assert(!unix_socket_option(&peers[0], true, SOL_SOCKET, SO_REUSEADDR, data, sizeof(value)));
    assert(unix_socket_option(&peers[0], true, SOL_SOCKET, SO_REUSEADDR, 0, sizeof(value)) == -LINUX_EFAULT);
    assert(unix_socket_option(&peers[0], true, SOL_SOCKET, SO_REUSEADDR, data, sizeof(value) - 1) == -LINUX_EINVAL);
    assert(unix_socket_option(&peers[0], true, SOL_SOCKET, SO_REUSEADDR, data, UINT32_MAX) == -LINUX_EINVAL);
    size = UINT32_MAX;
    assert(unix_socket_option(&peers[0], false, SOL_SOCKET, SO_REUSEADDR, data, length) == -LINUX_EINVAL);
    size = sizeof(value);
    assert(unix_socket_option(&peers[0], false, SOL_SOCKET, SO_REUSEADDR, 0, length) == -LINUX_EFAULT);
    assert(!unix_socket_option(&peers[0], false, SOL_SOCKET, SO_REUSEADDR, data, length) && value == 1);
    assert(!unix_socket_option(&peers[1], false, SOL_SOCKET, SO_REUSEADDR, data, length) && value == 0);
    assert(!unix_socket_option(&peers[0], true, SOL_SOCKET, SO_REUSEADDR, data, sizeof(value)));
    assert(!unix_socket_option(&peers[0], false, SOL_SOCKET, SO_REUSEADDR, data, length) && value == 0);
    puts("PASS AF_UNIX SO_REUSEADDR: per-socket state and invalid inputs");
}

/** @brief Exercise native timestamp options and datagram ancillary ordering. */
static void check_unix_timestamps(void)
{
    enum { timestamp_old = 29, timestamp_new = 63 };
    int32_t value = 1;
    socklen_t size = sizeof(value);
    assert(!unix_socket_option(&peers[1], true, SOL_SOCKET, timestamp_old,
                               (uintptr_t)&value, sizeof(value)));
    value = 0;
    assert(!unix_socket_option(&peers[1], false, SOL_SOCKET, timestamp_old,
                               (uintptr_t)&value, (uintptr_t)&size) && value == 1);
    assert(!unix_socket_option(&peers[0], false, SOL_SOCKET, timestamp_old,
                               (uintptr_t)&value, (uintptr_t)&size) && value == 0);

    assert(unix_send_packet(&endpoints[0], &peers[1], "x", 1, 0, NULL) == 1);
    fixture_realtime = (struct linux_timespec){101, 987654321};
    char data = 0;
    struct iovec vector = {&data, 1};
    unsigned char control[96] __attribute__((aligned(8))) = {0};
    struct mmsghdr receive = {.msg_hdr = {.msg_iov = &vector, .msg_iovlen = 1,
        .msg_control = control, .msg_controllen = sizeof(control)}};
    assert(batch(true, &receive, 1, MSG_PEEK) == 1);
    struct cmsghdr *header = (void *)control;
    struct linux_timeval stamp;
    assert(header->cmsg_type == timestamp_old && header->cmsg_level == SOL_SOCKET &&
           header->cmsg_len == CMSG_LEN(sizeof(stamp)));
    memcpy(&stamp, CMSG_DATA(header), sizeof(stamp));
    assert(stamp.tv_sec == 100 && stamp.tv_usec == 123456);
    receive.msg_hdr.msg_controllen = sizeof(control);
    assert(batch(true, &receive, 1, 0) == 1);
    memcpy(&stamp, CMSG_DATA((struct cmsghdr *)(void *)control), sizeof(stamp));
    assert(stamp.tv_sec == 100 && stamp.tv_usec == 123456 && !allocations);

    value = 0;
    assert(!unix_socket_option(&peers[1], true, SOL_SOCKET, timestamp_new,
                               (uintptr_t)&value, sizeof(value)));
    assert(unix_send_packet(&endpoints[0], &peers[1], "y", 1, 0, NULL) == 1);
    value = 1;
    assert(!unix_socket_option(&peers[1], true, SOL_SOCKET, timestamp_new,
                               (uintptr_t)&value, sizeof(value)));
    fixture_realtime = (struct linux_timespec){102, 234567890};
    receive.msg_hdr.msg_controllen = sizeof(control);
    assert(batch(true, &receive, 1, MSG_PEEK) == 1);
    header = (void *)control;
    assert(header->cmsg_type == timestamp_new);
    memcpy(&stamp, CMSG_DATA(header), sizeof(stamp));
    assert(stamp.tv_sec == 102 && stamp.tv_usec == 234567);
    fixture_realtime = (struct linux_timespec){103, 0};
    receive.msg_hdr.msg_controllen = sizeof(control);
    assert(batch(true, &receive, 1, 0) == 1);
    memcpy(&stamp, CMSG_DATA((struct cmsghdr *)(void *)control), sizeof(stamp));
    assert(stamp.tv_sec == 102 && stamp.tv_usec == 234567 && !allocations);

    peers[1].passcred = 1;
    passed = (struct task_file){.used = 1, .filp.f_count = ATOMIC_LONG_INIT(1)};
    unsigned char outgoing[CMSG_SPACE(sizeof(int))] __attribute__((aligned(8))) = {0};
    header = (void *)outgoing;
    *header = (struct cmsghdr){CMSG_LEN(sizeof(int)), SOL_SOCKET, SCM_RIGHTS};
    int fd = 5;
    memcpy(CMSG_DATA(header), &fd, sizeof(fd));
    struct mmsghdr send = {.msg_hdr = {.msg_iov = &vector, .msg_iovlen = 1,
        .msg_control = outgoing, .msg_controllen = sizeof(outgoing)}};
    assert(batch(false, &send, 1, 0) == 1);
    receive.msg_hdr.msg_controllen = sizeof(control);
    assert(batch(true, &receive, 1, 0) == 1);
    header = CMSG_FIRSTHDR(&receive.msg_hdr);
    assert(header && header->cmsg_type == timestamp_new);
    header = CMSG_NXTHDR(&receive.msg_hdr, header);
    assert(header && header->cmsg_type == SCM_CREDENTIALS);
    header = CMSG_NXTHDR(&receive.msg_hdr, header);
    assert(header && header->cmsg_type == SCM_RIGHTS);
    memcpy(&fd, CMSG_DATA(header), sizeof(fd));
    assert(fd == 6 && received_file == &passed);
    clear_received_file();
    assert(file_count(&passed.filp) == 1 && !allocations);

    peers[1].passcred = 0;
    for (unsigned capacity = 0; capacity <= 32; capacity += 8) {
        assert(unix_send_packet(&endpoints[0], &peers[1], "z", 1, 0, NULL) == 1);
        receive.msg_hdr.msg_controllen = capacity;
        assert(batch(true, &receive, 1, 0) == 1);
        assert(!!(receive.msg_hdr.msg_flags & MSG_CTRUNC) == (capacity < 32));
        assert(receive.msg_hdr.msg_controllen == (capacity < 16 ? 0 : capacity));
        if (capacity >= 16) {
            header = (void *)control;
            assert(header->cmsg_type == timestamp_new && header->cmsg_len == capacity);
        }
    }
    value = 0;
    assert(!unix_socket_option(&peers[1], true, SOL_SOCKET, timestamp_old,
                               (uintptr_t)&value, sizeof(value)));
    puts("PASS AF_UNIX timestamps: old/new, PEEK, queued enable, ordering and truncation");
}

/** @brief Check native-sized stream TX accounting, peek and partial consumption. */
static void check_unix_stream_outq(void)
{
    int32_t count = -1;
    uintptr_t result = (uintptr_t)&count;
    assert(!task_socket_ioctl(&endpoints[0], TIOCOUTQ, result) && count == 0);
    /* Fail the accounting allocation and then the separate credential
     * allocation. Neither failure may publish bytes or charge the sender. */
    uint32_t passcred = peers[1].passcred;
    peers[1].passcred = 1;
    for (long budget = 0; budget <= 1; ++budget) {
        allocation_budget = budget;
        assert(task_socket_write(&endpoints[0], "ab", 2) == -LINUX_ENOMEM);
        allocation_budget = -1;
        assert(!task_socket_ioctl(&endpoints[0], TIOCOUTQ, result) && count == 0);
        assert(!task_socket_poll(&endpoints[1], POLLIN) && !allocations);
    }
    peers[1].passcred = passcred;
    assert(task_socket_write(&endpoints[0], "ab", 2) == 2);
    assert(!task_socket_ioctl(&endpoints[0], TIOCOUTQ, result) && count > 128);
    int32_t charged = count;
    assert(!task_socket_ioctl(&endpoints[1], TIOCOUTQ, result) && count == 0);
    count = -1;
    assert(!task_socket_ioctl(&endpoints[0], TIOCOUTQ, result) && count == charged);

    char data;
    assert(unix_read_data(&endpoints[1], &data, 1, MSG_PEEK, NULL, NULL) == 1 && data == 'a');
    assert(!task_socket_ioctl(&endpoints[0], TIOCOUTQ, result) && count == charged);
    assert(task_socket_read(&endpoints[1], &data, 1) == 1 && data == 'a');
    assert(!task_socket_ioctl(&endpoints[0], TIOCOUTQ, result) && count == charged);
    assert(task_socket_write(&endpoints[0], "c", 1) == 1);
    assert(!task_socket_ioctl(&endpoints[0], TIOCOUTQ, result) && count > charged + 128);
    int32_t second = count - charged;
    assert(task_socket_read(&endpoints[1], &data, 1) == 1 && data == 'b');
    assert(!task_socket_ioctl(&endpoints[0], TIOCOUTQ, result) && count == second);
    assert(task_socket_read(&endpoints[1], &data, 1) == 1 && data == 'c');
    assert(!task_socket_ioctl(&endpoints[0], TIOCOUTQ, result) && count == 0);
    assert(task_socket_ioctl(&endpoints[0], TIOCOUTQ, 0) == -LINUX_EFAULT);
    assert(task_socket_write(&endpoints[0], "", 0) == 0);
    assert(!task_socket_ioctl(&endpoints[0], TIOCOUTQ, result) && count == 0);
    assert(!allocations);
    puts("PASS AF_UNIX stream SIOCOUTQ: pending charge, peek, drain, EFAULT");
}

/** @brief Publish nonidentity UID/GID maps through the actual proc controls. */
static struct user_namespace *socket_test_user_namespace(void)
{
    struct task_struct root = {.cap_effective = UINT64_MAX};
    struct user_namespace *ns = NULL;
    struct user_namespace_file control;
    uint32_t written;
    assert(!user_namespace_create(&root, &ns));
    const char *maps[] = {"0 1000 8\n", "0 3000 8\n"};
    for (unsigned group = 0; group < 2; ++group) {
        assert(!user_namespace_file_open(ns, &root, group ? USER_NAMESPACE_GID_MAP :
            USER_NAMESPACE_UID_MAP, true, &control));
        assert(!user_namespace_file_write(&control, &root, 0, maps[group], strlen(maps[group]), &written));
        user_namespace_file_close(&control);
    }
    return ns;
}

/** @brief Exercise namespace credential inputs, queued snapshots and copyout. */
static void check_namespace_credentials(void)
{
    assert(!allocations);
    struct user_namespace *ns = socket_test_user_namespace();
    const unsigned namespace_allocations = allocations;
    current.user_ns = ns;
    current.uid = 1000; current.euid = 1001; current.suid = 1002;
    current.gid = 3000; current.egid = 3001; current.sgid = 3002;
    const struct {
        uint64_t caps;
        struct ucred sent;
        int error;
        uint32_t uid, gid;
    } cases[] = {
        {0, {10, 0, 0}, 0, 1000, 3000},
        {0, {10, 1, 1}, 0, 1001, 3001},
        {0, {10, 2, 2}, 0, 1002, 3002},
        {0, {10, 3, 0}, -LINUX_EPERM},
        {0, {10, 0, 3}, -LINUX_EPERM},
        {1ULL << CAP_SETUID, {10, 3, 0}, 0, 1003, 3000},
        {1ULL << CAP_SETGID, {10, 0, 3}, 0, 1000, 3003},
        {1ULL << CAP_SETUID, {10, 0, 3}, -LINUX_EPERM},
        {1ULL << CAP_SETGID, {10, 3, 0}, -LINUX_EPERM},
        {UINT64_MAX, {11, 0, 0}, -LINUX_EPERM},
        {UINT64_MAX, {10, 8, 0}, -LINUX_EINVAL},
        {UINT64_MAX, {10, 0, 8}, -LINUX_EINVAL},
        {UINT64_MAX, {10, UINT32_MAX, 0}, -LINUX_EINVAL},
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        unsigned char control[CMSG_SPACE(sizeof(struct ucred))] = {0};
        struct cmsghdr *header = (void *)control;
        *header = (struct cmsghdr){CMSG_LEN(sizeof(struct ucred)), SOL_SOCKET, SCM_CREDENTIALS};
        memcpy(CMSG_DATA(header), &cases[i].sent, sizeof(struct ucred));
        struct msghdr message = {.msg_control = control, .msg_controllen = sizeof(control)};
        struct unix_rights *rights = NULL;
        struct ucred credentials;
        bool explicit;
        current.cap_effective = cases[i].caps;
        assert(unix_message_rights(&current, &message, &rights, &credentials, &explicit) == cases[i].error);
        assert(!rights && allocations == namespace_allocations);
        if (!cases[i].error)
            assert(explicit && credentials.pid == 10 && credentials.uid == cases[i].uid &&
                   credentials.gid == cases[i].gid);
    }
    peers[0].type = peers[1].type = SOCK_DGRAM;
    peers[1].passcred = 1;
    current.cap_effective = 0;
    const struct ucred sent[] = {{10, 1002, 3003}, {10, 9000, 9001}};
    for (unsigned i = 0; i < 2; ++i) {
        assert(unix_send_packet(&endpoints[0], &peers[1], "c", 1, 0, &sent[i]) == 1);
        for (unsigned peek = 0; peek < 3; ++peek) {
            char byte;
            unsigned char control[CMSG_SPACE(sizeof(struct ucred))] = {0};
            struct iovec vector = {&byte, 1};
            struct mmsghdr message = {.msg_hdr = {.msg_iov = &vector, .msg_iovlen = 1,
                .msg_control = control, .msg_controllen = sizeof(control)}};
            current.user_ns = peek == 2 ? NULL : ns;
            assert(batch(true, &message, 1, peek == 2 ? 0 : MSG_PEEK) == 1 && byte == 'c');
            struct cmsghdr *header = CMSG_FIRSTHDR(&message.msg_hdr);
            struct ucred credentials;
            assert(header && header->cmsg_type == SCM_CREDENTIALS);
            memcpy(&credentials, CMSG_DATA(header), sizeof(credentials));
            assert(credentials.pid == 10);
            assert(credentials.uid == (peek == 2 ? sent[i].uid : i ? 65534u : 2u));
            assert(credentials.gid == (peek == 2 ? sent[i].gid : i ? 65534u : 3u));
        }
    }
    current.user_ns = ns;
    peers[0].peer_credentials = sent[0];
    struct ucred peer;
    socklen_t size = sizeof(peer);
    assert(!unix_socket_option(&peers[0], false, SOL_SOCKET, SO_PEERCRED,
                              (uintptr_t)&peer, (uintptr_t)&size));
    assert(peer.pid == 10 && peer.uid == 2 && peer.gid == 3);
    assert(peers[0].peer_credentials.uid == 1002 && peers[0].peer_credentials.gid == 3003);
    peers[0].peer_credentials = sent[1];
    assert(!unix_socket_option(&peers[0], false, SOL_SOCKET, SO_PEERCRED,
                              (uintptr_t)&peer, (uintptr_t)&size));
    assert(peer.uid == 65534 && peer.gid == 65534);
    peers[0].peer_credentials = (struct ucred){0, UINT32_MAX, UINT32_MAX};
    assert(!unix_socket_option(&peers[0], false, SOL_SOCKET, SO_PEERCRED,
                              (uintptr_t)&peer, (uintptr_t)&size));
    assert(!peer.pid && peer.uid == UINT32_MAX && peer.gid == UINT32_MAX);

    netlink_credentials_fixture = true;
    struct task_file netlink = {.kind = TASK_FILE_KIND_NETLINK};
    for (unsigned capacity = 0; capacity <= CMSG_SPACE(sizeof(struct ucred)); capacity += 4) {
        char byte;
        unsigned char control[CMSG_SPACE(sizeof(struct ucred))] = {0};
        struct iovec vector = {&byte, 1};
        struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1,
            .msg_control = control, .msg_controllen = capacity};
        struct socket_message_result result = {0};
        assert(inet_message(&netlink, (uintptr_t)&message, message, MSG_PEEK, true, 1, &result) == 1);
        assert(byte == 'n' && !!(result.flags & MSG_CTRUNC) == (capacity < CMSG_LEN(sizeof(struct ucred))));
        if (capacity >= CMSG_LEN(0)) {
            struct ucred expected = {41, 2, 3};
            unsigned copied = capacity - CMSG_LEN(0);
            if (copied > sizeof(expected)) copied = sizeof(expected);
            assert(!memcmp(CMSG_DATA((struct cmsghdr *)(void *)control), &expected, copied));
        }
    }
    netlink_credentials_fixture = false;
    current.user_ns = NULL;
    put_user_ns(ns);
    assert(!allocations);
    puts("PASS namespace socket credentials: input authority, overflow, PEEK snapshots, peer and netlink copyout");
}

/** @brief Check combined netlink control output and pre-consumption faults. */
static void check_netlink_packet_info(void)
{
    struct task_file file = {.kind = TASK_FILE_KIND_NETLINK};
    netlink_pktinfo_fixture = true;
    for (unsigned passcred = 0; passcred < 2; ++passcred) {
        netlink_credentials_fixture = passcred;
        for (unsigned capacity = 0; capacity <= 64; ++capacity) {
            unsigned char control[64] __attribute__((aligned(8)));
            memset(control, 0xa5, sizeof(control));
            char byte = 0;
            struct iovec vector = {&byte, 1};
            struct sockaddr_nl source = {0};
            struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1,
                .msg_control = control, .msg_controllen = capacity,
                .msg_name = capacity & 1 ? &source : NULL, .msg_namelen = sizeof(source)};
            struct socket_message_result result = {0};
            assert(inet_message(&file, (uintptr_t)&message, message, MSG_PEEK, true, 1, &result) == 1);
            assert(byte == 'n');
            assert(!!(result.flags & MSG_CTRUNC) == (capacity < (passcred ? 52u : 20u)));
            unsigned used = 0;
            if (capacity >= CMSG_LEN(0)) {
                struct cmsghdr *header = (void *)control;
                unsigned copied = capacity - CMSG_LEN(0);
                if (copied > sizeof(struct nl_pktinfo)) copied = sizeof(struct nl_pktinfo);
                assert(header->cmsg_level == SOL_NETLINK && header->cmsg_type == NETLINK_PKTINFO);
                assert(header->cmsg_len == CMSG_LEN(copied));
                const struct nl_pktinfo expected = {.group = 11};
                assert(!memcmp(CMSG_DATA(header), &expected, copied));
                used = CMSG_SPACE(copied) < capacity ? CMSG_SPACE(copied) : capacity;
            }
            if (passcred && capacity - used >= CMSG_LEN(0)) {
                struct cmsghdr *header = (void *)(control + used);
                unsigned copied = capacity - used - CMSG_LEN(0);
                if (copied > sizeof(struct ucred)) copied = sizeof(struct ucred);
                assert(header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_CREDENTIALS);
                assert(header->cmsg_len == CMSG_LEN(copied));
                assert(!memcmp(CMSG_DATA(header), &netlink_sender, copied));
                used += CMSG_SPACE(copied) < capacity - used ? CMSG_SPACE(copied) : capacity - used;
            }
            assert(message.msg_controllen == used);
            if (capacity & 1) assert(source.nl_family == AF_NETLINK && source.nl_groups == RTMGRP_IPV6_ROUTE);
            for (unsigned i = capacity; i < sizeof(control); ++i) assert(control[i] == 0xa5);
        }
    }
#ifndef CONFIG_SWAP
    char byte = 0;
    struct iovec vector = {&byte, 1};
    unsigned char control[64];
    struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1,
        .msg_control = control, .msg_controllen = sizeof(control)};
    struct socket_message_result result = {0};
    unsigned received = netlink_receive_calls;
    readonly = (uintptr_t)control;
    assert(inet_message(&file, (uintptr_t)&message, message, MSG_PEEK, true, 1, &result) == -LINUX_EFAULT);
    assert(netlink_receive_calls == received && !byte);
    readonly = 0;
#endif
    netlink_credentials_fixture = netlink_pktinfo_fixture = false;
    assert(!allocations);
    puts("PASS netlink packet info: group indices, optional source, credentials, truncation and output faults");
}

/** @brief Keep interface ioctl dispatch in the socket's retained creating scope. */
static void check_interface_ioctl_scope(void)
{
    assert(!allocations);
    struct net *creating, *receiving;
    creating = copy_net_ns(CLONE_NEWNET, NULL, NULL);
    assert(!IS_ERR(creating));
    receiving = copy_net_ns(CLONE_NEWNET, NULL, NULL);
    assert(!IS_ERR(receiving));
    peers[0].net_ns = get_net(creating);
    put_net(creating);
    namespaces.net_ns = receiving;
    struct ifreq request = {0};
    for (unsigned i = 0; i < 2; ++i) {
        interface_ioctl_scope = i ? NULL : creating;
        interface_ioctl_request = SIOCGIFINDEX;
        interface_ioctl_address = (uintptr_t)&request;
        interface_ioctl_expected = true;
        assert(task_socket_ioctl(&endpoints[i], SIOCGIFINDEX, (uintptr_t)&request) ==
               -LINUX_EOPNOTSUPP);
        assert(!interface_ioctl_expected);
    }
    put_net(peers[0].net_ns);
    peers[0].net_ns = NULL;
    namespaces.net_ns = NULL;
    put_net(receiving);
    interface_ioctl_scope = NULL;
    net_namespace_reap();
    assert(!allocations);
    puts("PASS UNIX interface ioctl dispatch: moved caller and retained socket network scope");
}

/** @brief Check socket identity and the Linux-width copyout contract. */
static void check_socket_cookie(void)
{
    uint64_t values[2] = {0, UINT64_MAX};
    socklen_t size = sizeof(values[0]) - 1;
    assert(socket_cookie_out(&current, &endpoints[0], (uintptr_t)values,
                             (uintptr_t)&size) == -LINUX_EINVAL);
    assert(!endpoints[0].socket_cookie && !values[0]);
    size = sizeof(values);
    assert(socket_cookie_out(&current, &endpoints[0], 0,
                             (uintptr_t)&size) == -LINUX_EFAULT);
    assert(!endpoints[0].socket_cookie && size == sizeof(values));
    assert(!socket_cookie_out(&current, &endpoints[0], (uintptr_t)values,
                              (uintptr_t)&size));
    assert(size == sizeof(values[0]) && values[0] && values[1] == UINT64_MAX);
    assert(!socket_cookie_out(&current, &endpoints[0], (uintptr_t)&values[1],
                              (uintptr_t)&size));
    assert(values[0] == values[1]);
    assert(!socket_cookie_out(&current, &endpoints[1], (uintptr_t)&values[1],
                              (uintptr_t)&size));
    assert(values[1] && values[0] != values[1]);
}

int main(void)
{
    current.kind = TASK_KIND_USER;
    current.pid = current.tgid = 10;
    current.uid = current.gid = 100;
    current.state = TASK_READY;
    for (unsigned i = 0; i < 2; ++i) {
        peers[i] = (struct unix_socket){.used = 1, .refs = 1, .handle = i + 1,
            .type = SOCK_DGRAM, .state = UNIX_SOCKET_CONNECTED, .peer_handle = 2 - i,
            .receive_timeout = UINT64_MAX, .send_timeout = UINT64_MAX};
        endpoints[i] = (struct task_file){.used = 1, .filp.f_count = ATOMIC_LONG_INIT(1), .aux = i + 1,
            .flags = TASK_FILE_FLAG_SOCKET | TASK_FILE_FLAG_SOCKET_UNIX | RELIEFOS_O_RDWR};
    }
    check_interface_ioctl_scope();
    check_unix_reuseaddr();
    check_unix_timestamps();
    /* Linux imports the outgoing header before blocking. A changed user
     * msg_name must not redirect or fault the already suspended send. */
    char snapshot_data[]="pin",snapshot_received[4]={0};
    struct iovec snapshot_vector={snapshot_data,3},snapshot_read={snapshot_received,4};
    struct msghdr snapshot_header={.msg_iov=&snapshot_vector,.msg_iovlen=1};
    struct trap_frame snapshot_frame={.rax=LINUX_SYS_SENDMSG,.rdi=3,.rsi=(uintptr_t)&snapshot_header};
    current.syscall_file=&endpoints[0];peers[1].packet_count=10;
    struct socket_message_result snapshot_result;
    task_lookup_scope_begin(&current,&snapshot_frame);
    assert(task_socket_message(&current,&endpoints[0],(uintptr_t)&snapshot_header,0,false,false,&snapshot_result)==KERNEL_SYSCALL_BLOCKED);
    snapshot_header.msg_name=(void *)1;snapshot_header.msg_namelen=110;
    peers[1].packet_count=0;current.state=TASK_READY;
    task_lookup_scope_begin(&current,&snapshot_frame);
    assert(task_socket_message(&current,&endpoints[0],(uintptr_t)&snapshot_header,0,false,false,&snapshot_result)==3);
    task_lookup_scope_cancel(&current);
    struct mmsghdr snapshot_receive={.msg_hdr={.msg_iov=&snapshot_read,.msg_iovlen=1}};
    assert(batch(true,&snapshot_receive,1,MSG_DONTWAIT)==1 && !memcmp(snapshot_received,"pin",3));
    assert(!peers[1].packet_count && !allocations);
    struct iovec maximum_vectors[1024]={0};
    struct msghdr maximum_header={.msg_iov=maximum_vectors,.msg_iovlen=1024};
    assert(task_socket_message(&current,&endpoints[0],(uintptr_t)&maximum_header,0,false,false,&snapshot_result)==0);
    assert(batch(true,&snapshot_receive,1,MSG_DONTWAIT)==1 && !peers[1].packet_count && !allocations);
    char payload[3][4] = {"one", "two", "end"}, buffer[3][4] = {{0}};
    struct iovec tx[3], rx[3];
    struct mmsghdr sends[3] = {0}, receives[3] = {0};
    for (unsigned i = 0; i < 3; ++i) {
        tx[i] = (struct iovec){payload[i], 3}; rx[i] = (struct iovec){buffer[i], 4};
        sends[i].msg_hdr.msg_iov = &tx[i]; sends[i].msg_hdr.msg_iovlen = 1;
        receives[i].msg_hdr.msg_iov = &rx[i]; receives[i].msg_hdr.msg_iovlen = 1;
    }
    assert(batch(false, sends, 3, MSG_NOSIGNAL) == 3 && peers[1].packet_count == 3);
    assert(batch(true, receives, 3, MSG_DONTWAIT) == 3 && !peers[1].packet_count);
    for (unsigned i = 0; i < 3; ++i) assert(receives[i].msg_len == 3 && !memcmp(payload[i], buffer[i], 3));
    assert(batch(true, receives, 3, MSG_DONTWAIT) == -LINUX_EAGAIN);
    assert(batch(false, sends, 1, MSG_NOSIGNAL) == 1);
    assert(batch(true, receives, 3, MSG_WAITFORONE) == 1 && !current.mmsg.active);
    assert(batch(false, sends, 1, MSG_NOSIGNAL) == 1);
    assert(batch(true, receives, 3, 0) == KERNEL_SYSCALL_BLOCKED && current.mmsg.count == 1);
    /* Another task sends two packets while this receive batch is suspended. */
    struct socket_message_result result;
    assert(task_socket_message(&current, &endpoints[0], (uintptr_t)&sends[1], MSG_NOSIGNAL, false, false, &result) == 3);
    assert(task_socket_message(&current, &endpoints[0], (uintptr_t)&sends[2], MSG_NOSIGNAL, false, false, &result) == 3);
    assert(batch(true, receives, 3, 0) == 3 && !current.mmsg.active);
    readonly = (uintptr_t)&receives[0].msg_len;
    assert(batch(false, sends, 1, MSG_NOSIGNAL) == 1);
    assert(batch(true, receives, 1, MSG_DONTWAIT) == -LINUX_EFAULT && !peers[1].packet_count);
    readonly = 0;
    assert(batch(false, sends, 1, MSG_NOSIGNAL) == 1);
    readonly = (uintptr_t)&receives[0].msg_hdr.msg_flags;
    assert(batch(true, receives, 1, MSG_DONTWAIT) == -LINUX_EFAULT && !peers[1].packet_count);
    readonly = 0;
    /* Data copy faults consume datagrams, but MSG_PEEK keeps them queued. */
    assert(batch(false, sends, 1, MSG_NOSIGNAL) == 1);
    readonly = (uintptr_t)rx[0].iov_base;
    assert(batch(true, receives, 1, MSG_DONTWAIT | MSG_PEEK) == -LINUX_EFAULT && peers[1].packet_count == 1);
    assert(batch(true, receives, 1, MSG_DONTWAIT) == -LINUX_EFAULT && !peers[1].packet_count);
    readonly = 0;
    void *good_buffer = rx[0].iov_base;
    rx[0].iov_base = (void *)1;
    assert(batch(false, sends, 1, MSG_NOSIGNAL) == 1);
    assert(batch(true, receives, 1, MSG_DONTWAIT) == -LINUX_EFAULT && !peers[1].packet_count);
    rx[0].iov_base = good_buffer;
    passed = (struct task_file){.used = 1, .filp.f_count = ATOMIC_LONG_INIT(1)};
    unsigned char ancillary[CMSG_SPACE(sizeof(int))] __attribute__((aligned(8))) = {0};
    struct cmsghdr *header = (void *)ancillary;
    *header = (struct cmsghdr){CMSG_LEN(sizeof(int)), SOL_SOCKET, SCM_RIGHTS};
    int fd = 5;
    memcpy(CMSG_DATA(header), &fd, sizeof(fd));
    sends[0].msg_hdr.msg_control = ancillary; sends[0].msg_hdr.msg_controllen = sizeof(ancillary);
    assert(batch(false, sends, 1, MSG_NOSIGNAL) == 1 && file_count(&passed.filp) == 2 && passed.scm_references == 1);
    unsigned char control[32] __attribute__((aligned(8)));
    receives[0].msg_hdr.msg_control = control; receives[0].msg_hdr.msg_controllen = sizeof(control);
    assert(batch(true, receives, 1, MSG_CMSG_CLOEXEC) == 1);
    header = (void *)control;
    memcpy(&fd, CMSG_DATA(header), sizeof(fd));
    assert(fd == 6 && received_file == &passed && received_flags == RELIEFOS_FD_CLOEXEC);
    assert(receives[0].msg_hdr.msg_flags & MSG_CMSG_CLOEXEC);
    assert(file_count(&passed.filp) == 2 && !passed.scm_references);
    clear_received_file();
    assert(file_count(&passed.filp) == 1 && !allocations);
    /* A stream batch stops after a short send and retains the unsent slots. */
    peers[0].type = peers[1].type = SOCK_STREAM;
    peers[1].receive_lowwater = 1;
    peers[0].rx_read = peers[0].rx_written = peers[1].rx_read = peers[1].rx_written = 0;
    char large[UNIX_SOCKET_RX_CAP + 64] = {0};
    tx[0] = (struct iovec){large, sizeof(large)};
    sends[0].msg_hdr.msg_control = NULL; sends[0].msg_hdr.msg_controllen = 0;
    assert(batch(false, sends, 3, MSG_NOSIGNAL) == 1);
    assert(sends[0].msg_len == UNIX_SOCKET_RX_CAP - 1);
    char drained[UNIX_SOCKET_RX_CAP];
    rx[0] = (struct iovec){drained, sizeof(drained)};
    receives[0].msg_hdr.msg_control = NULL; receives[0].msg_hdr.msg_controllen = 0;
    assert(batch(true, receives, 1, MSG_DONTWAIT) == 1);
    assert(receives[0].msg_len == UNIX_SOCKET_RX_CAP - 1 && !allocations);
    tx[0] = (struct iovec){payload[0], 3};
    rx[0] = (struct iovec){buffer[0], sizeof(buffer[0])};
    receives[0].msg_hdr.msg_control = control;
    receives[0].msg_hdr.msg_controllen = sizeof(control);
    assert(batch(false, sends, 1, MSG_NOSIGNAL) == 1);
    assert(batch(true, receives, 1, MSG_WAITALL | MSG_CMSG_CLOEXEC) == KERNEL_SYSCALL_BLOCKED);
    assert(current.socket_receive_done == 3 && receives[0].msg_hdr.msg_controllen == sizeof(control));
    peers[0].shutdown_write = 1;
    assert(batch(true, receives, 1, MSG_WAITALL | MSG_CMSG_CLOEXEC) == 1);
    assert(receives[0].msg_len == 3 && receives[0].msg_hdr.msg_controllen == 0);
    assert(receives[0].msg_hdr.msg_flags == MSG_CMSG_CLOEXEC && !allocations);
    assert(!current.socket_receive_file && file_count(&endpoints[1].filp) == 1);
    peers[0].shutdown_write = 0;
    peers[1].receive_timeout = 1;
    current.socket_io_deadline = 0;
    receives[0].msg_hdr.msg_controllen = sizeof(control);
    assert(batch(false, sends, 1, MSG_NOSIGNAL) == 1);
    assert(batch(true, receives, 1, MSG_WAITALL | MSG_CMSG_CLOEXEC) == KERNEL_SYSCALL_BLOCKED);
    current.socket_io_deadline = time_ticks();
    assert(batch(true, receives, 1, MSG_WAITALL | MSG_CMSG_CLOEXEC) == 1);
    assert(receives[0].msg_len == 3 && receives[0].msg_hdr.msg_controllen == 0);
    assert(receives[0].msg_hdr.msg_flags == MSG_CMSG_CLOEXEC && !allocations);
    /* PTY rights use the same queue ownership as ordinary files. */
    unsigned char pty_control[CMSG_SPACE(sizeof(int))] = {0};
    struct cmsghdr *pty_header = (void *)pty_control;
    *pty_header = (struct cmsghdr){.cmsg_len = CMSG_LEN(sizeof(int)),
        .cmsg_level = SOL_SOCKET, .cmsg_type = SCM_RIGHTS};
    passed_pty = (struct task_file){
        .used = 1, .filp.f_count = ATOMIC_LONG_INIT(1), .node.type = RELIEFOS_FS_TYPE_DEVICE,
    };
    int input_fd = 0;
    memcpy(CMSG_DATA(pty_header), &input_fd, sizeof(input_fd));
    struct msghdr pty_message = {.msg_control = pty_control, .msg_controllen = sizeof(pty_control)};
    struct unix_rights *held = NULL;
    struct ucred credential;
    bool explicit;
    assert(unix_message_rights(&current, &pty_message, &held, &credential, &explicit) == 0);
    assert(held && held->count == 1 && held->files[0] == &passed_pty && file_count(&passed_pty.filp) == 2);
    unix_rights_free(held);
    assert(file_count(&passed_pty.filp) == 1 && !allocations);
    input_fd = 12345;
    memcpy(CMSG_DATA(pty_header), &input_fd, sizeof(input_fd));
    assert(unix_message_rights(&current, &pty_message, &held, &credential, &explicit) == -LINUX_EBADF);
    assert(!held && file_count(&passed_pty.filp) == 1 && !allocations);
    input_fd = 0;
    memcpy(CMSG_DATA(pty_header), &input_fd, sizeof(input_fd));
    sends[0].msg_hdr.msg_control = pty_control;
    sends[0].msg_hdr.msg_controllen = sizeof(pty_control);
    receives[0].msg_hdr.msg_control = control;
    receives[0].msg_hdr.msg_controllen = sizeof(control);
    assert(batch(false, sends, 1, MSG_NOSIGNAL) == 1 && file_count(&passed_pty.filp) == 2);
    assert(batch(true, receives, 1, MSG_DONTWAIT | MSG_CMSG_CLOEXEC) == 1);
    int received_pty;
    memcpy(&received_pty, CMSG_DATA((struct cmsghdr *)control), sizeof(received_pty));
    assert(received_pty == 6 && received_file == &passed_pty && received_flags == RELIEFOS_FD_CLOEXEC);
    assert(file_count(&passed_pty.filp) == 2 && !passed_pty.scm_references);
    clear_received_file();
    assert(file_count(&passed_pty.filp) == 1 && !allocations);
    current.uid = current.euid = current.suid = 0;
    current.gid = current.egid = current.sgid = 0;
    const struct { uint64_t caps; struct ucred sent; int error; } credential_cases[] = {
        {0, {10, 1234, 0}, -LINUX_EPERM},
        {0, {10, 0, 1234}, -LINUX_EPERM},
        {0, {1234, 0, 0}, -LINUX_EPERM},
        {1ULL << CAP_SETUID, {10, 1234, 0}, 0},
        {1ULL << CAP_SETGID, {10, 0, 1234}, 0},
        {1ULL << CAP_SETUID, {10, 0, 1234}, -LINUX_EPERM},
        {1ULL << CAP_SETGID, {10, 1234, 0}, -LINUX_EPERM},
        {1ULL << CAP_SYS_ADMIN, {1234, 0, 0}, -LINUX_ESRCH},
        {UINT64_MAX, {10, UINT32_MAX, 0}, -LINUX_EINVAL},
    };
    for (unsigned i = 0; i < sizeof(credential_cases) / sizeof(credential_cases[0]); ++i) {
        char cmsg[CMSG_SPACE(sizeof(struct ucred))] = {0};
        struct cmsghdr *h = (void *)cmsg;
        *h = (struct cmsghdr){.cmsg_len = CMSG_LEN(sizeof(struct ucred)),
            .cmsg_level = SOL_SOCKET, .cmsg_type = SCM_CREDENTIALS};
        memcpy(CMSG_DATA(h), &credential_cases[i].sent, sizeof(struct ucred));
        struct msghdr m = {.msg_control = cmsg, .msg_controllen = sizeof(cmsg)};
        current.cap_effective = credential_cases[i].caps;
        assert(unix_message_rights(&current, &m, &held, &credential, &explicit) == credential_cases[i].error);
        assert(!held && !allocations);
    }
    check_socket_cookie();
    check_unix_stream_outq();
    check_namespace_credentials();
    check_netlink_packet_info();
    puts("PASS actual Unix mmsg: packet boundaries, WAITFORONE, blocking resume, length faults, SCM_RIGHTS references/CLOEXEC");
    return 0;
}

/* Real counted UNIX address parsing runs in this fixture. Only filesystem
 * endpoint resolution is outside its scope and must abort if ever reached;
 * actual inode/DAC/bind cases live in mount_backend_test and the native probe. */
int syscall_unix_path(struct mnt_namespace *ns,struct task_struct *task,const char *name,
                          int mode,struct path *out)
{ (void)ns;(void)task;(void)name;(void)mode;(void)out;abort(); }

/* These socket/return fixtures never create an executable guard. Scope
 * cancellation must not cross this absent inode backend with a live guard. */
void storage_inode_allow_write(struct storage_inode_ref *inode){assert(!inode);}
int storage_inode_put(struct storage_inode_ref *inode){assert(!inode);return 0;}
