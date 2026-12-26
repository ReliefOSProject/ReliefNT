/* Exercise real INET vector dispatch and UDP queues with swap contention. */
#define TASK8_INET_READY_TEST 1
#define IPV6_TRANSPORT_FIXTURE 1
#include "task8_inet_message_user_test.c"
#include <reliefnt/pty.h>
#define sockets packet_sockets
#include "../../net/socket/packet.c"
#undef sockets

static const struct in6_addr loop6={.s6_addr={0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1}};
void kernel_poll_readiness_notify(void) {}
uint32_t net_ipv6_addresses(struct net_namespace *ns, struct net_ipv6_address *out,uint32_t capacity)
{ (void)ns; if(capacity)out[0]=(struct net_ipv6_address){.address=loop6,.ifindex=1};return 1; }
int net_ipv6_route(struct net_namespace *ns, const struct in6_addr *destination,uint32_t scope,
                   const struct in6_addr *bound,struct net_ipv6_path *path)
{
    (void)ns;
    if(memcmp(destination,&loop6,16) || (scope && scope!=1))return -LINUX_ENETUNREACH;
    *path=(struct net_ipv6_path){.source=udp6_any(bound) ? loop6 : *bound,
        .destination=*destination,.ifindex=1,.mtu=65536};return 0;
}
uint16_t net_ipv6_checksum(const struct in6_addr *source,const struct in6_addr *destination,
                           uint8_t protocol,const void *data,uint32_t length)
{
    uint32_t sum=0;const uint8_t *parts[]={source->s6_addr,destination->s6_addr,data};
    uint32_t lengths[]={16,16,length};
    for(unsigned p=0;p<3;++p)for(uint32_t i=0;i<lengths[p];i+=2)
        sum+=(uint32_t)parts[p][i]*256+(i+1<lengths[p] ? parts[p][i+1] : 0);
    sum+=(length>>16)+(length&0xffff)+protocol;
    while(sum>>16)sum=(sum&0xffff)+(sum>>16);
    return (uint16_t)~sum;
}
int net_ipv6_output(struct net_namespace *ns, const struct net_ipv6_path *path,uint8_t protocol,const void *data,
                    uint32_t length,int hops,uint32_t flowinfo,bool df,bool multicast_loop)
{
    (void)flowinfo;(void)df;(void)multicast_loop;const uint8_t *p=data;
    assert(protocol==17 && length>=8 && !net_ipv6_checksum(&path->source,&path->destination,protocol,data,length));
    assert(net_udp6_input(ns, &path->source,&path->destination,(p[0]<<8)|p[1],(p[2]<<8)|p[3],
                          p+8,length-8,path->ifindex,hops<0 ? 64 : (uint8_t)hops));
    return (int)length;
}
int net_ipv6_multicast_change(struct net_namespace *ns, const struct in6_addr *address,uint32_t ifindex,int delta)
{ (void)ns; (void)address;(void)ifindex;(void)delta;return 0; }
bool net_interface_ready(void) { return true; }
const uint8_t *e1000_mac(void) { static const uint8_t mac[6]; return mac; }
const uint8_t *netdev_mac(uint32_t index) { (void)index; return e1000_mac(); }
int netdev_send(uint32_t index, const void *frame, uint32_t length)
{ (void)index; (void)frame; (void)length; abort(); }
int net_ipv4_send_raw_on(struct net_namespace *ns, uint32_t index, uint32_t destination,
    uint32_t source, uint8_t protocol, bool hdrincl, const void *data, uint32_t length)
{ (void)ns; (void)index; (void)destination; (void)source; (void)protocol;
  (void)hdrincl; (void)data; (void)length; abort(); }
void net_tcp6_error_on(struct net_namespace *ns, uint32_t index, const struct in6_addr *source,
    const struct in6_addr *destination, uint16_t source_port, uint16_t destination_port,
    int error, uint32_t mtu)
{ (void)ns; (void)index; (void)source; (void)destination; (void)source_port;
  (void)destination_port; (void)error; (void)mtu; abort(); }

int file_can_read(const struct task_file *file) { return file != NULL; }
int file_can_write(const struct task_file *file) { return file != NULL; }

