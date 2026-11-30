/* SPDX-License-Identifier: Apache-2.0 */
/** @file
 * @brief Probe actual PACKET queue readiness and zero-length datagrams.
 * Real socket/packet code is linked; swap and network hardware are modeled.
 */
#define TASK8_PACKET_READY_TEST 1
#include "task8_packet_user_test.c"
#include "../../kernel/syscall/ipc/socket.c"

int task_udp_recv_staged(struct task_file *file,void *data,uint32_t length,uint32_t flags,struct sockaddr_in *source)
{ (void)file;(void)data;(void)length;(void)flags;(void)source;abort(); }
int task_udp_recv(struct task_file *file,void *data,uint32_t length,uint32_t flags,uint64_t address,uint64_t address_length)
{ (void)file;(void)data;(void)length;(void)flags;(void)address;(void)address_length;abort(); }

/** @brief Check real recvmsg ancillary output before the queued frame is consumed.
 * @param destination Bound link destination used to inject a DHCP-sized frame. */
static void test_packet_ancillary(const struct sockaddr_ll *destination)
{
    int enabled = 1;
    assert(!syscall_packet(__NR_setsockopt, 3, SOL_SOCKET, SO_TIMESTAMP_OLD,
                          (uintptr_t)&enabled, sizeof(enabled), 0));
    assert(!syscall_packet(__NR_setsockopt, 3, SOL_PACKET, PACKET_AUXDATA,
                          (uintptr_t)&enabled, sizeof(enabled), 0));
    realtime_seconds = 444;
    assert(task_packet_send(&description, "dhcp", 4, 0,
                            (uintptr_t)destination, sizeof(*destination)) == 4);
    net_packet_input(sent, sent_length);
    realtime_seconds = 555;
    char payload[8] = {0};
    uint8_t control[CMSG_SPACE(sizeof(struct linux_timeval)) + CMSG_SPACE(sizeof(struct tpacket_auxdata))] = {0};
    struct iovec vector = {.iov_base = payload, .iov_len = sizeof(payload)};
    struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1,
                            .msg_control = control, .msg_controllen = sizeof(control)};
    struct msghdr returned = {0};
    struct socket_message_result result = {0};
    blocked = (uintptr_t)control + CMSG_SPACE(sizeof(struct linux_timeval)) + 4;
    contended = true;
    assert(inet_message(&description, (uintptr_t)&returned, message, 0, true,
                        sizeof(payload), &result) == KERNEL_SYSCALL_SWAP_CONTENDED);
    assert(task_packet_available(&description) == 4);
    contended = false;
    for (unsigned peek = 0; peek < 2; ++peek) {
        result = (struct socket_message_result){0};
        assert(inet_message(&description, (uintptr_t)&returned, message, MSG_PEEK, true,
                            sizeof(payload), &result) == 4);
        assert(!memcmp(payload, "dhcp", 4) && returned.msg_controllen == sizeof(control));
        assert(!(returned.msg_flags & MSG_CTRUNC) && task_packet_available(&description) == 4);
        struct cmsghdr header;
        struct linux_timeval timestamp;
        memcpy(&header, control, sizeof(header));
        memcpy(&timestamp, control + CMSG_LEN(0), sizeof(timestamp));
        assert(header.cmsg_level == SOL_SOCKET && header.cmsg_type == SO_TIMESTAMP_OLD);
        assert(header.cmsg_len == CMSG_LEN(sizeof(timestamp)));
        assert(timestamp.tv_sec == 444 && timestamp.tv_usec == 456789);
        struct tpacket_auxdata auxdata;
        memcpy(&header, control + CMSG_SPACE(sizeof(timestamp)), sizeof(header));
        memcpy(&auxdata, control + CMSG_SPACE(sizeof(timestamp)) + CMSG_LEN(0), sizeof(auxdata));
        assert(header.cmsg_level == SOL_PACKET && header.cmsg_type == PACKET_AUXDATA);
        assert(header.cmsg_len == CMSG_LEN(sizeof(auxdata)));
        assert(auxdata.tp_status == TP_STATUS_USER && auxdata.tp_len == 4 && auxdata.tp_snaplen == 4);
        assert(!auxdata.tp_mac && !auxdata.tp_net && !auxdata.tp_vlan_tci && !auxdata.tp_vlan_tpid);
    }
    assert(!syscall_packet(__NR_setsockopt, 3, SOL_SOCKET, SO_TIMESTAMP_NEW,
                          (uintptr_t)&enabled, sizeof(enabled), 0));
    message.msg_controllen = CMSG_LEN(4);
    result = (struct socket_message_result){0};
    assert(inet_message(&description, (uintptr_t)&returned, message, MSG_PEEK, true,
                        sizeof(payload), &result) == 4);
    assert(returned.msg_controllen == CMSG_LEN(4) && (returned.msg_flags & MSG_CTRUNC));
    struct cmsghdr header;
    memcpy(&header, control, sizeof(header));
    assert(header.cmsg_type == SO_TIMESTAMP_NEW && header.cmsg_len == CMSG_LEN(4));
    message.msg_control = NULL;
    message.msg_controllen = 0;
    result = (struct socket_message_result){0};
    assert(inet_message(&description, (uintptr_t)&returned, message, 0, true,
                        sizeof(payload), &result) == 4);
    assert(!returned.msg_controllen && (returned.msg_flags & MSG_CTRUNC));
    assert(!(task_packet_poll(&description, POLLIN) & POLLIN));
    puts("PASS packet recvmsg timestamp/auxdata, stable PEEK, CTRUNC and pre-dequeue user wait");
}

