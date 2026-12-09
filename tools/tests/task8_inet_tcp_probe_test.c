/* SPDX-License-Identifier: Apache-2.0 */
/** @file
 * @brief Real TCP receive probe distinguishes empty, EOF, data, and SO_ERROR.
 * The network and probe code are production-linked; NIC and swap are modeled.
 */
#include <string.h>
#define main inherited_task8_tcp_state_main
#include "tcp_state_test.c"
#undef main
#include <reliefnt/swap.h>

static uintptr_t blocked_byte;
static struct task_file tcp_file;
struct task_file *task_file_for_io(struct task *task,int fd)
{ assert(task==&current_task && fd==3);return &tcp_file; }
int user_copy_from_task(struct task *task, void *out, uint64_t address, uint64_t length)
{
    assert(task == &current_task && user_range_ok(address, length));
    memcpy(out, (const void *)(uintptr_t)address, length);
    return 0;
}
int user_copy_to_task(struct task *task, uint64_t address, const void *bytes, uint64_t length)
{
    assert(task == &current_task && user_range_writable(address, length));
    memcpy((void *)(uintptr_t)address, bytes, length);
    return 0;
}
int swap_prepare_user_range(struct task *task,uint64_t address,uint64_t length,bool writing)
{
    assert(task==&current_task);
    (void)writing;
    return blocked_byte && address<=blocked_byte && blocked_byte-address<length ? SWAP_STORAGE_CONTENDED : 0;
}
/** @brief Copy a fixed option operand through the modeled resident user boundary. */
int task_lookup_user_bytes(struct task *task, uint64_t address, uint32_t length,
                           struct task_user_text *out)
{
    int result = swap_prepare_user_range(task, address, length, false);
    if (result == SWAP_STORAGE_CONTENDED) return KERNEL_SYSCALL_SWAP_CONTENDED;
    if (!user_range_ok(address, length)) return -LINUX_EFAULT;
    char *copy = kernel_malloc(length);
    if (!copy) return -LINUX_ENOMEM;
    memcpy(copy, (const void *)(uintptr_t)address, length);
    *out = (struct task_user_text){.text = copy, .allocation = copy};
    return 0;
}
int task_udp_recv_staged(struct task_file *file,void *data,uint32_t length,uint32_t flags,struct sockaddr_in *source)
{ (void)file;(void)data;(void)length;(void)flags;(void)source;abort(); }
int task_packet_recv_staged(struct task_file *file,void *data,uint32_t length,uint32_t flags,void *source,uint32_t *source_length)
{ (void)file;(void)data;(void)length;(void)flags;(void)source;(void)source_length;abort(); }

/* Drive the actual socket syscall rollback after endpoint creation. */
int task_allocate_fd(struct task *task, int minimum, struct task_file **out)
{
    assert(task == &current_task && minimum == 0);
    (void)out;
    return -LINUX_EMFILE;
}

static void test_tcp_fd_creation_rollback(void)
{
    struct net_namespace *ns;
    assert(!net_namespace_create(NULL, &ns));
    current_task.net_ns = ns;
    int baseline = buffers;
    for (unsigned i = 0; i < 2; ++i) {
        int family = i ? AF_INET6 : AF_INET;
        assert(syscall_socket_dispatch(__NR_socket, family, SOCK_STREAM, 0, 0, 0, 0) == -LINUX_EMFILE);
        assert(buffers == baseline && !net_sockets && ns->references == 1);
        for (int failure = 0; failure < 3; ++failure) {
            allocation_fail_after = failure;
            assert(syscall_socket_dispatch(__NR_socket, family, SOCK_STREAM, 0, 0, 0, 0) == -LINUX_ENOMEM);
            allocation_fail_after = -1;
            assert(buffers == baseline && !net_sockets && ns->references == 1);
        }
    }
    current_task.net_ns = NULL;
    net_namespace_put(ns);
    assert(!buffers);
    puts("PASS TCP IPv4/IPv6 syscall ENOMEM and EMFILE immediately restore references, buffers and registry");
}