/* The scalar fallback is only reached by the old, incorrect vector path. */
int64_t syscall_io_write(uint64_t fd, uint64_t address, uint64_t length)
{
    int prep=swap_prepare_user_range(&current,address,length,false);
    if(prep==SWAP_STORAGE_CONTENDED)return KERNEL_SYSCALL_SWAP_CONTENDED;
    if(prep<0)return prep;
    return task_udp_send(&files[fd],(const void *)(uintptr_t)address,length,0,0,0);
}
int64_t syscall_io_read_iter(uint64_t fd, uint64_t address, uint64_t length,
                              enum pty_read_phase *phase)
{
    (void)phase;
    int prep=swap_prepare_user_range(&current,address,length,true);
    if(prep==SWAP_STORAGE_CONTENDED)return KERNEL_SYSCALL_SWAP_CONTENDED;
    if(prep<0)return prep;
    return task_udp_recv(&files[fd],(void *)(uintptr_t)address,length,0,0,0);
}
int64_t syscall_vector_io(struct task *,uint64_t,uint64_t,uint64_t,uint64_t,uint64_t,uint64_t,uint64_t);
static int64_t vector_call(uint64_t number,int fd,struct iovec *iov,uint64_t count)
{
    struct trap_frame frame={.rax=number,.rdi=(uint64_t)fd,.rsi=(uintptr_t)iov,.rdx=count};
    task_lookup_scope_begin(&current,&frame);
    return syscall_vector_io(&current,number,fd,(uintptr_t)iov,count,0,0,0);
}

/** @brief Enter the production native-message path with an owned UDP descriptor. */
static int64_t message_call(int fd, struct msghdr *message, uint32_t flags, bool receiving)
{
    struct trap_frame frame = {.rax = receiving ? __NR_recvmsg : __NR_sendmsg,
        .rdi = (uint64_t)fd, .rsi = (uintptr_t)message, .rdx = flags};
    struct socket_message_result result = {0};
    task_lookup_scope_begin(&current, &frame);
    return task_socket_message(&current, &files[fd], (uintptr_t)message,
                               flags, receiving, false, &result);
}

/** @brief Verify real raw/ping recvmsg error metadata and swap-safe consumption. */
static void test_packet6_error_recvmsg(void)
{
    unsigned baseline = allocations;
    current.cap_effective |= 1ULL << CAP_NET_RAW;
    for (unsigned variant = 0; variant < 2; ++variant) {
        int fd = (int)syscall_packet(__NR_socket, AF_INET6,
            (variant ? SOCK_DGRAM : SOCK_RAW) | SOCK_NONBLOCK, IPPROTO_ICMPV6, 0, 0, 0);
        assert(fd >= 0);
        int enabled = 1;
        assert(!syscall_packet(__NR_setsockopt, fd, SOL_IPV6, IPV6_RECVERR,
            (uintptr_t)&enabled, sizeof(enabled), 0));
        struct sockaddr_in6 local = {.sin6_family = AF_INET6, .sin6_addr = loop6,
            .sin6_port = swap16(55303)};
        assert(!syscall_packet(__NR_bind, fd, (uintptr_t)&local, sizeof(local), 0, 0, 0));
        uint8_t quote[52] = {0x60};
        quote[6] = IPPROTO_ICMPV6;
        net_put_u16(quote + 4, 12);
        memcpy(quote + 8, &loop6, 16);
        memcpy(quote + 24, &loop6, 16);
        quote[40] = 128;
        net_put_u16(quote + 44, 55303);
        memcpy(quote + 48, "ping", 4);
        struct sock_extended_err error = {.ee_errno = LINUX_EHOSTUNREACH,
            .ee_origin = SO_EE_ORIGIN_ICMP6, .ee_type = 1, .ee_code = 3};
        struct sockaddr_storage offender = {0};
        memcpy(&offender, &local, sizeof(local));
        net_ipv6_socket_extended_error_on(NULL, 1, quote, sizeof(quote), &error, &offender);
        char bytes[16] = {0};
        struct iovec vector = {.iov_base = bytes, .iov_len = sizeof(bytes)};
        union { struct cmsghdr align; unsigned char bytes[80]; } control = {0};
        struct sockaddr_in6 destination = {0};
        struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1,
            .msg_name = &destination, .msg_namelen = sizeof(destination),
            .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes)};
        blocked = (uintptr_t)bytes;
        contended = true;
        assert(message_call(fd, &message, MSG_ERRQUEUE, true) == KERNEL_SYSCALL_SWAP_CONTENDED);
        assert(!bytes[0] && (task_packet_poll(&files[fd], 0) & POLLERR));
        contended = false;
        assert(message_call(fd, &message, MSG_ERRQUEUE | MSG_PEEK, true) == 12);
        assert(!memcmp(bytes, quote + 40, 12) && message.msg_flags == MSG_ERRQUEUE);
        assert(message.msg_namelen == sizeof(destination) && destination.sin6_family == AF_INET6);
        assert(!destination.sin6_port && !memcmp(&destination.sin6_addr, &loop6, 16));
        assert(message.msg_controllen == CMSG_SPACE(sizeof(error) + sizeof(local)));
        const struct cmsghdr *cmsg = (const void *)control.bytes;
        assert(cmsg->cmsg_level == SOL_IPV6 && cmsg->cmsg_type == IPV6_RECVERR);
        assert(!memcmp(control.bytes + CMSG_LEN(0), &error, sizeof(error)));
        assert(!memcmp(control.bytes + CMSG_LEN(sizeof(error)), &local, sizeof(local)));
        assert(message_call(fd, &message, MSG_ERRQUEUE, true) == -LINUX_EAGAIN);
        task_lookup_scope_cancel(&current);
        task_packet_release(&files[fd]);
        files[fd].used = 0;
    }
    current.cap_effective &= ~(1ULL << CAP_NET_RAW);
    blocked = 0;
    assert(allocations == baseline);
    puts("PASS raw/ping recvmsg extended errors with swap-safe probing and native ancillary data");
}