int main(void)
{
    current=(struct task){.pid=93,.kind=TASK_KIND_USER,.cap_effective=1ULL<<CAP_NET_RAW};
    assert(syscall_packet(__NR_socket,AF_PACKET,SOCK_DGRAM|SOCK_NONBLOCK,8,0,0,0)==3);
    struct sockaddr_ll dest={.sll_family=AF_PACKET,.sll_ifindex=2,.sll_protocol=8,.sll_halen=6,
                             .sll_addr={255,255,255,255,255,255}};
    assert(!syscall_packet(__NR_bind,3,(uintptr_t)&dest,sizeof(dest),0,0,0));
    char out[32]={0};uint32_t actual=99;blocked=(uintptr_t)out;contended=true;
    current.socket_receive_file=&description;
    assert(inet_receive_probe(&description,sizeof(out),0,&actual)==-LINUX_EAGAIN);
    assert(syscall_socket_dispatch(__NR_recvfrom,3,(uintptr_t)out,sizeof(out),0,0,0)==-LINUX_EAGAIN);
    assert(!task_packet_send(&description,"",0,0,(uintptr_t)&dest,sizeof(dest)));
    net_packet_input(sent,sent_length);assert(task_packet_poll(&description,POLLIN)&POLLIN);
    assert(!inet_receive_probe(&description,sizeof(out),0,&actual) && !actual);
    assert(task_packet_poll(&description,POLLIN)&POLLIN);
    assert(!syscall_socket_dispatch(__NR_recvfrom,3,(uintptr_t)out,sizeof(out),MSG_PEEK|MSG_TRUNC,0,0));
    assert(!task_packet_recv(&description,out,0,MSG_PEEK|MSG_TRUNC,0,0));
    assert(task_packet_poll(&description,POLLIN)&POLLIN);
    assert(!task_packet_recv(&description,out,0,0,0,0));
    assert(!(task_packet_poll(&description,POLLIN)&POLLIN));
    assert(task_packet_send(&description,"hello",5,0,(uintptr_t)&dest,sizeof(dest))==5);
    net_packet_input(sent,sent_length);blocked=(uintptr_t)out+5;
    assert(inet_receive_probe(&description,sizeof(out),0,&actual)==5 && actual==5);
    assert(!socket_user_prepare(&current,(uintptr_t)out,actual,true));
    blocked=(uintptr_t)out+3;
    assert(syscall_socket_dispatch(__NR_recvfrom,3,(uintptr_t)out,3,MSG_PEEK|MSG_TRUNC,0,0)==5);
    assert(task_packet_available(&description)==5);
    blocked=(uintptr_t)out;
    assert(syscall_socket_dispatch(__NR_recvfrom,3,(uintptr_t)out,sizeof(out),0,0,0)==KERNEL_SYSCALL_SWAP_CONTENDED);
    assert(task_packet_available(&description)==5);contended=false;
    assert(syscall_socket_dispatch(__NR_recvfrom,3,(uintptr_t)out,sizeof(out),0,0,0)==5 && !memcmp(out,"hello",5));
    test_packet_ancillary(&dest);
    current.socket_receive_file=NULL;
    task_packet_release(&description);
    puts("PASS real PACKET peek distinguishes empty queue, zero frame and short packet");return 0;
}