/** @brief Exercise TCP SOL_IP through the native socket syscall frontdoor. */
static void test_tcp_ipv4_option_frontdoor(struct net_socket *socket)
{
    for (unsigned family = 0; family < 2; ++family) {
        socket->ipv6 = family != 0;
        int index = NET_IF_LOOPBACK;
        current_task.cap_effective |= 1ULL << CAP_NET_RAW;
        assert(!syscall_socket_dispatch(__NR_setsockopt, 3, SOL_SOCKET, SO_BINDTOIFINDEX,
                                        (uintptr_t)&index, sizeof(index), 0));
        index = -1;
        uint32_t index_length = sizeof(index);
        assert(!syscall_socket_dispatch(__NR_getsockopt, 3, SOL_SOCKET, SO_BINDTOIFINDEX,
                                        (uintptr_t)&index, (uintptr_t)&index_length, 0));
        assert(index == NET_IF_LOOPBACK && index_length == sizeof(index));
        index = 99;
        assert(!syscall_socket_dispatch(__NR_setsockopt, 3, SOL_SOCKET, SO_BINDTOIFINDEX,
                                        (uintptr_t)&index, sizeof(index), 0));
        index = 0;
        assert(!syscall_socket_dispatch(__NR_setsockopt, 3, SOL_SOCKET, SO_BINDTOIFINDEX,
                                        (uintptr_t)&index, sizeof(index), 0));
        int ttl = 241;
        assert(!syscall_socket_dispatch(__NR_setsockopt, 3, SOL_IP, IP_TTL,
                                        (uintptr_t)&ttl, sizeof(ttl), 0));
        unsigned char short_value[3] = {73, 0xaa, 0xbb};
        assert(!syscall_socket_dispatch(__NR_setsockopt, 3, SOL_IP, IP_TTL,
                                        (uintptr_t)short_value, sizeof(short_value), 0));
        uint32_t length = sizeof(short_value);
        memset(short_value, 0xcc, sizeof(short_value));
        assert(!syscall_socket_dispatch(__NR_getsockopt, 3, SOL_IP, IP_TTL,
                                        (uintptr_t)short_value, (uintptr_t)&length, 0));
        assert(length == 1 && short_value[0] == 73 && short_value[1] == 0xcc);
        int modes[] = {IP_PKTINFO, IP_RECVTTL, IP_MTU_DISCOVER};
        for (unsigned i = 0; i < sizeof(modes) / sizeof(modes[0]); ++i) {
            int value = i == 2 ? IP_PMTUDISC_PROBE : 1;
            assert(!syscall_socket_dispatch(__NR_setsockopt, 3, SOL_IP, modes[i],
                                            (uintptr_t)&value, sizeof(value), 0));
            int actual = -1;
            length = sizeof(actual);
            assert(!syscall_socket_dispatch(__NR_getsockopt, 3, SOL_IP, modes[i],
                                            (uintptr_t)&actual, (uintptr_t)&length, 0));
            assert(actual == value && length == sizeof(actual));
        }
        ttl = 256;
        assert(syscall_socket_dispatch(__NR_setsockopt, 3, SOL_IP, IP_TTL,
                                        (uintptr_t)&ttl, sizeof(ttl), 0) == -LINUX_EINVAL);
        length = sizeof(ttl);
        assert(!syscall_socket_dispatch(__NR_getsockopt, 3, SOL_IP, IP_TTL,
                                        (uintptr_t)&ttl, (uintptr_t)&length, 0));
        assert(ttl == 73);
        assert(syscall_socket_dispatch(__NR_setsockopt, 3, SOL_IP, IP_TTL,
                                        (uintptr_t)&ttl, 0, 0) == -LINUX_EINVAL);
    }
    socket->ipv6 = false;
    puts("PASS native and mapped TCP SOL_IP scalar sizes, TTL, receive options and PMTU");
}