/** @brief Verify native and mapped error controls through swap-aware recvmsg. */
static void test_udp_error_recvmsg(void)
{
    for (unsigned variant = 0; variant < 3; ++variant) {
        bool ipv4 = variant != 1;
        bool socket6 = variant != 0;
        int fd = (int)call(__NR_socket, socket6 ? AF_INET6 : AF_INET,
            SOCK_DGRAM | SOCK_NONBLOCK, 0, 0, 0);
        int enabled = 1;
        assert(!call(__NR_setsockopt, fd, ipv4 ? SOL_IP : SOL_IPV6,
            ipv4 ? IP_RECVERR : IPV6_RECVERR, (uintptr_t)&enabled, sizeof(enabled)));
        struct sockaddr_in local4 = {.sin_family = AF_INET, .sin_port = swap16(55132),
            .sin_addr.s_addr = swap32(0x7f000001)};
        struct sockaddr_in6 local6 = {.sin6_family = AF_INET6, .sin6_port = local4.sin_port,
            .sin6_addr = ipv4 ? udp6_map(0x7f000001) : loop6};
        assert(!call(__NR_bind, fd, socket6 ? (uintptr_t)&local6 : (uintptr_t)&local4,
            socket6 ? sizeof(local6) : sizeof(local4), 0, 0));
        uint8_t quote[52] = {0};
        uint32_t header = ipv4 ? 20 : 40;
        quote[0] = ipv4 ? 0x45 : 0x60;
        if (ipv4) {
            net_put_u16(quote + 2, 32); quote[9] = 17;
            net_put_u32(quote + 12, 0x7f000001); net_put_u32(quote + 16, 0x7f000002);
        } else {
            net_put_u16(quote + 4, 12); quote[6] = 17;
            memcpy(quote + 8, &loop6, 16); memcpy(quote + 24, &loop6, 16);
        }
        net_put_u16(quote + header, 55132); net_put_u16(quote + header + 2, 53);
        net_put_u16(quote + header + 4, 12); memcpy(quote + header + 8, "dns!", 4);
        struct sock_extended_err error = {.ee_errno = LINUX_ECONNREFUSED,
            .ee_origin = ipv4 ? SO_EE_ORIGIN_ICMP : SO_EE_ORIGIN_ICMP6,
            .ee_type = ipv4 ? 3 : 1, .ee_code = ipv4 ? 3 : 4};
        struct sockaddr_storage offender = {0};
        if (ipv4) memcpy(&offender, &local4, sizeof(local4));
        else memcpy(&offender, &local6, sizeof(local6));
        net_udp_error_input(NULL, 1, quote, header + 12, &error, &offender);
        char bytes[8] = {0};
        struct iovec vector = {.iov_base = bytes, .iov_len = sizeof(bytes)};
        union { struct cmsghdr align; unsigned char bytes[80]; } control = {0};
        struct sockaddr_storage destination = {0};
        struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1,
            .msg_name = &destination, .msg_namelen = sizeof(destination),
            .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes)};
        blocked = (uintptr_t)bytes;
        contended = true;
        assert(message_call(fd, &message, MSG_ERRQUEUE, true) == KERNEL_SYSCALL_SWAP_CONTENDED);
        assert(!bytes[0] && udp_from_file(&files[fd])->errors_queued == 1);
        contended = false;
        assert(message_call(fd, &message, MSG_ERRQUEUE | MSG_PEEK, true) == 4);
        assert(!memcmp(bytes, "dns!", 4) && message.msg_flags == MSG_ERRQUEUE);
        uint32_t address_size = socket6 ? sizeof(local6) : sizeof(local4);
        assert(message.msg_namelen == address_size);
        assert(message.msg_controllen == CMSG_SPACE(sizeof(error) + address_size));
        struct cmsghdr *cmsg = (void *)control.bytes;
        assert(cmsg->cmsg_level == (socket6 ? SOL_IPV6 : SOL_IP));
        assert(cmsg->cmsg_type == (socket6 ? IPV6_RECVERR : IP_RECVERR));
        assert(!memcmp(control.bytes + CMSG_LEN(0), &error, sizeof(error)));
        const struct sockaddr *from = (const void *)(control.bytes + CMSG_LEN(sizeof(error)));
        assert(from->sa_family == (socket6 ? AF_INET6 : AF_INET));
        if (socket6) {
            const struct sockaddr_in6 *to = (const void *)&destination;
            const struct sockaddr_in6 *source = (const void *)from;
            assert(to->sin6_port == swap16(53));
            assert(!memcmp(&to->sin6_addr, ipv4 ? &(struct in6_addr){.s6_addr =
                {0,0,0,0,0,0,0,0,0,0,255,255,127,0,0,2}} : &loop6, 16));
            assert(!memcmp(&source->sin6_addr, &local6.sin6_addr, 16));
        } else {
            const struct sockaddr_in *to = (const void *)&destination;
            assert(to->sin_port == swap16(53) && to->sin_addr.s_addr == swap32(0x7f000002));
        }
        task_lookup_scope_cancel(&current);
        message.msg_controllen = sizeof(control.bytes);
        assert(message_call(fd, &message, MSG_ERRQUEUE, true) == -LINUX_EAGAIN);
        task_lookup_scope_cancel(&current);
        net_udp_error_input(NULL, 1, quote, header + 12, &error, &offender);
        message.msg_controllen = CMSG_LEN(2);
        assert(message_call(fd, &message, MSG_ERRQUEUE, true) == 4);
        assert(message.msg_flags == (MSG_ERRQUEUE | MSG_CTRUNC));
        assert(message.msg_controllen == CMSG_LEN(2));
        task_lookup_scope_cancel(&current);
        close_udp(fd);
    }
    puts("PASS UDP recvmsg extended errors for IPv4, IPv6 and mapped IPv6 with swap-safe dequeue and CTRUNC");
}

/** @brief Verify IPv4 recvmsg ancillary encoding and preparation before dequeue. */
static void test_ipv4_recvmsg_metadata(void)
{
    int sender = open_socket(), receiver = open_socket();
    int enabled = 1, ttl = 251;
    assert(!call(__NR_setsockopt, receiver, SOL_IP, IP_PKTINFO, (uintptr_t)&enabled, sizeof(enabled)));
    assert(!call(__NR_setsockopt, receiver, SOL_IP, IP_RECVTTL, (uintptr_t)&enabled, sizeof(enabled)));
    assert(!call(__NR_setsockopt, sender, SOL_IP, IP_TTL, (uintptr_t)&ttl, sizeof(ttl)));
    assert(!call(__NR_setsockopt, receiver, SOL_SOCKET, SO_TIMESTAMP_NEW, (uintptr_t)&enabled, sizeof(enabled)));
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = swap16(55121),
        .sin_addr.s_addr = swap32(0x7f000001)};
    assert(!call(__NR_bind, receiver, (uintptr_t)&to, sizeof(to), 0, 0));
    struct linux_timespec expected;
    assert(!time_clock_get(LINUX_CLOCK_REALTIME, &expected));
    assert(task_udp_send(&files[sender], "meta", 4, 0, (uintptr_t)&to, sizeof(to)) == 4);
    ticks += RELIEFNT_TICK_HZ;
    char output[8] = {0};
    struct iovec vector = {.iov_base = output, .iov_len = sizeof(output)};
    union { struct cmsghdr align; unsigned char bytes[128]; } control = {0};
    struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1,
        .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes)};
    blocked = (uintptr_t)control.bytes + CMSG_SPACE(sizeof(struct in_pktinfo)) + CMSG_SPACE(sizeof(int)) + 4;
    contended = true;
    assert(message_call(receiver, &message, MSG_PEEK, true) == KERNEL_SYSCALL_SWAP_CONTENDED);
    assert(task_udp_available(&files[receiver]) == 4 && !output[0]);
    contended = false;
    assert(message_call(receiver, &message, MSG_PEEK, true) == 4);
    assert(!memcmp(output, "meta", 4) && !message.msg_flags);
    assert(message.msg_controllen == CMSG_SPACE(sizeof(struct in_pktinfo)) + CMSG_SPACE(sizeof(int)) +
                                     CMSG_SPACE(sizeof(struct linux_timeval)));
    struct cmsghdr *header = (void *)control.bytes;
    assert(header->cmsg_level == SOL_IP && header->cmsg_type == IP_PKTINFO);
    struct in_pktinfo packet;
    memcpy(&packet, control.bytes + CMSG_LEN(0), sizeof(packet));
    assert(packet.ipi_ifindex == 1 && packet.ipi_addr.s_addr == swap32(0x7f000001));
    assert(packet.ipi_spec_dst.s_addr == swap32(0x7f000001));
    header = (void *)(control.bytes + CMSG_SPACE(sizeof(packet)));
    int received_ttl;
    memcpy(&received_ttl, (unsigned char *)header + CMSG_LEN(0), sizeof(received_ttl));
    assert(header->cmsg_level == SOL_IP && header->cmsg_type == IP_TTL && received_ttl == 251);
    header = (void *)(control.bytes + CMSG_SPACE(sizeof(packet)) + CMSG_SPACE(sizeof(int)));
    struct linux_timeval timestamp, repeated;
    memcpy(&timestamp, (unsigned char *)header + CMSG_LEN(0), sizeof(timestamp));
    assert(header->cmsg_level == SOL_SOCKET && header->cmsg_type == SO_TIMESTAMP_NEW);
    assert(header->cmsg_len == CMSG_LEN(sizeof(timestamp)) && timestamp.tv_sec == expected.tv_sec);
    assert(timestamp.tv_usec == expected.tv_nsec / 1000);
    message.msg_controllen = sizeof(control.bytes);
    task_lookup_scope_cancel(&current);
    ticks += RELIEFNT_TICK_HZ;
    assert(message_call(receiver, &message, MSG_PEEK, true) == 4);
    memcpy(&repeated, (unsigned char *)header + CMSG_LEN(0), sizeof(repeated));
    assert(!memcmp(&timestamp, &repeated, sizeof(timestamp)) && task_udp_available(&files[receiver]) == 4);
    task_lookup_scope_cancel(&current);
    message.msg_controllen = CMSG_LEN(2);
    assert(message_call(receiver, &message, 0, true) == 4);
    assert(message.msg_flags == MSG_CTRUNC && message.msg_controllen == CMSG_LEN(2));
    assert(task_udp_available(&files[receiver]) == 0);
    task_lookup_scope_cancel(&current);
    close_udp(sender);
    close_udp(receiver);
    puts("PASS IPv4 recvmsg packet info, TTL, timestamp, control truncation and swap-safe PEEK");
}