int main(void)
{
    current_task.kind=TASK_KIND_USER;current_task.pid=7;
    test_tcp_fd_creation_rollback();
    struct net_socket *socket=net_socket_alloc(NULL, 7,1000,true);assert(socket);
    socket->state=RELIEFOS_NET_TCP_ESTABLISHED;
    struct task_file *file=&tcp_file;
    *file=(struct task_file){.flags=TASK_FILE_FLAG_SOCKET|TASK_FILE_FLAG_SOCKET_INET|RELIEFOS_O_NONBLOCK,
                             .aux=socket->handle};
    test_tcp_ipv4_option_frontdoor(socket);
    uint32_t count=99;char out[16]={0};blocked_byte=(uintptr_t)out;
    assert(inet_receive_probe(file,sizeof(out),0,&count)==-LINUX_EAGAIN);
    socket->rx_head=0;socket->rx_len=3;memcpy(socket->rx,"abc",3);blocked_byte=(uintptr_t)out+3;
    assert(inet_receive_probe(file,sizeof(out),0,&count)==3 && count==3 && socket->rx_len==3);
    assert(!socket_user_prepare(&current_task,(uintptr_t)out,count,true));
    assert(task_inet_recv(file,out,count,0)==3 && !memcmp(out,"abc",3) && !socket->rx_len);
    socket->fin_received=true;blocked_byte=(uintptr_t)out;
    assert(!inet_receive_probe(file,sizeof(out),0,&count) && !count);
    socket->fin_received=false;socket->rx_len=1;socket->rx[0]='x';socket->rx_head=0;
    socket->error=LINUX_ECONNRESET;
    assert(inet_receive_probe(file,sizeof(out),MSG_TRUNC,&count)==-LINUX_EOPNOTSUPP);
    assert(socket->error==LINUX_ECONNRESET && socket->rx_len==1);
    assert(inet_receive_probe(file,sizeof(out),0,&count)==-LINUX_ECONNRESET);
    assert(!socket->error && socket->rx_len==1);
    socket->rx_len=0;current_task.socket_receive_file=file;blocked_byte=(uintptr_t)out;
    assert(syscall_socket_dispatch(__NR_recvfrom,3,(uintptr_t)out,sizeof(out),0,0,0)==-LINUX_EAGAIN);
    socket->rx_len=3;socket->rx_head=0;memcpy(socket->rx,"xyz",3);
    blocked_byte=(uintptr_t)out+3;
    assert(syscall_socket_dispatch(__NR_recvfrom,3,(uintptr_t)out,sizeof(out),MSG_PEEK,0,0)==3);
    assert(!memcmp(out,"xyz",3) && socket->rx_len==3);
    blocked_byte=(uintptr_t)out;
    assert(syscall_socket_dispatch(__NR_recvfrom,3,(uintptr_t)out,sizeof(out),0,0,0)==KERNEL_SYSCALL_SWAP_CONTENDED);
    assert(socket->rx_len==3);blocked_byte=0;
    assert(syscall_socket_dispatch(__NR_recvfrom,3,(uintptr_t)out,sizeof(out),0,0,0)==3);
    assert(!socket->rx_len && !memcmp(out,"xyz",3));
    socket->fin_received=true;blocked_byte=(uintptr_t)out;
    assert(!syscall_socket_dispatch(__NR_recvfrom,3,(uintptr_t)out,sizeof(out),0,0,0));
    current_task.socket_receive_file=NULL;
    socket->fin_received = false;
    socket->rx_head = 0;
    socket->rx_len = socket->rx_bytes = 3;
    memcpy(socket->rx, "abc", 3);
    file->flags &= ~RELIEFOS_O_NONBLOCK;
    blocked_byte = 0;
    assert(syscall_socket_dispatch(__NR_recvfrom, 3, (uintptr_t)out, 6, MSG_WAITALL, 0, 0) == KERNEL_SYSCALL_BLOCKED);
    assert(current_task.socket_receive_done == 3 && !memcmp(out, "abc", 3) && !socket->rx_len);
    socket->rx_len = 3;
    socket->rx_bytes += 3;
    memcpy(socket->rx + socket->rx_head, "def", 3);
    blocked_byte = (uintptr_t)out + 3;
    assert(syscall_socket_dispatch(__NR_recvfrom, 3, (uintptr_t)out, 6, MSG_WAITALL, 0, 0) == KERNEL_SYSCALL_SWAP_CONTENDED);
    assert(current_task.socket_receive_done == 3 && socket->rx_len == 3);
    blocked_byte = 0;
    socklen_t peer_length = 16;
    char peer[16];
    assert(syscall_socket_dispatch(__NR_recvfrom, 3, (uintptr_t)out, 6, MSG_WAITALL,
                                  (uintptr_t)peer, (uintptr_t)&peer_length) == 6);
    assert(!current_task.socket_receive_done && !socket->rx_len && !memcmp(out, "abcdef", 6));
    assert(peer_length == 0);
    net_socket_clear(socket);assert(!buffers);
    puts("PASS real TCP peek readiness, EOF, short prefix and error consumption");return 0;
}