/** @brief Verify IPv6 late timestamp enable, format switching and stable PEEK. */
static void test_ipv6_timestamp(void)
{
    int sender = (int)call(__NR_socket, AF_INET6, SOCK_DGRAM | SOCK_NONBLOCK, 0, 0, 0);
    int receiver = (int)call(__NR_socket, AF_INET6, SOCK_DGRAM | SOCK_NONBLOCK, 0, 0, 0);
    struct sockaddr_in6 to = {.sin6_family = AF_INET6, .sin6_port = swap16(55124), .sin6_addr = loop6};
    assert(!call(__NR_bind, receiver, (uintptr_t)&to, sizeof(to), 0, 0));
    assert(task_udp_send(&files[sender], "late", 4, 0, (uintptr_t)&to, sizeof(to)) == 4);
    ticks += RELIEFNT_TICK_HZ;
    int enabled = 1;
    assert(!call(__NR_setsockopt, receiver, SOL_SOCKET, SO_TIMESTAMP_OLD, (uintptr_t)&enabled, sizeof(enabled)));
    char bytes[8];
    struct net_udp_rx_info first, repeated;
    struct linux_timespec expected;
    assert(!time_clock_get(LINUX_CLOCK_REALTIME, &expected));
    assert(task_udp_recv_ex(&files[receiver], bytes, sizeof(bytes), MSG_PEEK, NULL, NULL, &first) == 4);
    assert(!first.ipv4 && first.timestamp_option == SO_TIMESTAMP_OLD);
    assert(first.timestamp.tv_sec == expected.tv_sec && first.timestamp.tv_usec == expected.tv_nsec / 1000);
    ticks += RELIEFNT_TICK_HZ;
    assert(!call(__NR_setsockopt, receiver, SOL_SOCKET, SO_TIMESTAMP_NEW, (uintptr_t)&enabled, sizeof(enabled)));
    assert(task_udp_recv_ex(&files[receiver], bytes, sizeof(bytes), MSG_PEEK, NULL, NULL, &repeated) == 4);
    assert(repeated.timestamp_option == SO_TIMESTAMP_NEW);
    assert(!memcmp(&first.timestamp, &repeated.timestamp, sizeof(first.timestamp)));
    int state = -1;
    uint32_t size = sizeof(state);
    assert(!call(__NR_getsockopt, receiver, SOL_SOCKET, SO_TIMESTAMP_OLD, (uintptr_t)&state, (uintptr_t)&size));
    assert(!state && size == sizeof(state));
    enabled = 0;
    assert(!call(__NR_setsockopt, receiver, SOL_SOCKET, SO_TIMESTAMP_NEW, (uintptr_t)&enabled, sizeof(enabled)));
    assert(task_udp_recv_ex(&files[receiver], bytes, sizeof(bytes), 0, NULL, NULL, &repeated) == 4);
    assert(!repeated.timestamp_option && !memcmp(bytes, "late", 4));
    close_udp(sender);
    close_udp(receiver);
    puts("PASS IPv6 UDP late timestamps, format switching, PEEK stability and disable");
}

/** @brief Verify per-message IPv4 routing and TTL without changing socket defaults. */
static void test_ipv4_sendmsg_metadata(void)
{
    int sender = open_socket(), receiver = open_socket();
    int enabled = 1;
    assert(!call(__NR_setsockopt, receiver, SOL_IP, IP_RECVTTL, (uintptr_t)&enabled, sizeof(enabled)));
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = swap16(55122),
        .sin_addr.s_addr = swap32(0x7f000001)};
    assert(!call(__NR_bind, receiver, (uintptr_t)&to, sizeof(to), 0, 0));
    union { struct cmsghdr align; unsigned char bytes[64]; } control = {0};
    struct cmsghdr header = {.cmsg_level = SOL_IP, .cmsg_type = IP_PKTINFO,
        .cmsg_len = CMSG_LEN(sizeof(struct in_pktinfo))};
    struct in_pktinfo packet = {.ipi_ifindex = 1, .ipi_spec_dst.s_addr = swap32(0x7f000002)};
    memcpy(control.bytes, &header, sizeof(header));
    memcpy(control.bytes + CMSG_LEN(0), &packet, sizeof(packet));
    size_t offset = CMSG_SPACE(sizeof(packet));
    header = (struct cmsghdr){.cmsg_level = SOL_IP, .cmsg_type = IP_TTL,
        .cmsg_len = CMSG_LEN(sizeof(int))};
    int ttl = 247;
    memcpy(control.bytes + offset, &header, sizeof(header));
    memcpy(control.bytes + offset + CMSG_LEN(0), &ttl, sizeof(ttl));
    struct iovec vector = {.iov_base = "hint", .iov_len = 4};
    struct msghdr message = {.msg_name = &to, .msg_namelen = sizeof(to),
        .msg_iov = &vector, .msg_iovlen = 1, .msg_control = control.bytes,
        .msg_controllen = offset + CMSG_SPACE(sizeof(ttl))};
    blocked = (uintptr_t)control.bytes;
    contended = true;
    assert(message_call(sender, &message, 0, false) == KERNEL_SYSCALL_SWAP_CONTENDED);
    assert(!task_udp_available(&files[receiver]));
    contended = false;
    assert(message_call(sender, &message, 0, false) == 4);
    task_lookup_scope_cancel(&current);
    char bytes[8];
    struct sockaddr_in from;
    uint32_t from_size;
    struct net_udp_rx_info info;
    assert(task_udp_recv_ex(&files[receiver], bytes, sizeof(bytes), 0, &from, &from_size, &info) == 4);
    assert(!memcmp(bytes, "hint", 4) && from.sin_addr.s_addr == swap32(0x7f000002) && info.hops == 247);
    assert(task_udp_send(&files[sender], "base", 4, 0, (uintptr_t)&to, sizeof(to)) == 4);
    assert(task_udp_recv_ex(&files[receiver], bytes, sizeof(bytes), 0, &from, &from_size, &info) == 4);
    assert(from.sin_addr.s_addr == swap32(0x7f000001) && info.hops == 64);
    header.cmsg_len = CMSG_LEN(sizeof(int)) - 1;
    memcpy(control.bytes + offset, &header, sizeof(header));
    assert(message_call(sender, &message, 0, false) == -LINUX_EINVAL);
    assert(!task_udp_available(&files[receiver]));
    task_lookup_scope_cancel(&current);
    packet.ipi_ifindex = -1;
    memcpy(control.bytes + CMSG_LEN(0), &packet, sizeof(packet));
    assert(message_call(sender, &message, 0, false) == -LINUX_EINVAL);
    task_lookup_scope_cancel(&current);
    close_udp(sender);
    close_udp(receiver);
    puts("PASS IPv4 sendmsg source/interface/TTL, swap retry and malformed-control rollback");
}

/** @brief Verify native IPv6 sendmsg controls and independent socket defaults. */
static void test_ipv6_sendmsg_metadata(void)
{
    int sender = (int)call(__NR_socket, AF_INET6, SOCK_DGRAM | SOCK_NONBLOCK, 0, 0, 0);
    int receiver = (int)call(__NR_socket, AF_INET6, SOCK_DGRAM | SOCK_NONBLOCK, 0, 0, 0);
    int enabled = 1;
    assert(!call(__NR_setsockopt, receiver, SOL_IPV6, IPV6_RECVHOPLIMIT,
                 (uintptr_t)&enabled, sizeof(enabled)));
    struct sockaddr_in6 to = {.sin6_family = AF_INET6, .sin6_port = swap16(55123), .sin6_addr = loop6};
    assert(!call(__NR_bind, receiver, (uintptr_t)&to, sizeof(to), 0, 0));
    union { struct cmsghdr align; unsigned char bytes[72]; } control = {0};
    struct cmsghdr header = {.cmsg_level = SOL_IPV6, .cmsg_type = IPV6_PKTINFO,
        .cmsg_len = CMSG_LEN(sizeof(struct in6_pktinfo))};
    struct in6_pktinfo packet = {.ipi6_addr = loop6, .ipi6_ifindex = 1};
    memcpy(control.bytes, &header, sizeof(header));
    memcpy(control.bytes + CMSG_LEN(0), &packet, sizeof(packet));
    size_t offset = CMSG_SPACE(sizeof(packet));
    header = (struct cmsghdr){.cmsg_level = SOL_IPV6, .cmsg_type = IPV6_HOPLIMIT,
        .cmsg_len = CMSG_LEN(sizeof(int))};
    int hops = 249;
    memcpy(control.bytes + offset, &header, sizeof(header));
    memcpy(control.bytes + offset + CMSG_LEN(0), &hops, sizeof(hops));
    struct iovec vector = {.iov_base = "ipv6", .iov_len = 4};
    struct msghdr message = {.msg_name = &to, .msg_namelen = sizeof(to),
        .msg_iov = &vector, .msg_iovlen = 1, .msg_control = control.bytes,
        .msg_controllen = offset + CMSG_SPACE(sizeof(hops))};
    assert(message_call(sender, &message, 0, false) == 4);
    task_lookup_scope_cancel(&current);
    char bytes[8];
    struct net_udp_rx_info info;
    assert(task_udp_recv_ex(&files[receiver], bytes, sizeof(bytes), 0, NULL, NULL, &info) == 4);
    assert(!memcmp(bytes, "ipv6", 4) && info.hops == 249 && info.ifindex == 1);
    assert(task_udp_send(&files[sender], "base", 4, 0, (uintptr_t)&to, sizeof(to)) == 4);
    assert(task_udp_recv_ex(&files[receiver], bytes, sizeof(bytes), 0, NULL, NULL, &info) == 4);
    assert(info.hops == 64);
    hops = 256;
    memcpy(control.bytes + offset + CMSG_LEN(0), &hops, sizeof(hops));
    assert(message_call(sender, &message, 0, false) == -LINUX_EINVAL);
    assert(!task_udp_available(&files[receiver]));
    task_lookup_scope_cancel(&current);
    close_udp(sender);
    close_udp(receiver);
    puts("PASS IPv6 sendmsg interface/source/hop limit and invalid-control rollback");
}

/** @brief Run vector socket tests with the fixture group admitted to ping sockets.
 * @return Zero after metadata and swap-safe buffer checks pass.
 */
int main(void)
{
    current=(struct task){.pid=92,.kind=TASK_KIND_USER,.cap_effective=1ULL<<CAP_NET_BIND_SERVICE};
    const uint32_t groups[2] = {current.egid, current.egid};
    net_ping_group_set(NULL, groups);
    test_packet6_error_recvmsg();
    test_udp_error_recvmsg();
    test_ipv4_recvmsg_metadata();
    test_ipv6_timestamp();
    test_ipv4_sendmsg_metadata();
    test_ipv6_sendmsg_metadata();
    int sender=open_socket(),receiver=open_socket();
    struct sockaddr_in dest={.sin_family=AF_INET,.sin_port=swap16(55000),
                             .sin_addr={.s_addr=swap32(0x7f000001)}};
    assert(sender>=0 && receiver>=0);
    assert(!call(__NR_bind,receiver,(uintptr_t)&dest,sizeof(dest),0,0));
    assert(!call(__NR_connect,sender,(uintptr_t)&dest,sizeof(dest),0,0));
    char first[4]="abc",second[4]="def",out[8]={0};
    struct iovec send[2]={{first,3},{second,3}};
    blocked=(uintptr_t)second;contended=true;
    assert(vector_call(LINUX_SYS_WRITEV,sender,send,2)==KERNEL_SYSCALL_SWAP_CONTENDED);
    assert(task_udp_available(&files[receiver])==0);
    first[0]='X';contended=false;
    assert(vector_call(LINUX_SYS_WRITEV,sender,send,2)==6);
    task_lookup_scope_cancel(&current);
    assert(task_udp_recv(&files[receiver],out,sizeof(out),0,0,0)==6 && !memcmp(out,"abcdef",6));
    assert(task_udp_send(&files[sender],"ghijkl",6,0,0,0)==6);
    char receive_a[3]={0},receive_b[3]={0};
    struct iovec receive[2]={{receive_a,3},{receive_b,3}};
    blocked=(uintptr_t)receive_b;contended=true;
    assert(vector_call(LINUX_SYS_READV,receiver,receive,2)==KERNEL_SYSCALL_SWAP_CONTENDED);
    assert(task_udp_available(&files[receiver])==6 && !receive_a[0]);
    contended=false;unmapped_output=(uintptr_t)receive_b;
    assert(vector_call(LINUX_SYS_READV,receiver,receive,2)==-LINUX_EFAULT);
    assert(task_udp_available(&files[receiver])==6 && !receive_a[0]);
    unmapped_output=0;
    assert(vector_call(LINUX_SYS_READV,receiver,receive,2)==6);
    task_lookup_scope_cancel(&current);
    assert(!memcmp(receive_a,"ghi",3) && !memcmp(receive_b,"jkl",3));
    assert(task_udp_available(&files[receiver])==0);
    task_udp_release(&files[sender]);task_udp_release(&files[receiver]);
    files[sender].used=files[receiver].used=0;
    sender=(int)call(__NR_socket,AF_INET6,SOCK_DGRAM|SOCK_NONBLOCK,0,0,0);
    receiver=(int)call(__NR_socket,AF_INET6,SOCK_DGRAM|SOCK_NONBLOCK,0,0,0);
    struct sockaddr_in6 dest6={.sin6_family=AF_INET6,.sin6_port=swap16(55001),.sin6_addr=loop6};
    assert(sender>=0 && receiver>=0);
    assert(!call(__NR_bind,receiver,(uintptr_t)&dest6,sizeof(dest6),0,0));
    assert(!call(__NR_connect,sender,(uintptr_t)&dest6,sizeof(dest6),0,0));
    unsigned char large[8192],returned[8192];
    for(unsigned i=0;i<sizeof(large);++i)large[i]=(unsigned char)(i*19u+3u);
    struct iovec large_send[2]={{large,3072},{large+3072,5120}};
    struct iovec large_receive[2]={{returned,4100},{returned+4100,4092}};
    assert(vector_call(LINUX_SYS_WRITEV,sender,large_send,2)==sizeof(large));
    task_lookup_scope_cancel(&current);
    assert(vector_call(LINUX_SYS_READV,receiver,large_receive,2)==sizeof(returned));
    task_lookup_scope_cancel(&current);
    assert(!memcmp(large,returned,sizeof(large)));
    task_udp_release(&files[sender]);task_udp_release(&files[receiver]);
    assert(!allocations);
    puts("PASS INET datagram readv/writev atomicity and retry-safe user vectors");
    return 0;
}
