#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

#define MMSG_CHECK(expr) do { if (!(expr)) { \
    printf("mmsg ABI: line %d: %s errno=%d\n", __LINE__, #expr, errno); return 1; \
} } while (0)

static int udp_batch_syscalls(void)
{
    int sender = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    int receiver = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    MMSG_CHECK(sender >= 0 && receiver >= 0);
    struct sockaddr_in destination = {.sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    MMSG_CHECK(bind(receiver, (const struct sockaddr *)&destination, sizeof(destination)) == 0);
    socklen_t size = sizeof(destination);
    MMSG_CHECK(getsockname(receiver, (struct sockaddr *)&destination, &size) == 0);
    char payloads[] = {'a', 'b'};
    struct iovec vectors[2];
    struct mmsghdr messages[2] = {0};
    for (unsigned i = 0; i < 2; ++i) {
        vectors[i] = (struct iovec){&payloads[i], 1};
        messages[i].msg_hdr = (struct msghdr){.msg_name = &destination,
            .msg_namelen = size, .msg_iov = &vectors[i], .msg_iovlen = 1};
    }
    MMSG_CHECK(sendmmsg(sender, messages, 2, MSG_NOSIGNAL) == 2);
    for (unsigned i = 0; i < 2; ++i) {
        char received;
        MMSG_CHECK(messages[i].msg_len == 1);
        MMSG_CHECK(recv(receiver, &received, sizeof(received), 0) == 1);
        MMSG_CHECK(received == payloads[i]);
    }
    MMSG_CHECK(close(sender) == 0 && close(receiver) == 0);
    puts("PASS UDP sendmmsg sends both datagrams");
    return 0;
}

static int socket_batch_syscalls(void)
{
    int pair[2], pipefd[2], error;
    socklen_t error_size = sizeof(error);
    char outgoing[3][4] = {"one", "two", "end"}, incoming[3][4] = {{0}};
    struct iovec sendvec[3], recvvec[3];
    struct mmsghdr sent[3] = {0}, received[3] = {0};
    MMSG_CHECK(syscall(SYS_socketpair, AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0, pair) == 0);
    for (unsigned i = 0; i < 3; ++i) {
        sendvec[i] = (struct iovec){outgoing[i], 3};
        recvvec[i] = (struct iovec){incoming[i], sizeof(incoming[i])};
        sent[i].msg_hdr.msg_iov = &sendvec[i]; sent[i].msg_hdr.msg_iovlen = 1;
        received[i].msg_hdr.msg_iov = &recvvec[i]; received[i].msg_hdr.msg_iovlen = 1;
    }
    MMSG_CHECK(syscall(SYS_sendmmsg, -1, NULL, 0, 0) == -1 && errno == EBADF);
    MMSG_CHECK(syscall(SYS_sendmmsg, pair[0], NULL, 0, 0) == 0);
    MMSG_CHECK(syscall(SYS_recvmmsg, -1, NULL, 0, 0, (void *)1) == -1 && errno == EFAULT);
    MMSG_CHECK(syscall(SYS_recvmmsg, -1, NULL, 0, 0x80000000u, (void *)1) == -1 && errno == EINVAL);
    struct timespec bad = {.tv_nsec = -1};
    MMSG_CHECK(syscall(SYS_recvmmsg, -1, NULL, 0, 0, &bad) == -1 && errno == EINVAL);
    MMSG_CHECK(syscall(SYS_sendmmsg, pair[0], sent, 3, MSG_NOSIGNAL) == 3);
    for (unsigned i = 0; i < 3; ++i) MMSG_CHECK(sent[i].msg_len == 3);
    struct timespec zero = {0};
    MMSG_CHECK(syscall(SYS_recvmmsg, pair[1], received, 3, 0, &zero) == 1);
    MMSG_CHECK(received[0].msg_len == 3 && !memcmp(incoming[0], "one", 3));
    MMSG_CHECK(syscall(SYS_recvmmsg, pair[1], received + 1, 2, MSG_WAITFORONE, NULL) == 2);
    MMSG_CHECK(!memcmp(incoming[1], "two", 3) && !memcmp(incoming[2], "end", 3));
    MMSG_CHECK(syscall(SYS_recvmmsg, pair[1], received, 3, MSG_DONTWAIT, NULL) == -1 && errno == EAGAIN);
    sendvec[1].iov_base = (void *)1;
    MMSG_CHECK(syscall(SYS_sendmmsg, pair[0], sent, 3, MSG_NOSIGNAL) == 1);
    sendvec[1].iov_base = outgoing[1];
    MMSG_CHECK(syscall(SYS_recvmmsg, pair[1], received, 3, MSG_DONTWAIT, NULL) == 1);
    MMSG_CHECK(syscall(SYS_sendmmsg, pair[0], sent, 2, MSG_NOSIGNAL) == 2);
    recvvec[1].iov_base = (void *)1;
    MMSG_CHECK(syscall(SYS_recvmmsg, pair[1], received, 2, MSG_DONTWAIT, NULL) == 1);
    MMSG_CHECK(syscall(SYS_getsockopt, pair[1], SOL_SOCKET, SO_ERROR, &error, &error_size) == 0 && error == EFAULT);
    recvvec[1].iov_base = incoming[1];
    /* Message length output faults follow the actual send/receive operation. */
    size_t page = sysconf(_SC_PAGESIZE);
    unsigned char *guard = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    MMSG_CHECK(guard != MAP_FAILED && mprotect(guard + page, page, PROT_NONE) == 0);
    struct mmsghdr *edge = (void *)(guard + page - sizeof(struct msghdr));
    memcpy(edge, &sent[0].msg_hdr, sizeof(struct msghdr));
    MMSG_CHECK(syscall(SYS_sendmmsg, pair[0], edge, 1, MSG_NOSIGNAL) == -1 && errno == EFAULT);
    MMSG_CHECK(syscall(SYS_recvmmsg, pair[1], received, 3, MSG_DONTWAIT, NULL) == 1);
    MMSG_CHECK(syscall(SYS_sendmmsg, pair[0], sent, 1, MSG_NOSIGNAL) == 1);
    memcpy(edge, &received[0].msg_hdr, sizeof(struct msghdr));
    MMSG_CHECK(syscall(SYS_recvmmsg, pair[1], edge, 1, MSG_DONTWAIT, NULL) == -1 && errno == EFAULT);
    MMSG_CHECK(syscall(SYS_recvmmsg, pair[1], received, 1, MSG_DONTWAIT, NULL) == -1 && errno == EAGAIN);
    MMSG_CHECK(munmap(guard, 2 * page) == 0);
    /* Per-message SCM_RIGHTS retains the OFD and applies CLOEXEC on receipt. */
    MMSG_CHECK(syscall(SYS_pipe2, pipefd, O_CLOEXEC) == 0);
    union { struct cmsghdr alignment; char bytes[CMSG_SPACE(sizeof(int))]; } control = {0}, result = {0};
    sent[0].msg_hdr.msg_control = control.bytes;
    sent[0].msg_hdr.msg_controllen = sizeof(control.bytes);
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&sent[0].msg_hdr);
    cmsg->cmsg_level = SOL_SOCKET; cmsg->cmsg_type = SCM_RIGHTS; cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cmsg), &pipefd[0], sizeof(int));
    MMSG_CHECK(syscall(SYS_sendmmsg, pair[0], sent, 1, MSG_NOSIGNAL) == 1);
    MMSG_CHECK(close(pipefd[0]) == 0);
    received[0].msg_hdr.msg_control = result.bytes;
    received[0].msg_hdr.msg_controllen = sizeof(result.bytes);
    MMSG_CHECK(syscall(SYS_recvmmsg, pair[1], received, 1, MSG_CMSG_CLOEXEC, NULL) == 1);
    cmsg = CMSG_FIRSTHDR(&received[0].msg_hdr);
    MMSG_CHECK(cmsg && cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS);
    MMSG_CHECK(received[0].msg_hdr.msg_flags & MSG_CMSG_CLOEXEC);
    int retained;
    memcpy(&retained, CMSG_DATA(cmsg), sizeof(retained));
    MMSG_CHECK(syscall(SYS_fcntl, retained, F_GETFD) == FD_CLOEXEC);
    MMSG_CHECK(write(pipefd[1], "x", 1) == 1 && read(retained, incoming[0], 1) == 1 && incoming[0][0] == 'x');
    MMSG_CHECK(close(retained) == 0 && close(pipefd[1]) == 0);
    MMSG_CHECK(close(pair[0]) == 0 && close(pair[1]) == 0);
    puts("PASS raw Linux mmsg ABI: message counts, partial errors, SO_ERROR, output faults, timeout, SCM_RIGHTS");
    return udp_batch_syscalls();
}

#ifndef SOCKET_BATCH_EMBEDDED
/** @brief Compare netlink metadata options and ancillary truncation with Linux. */
static int netlink_metadata_syscalls(void)
{
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK, NETLINK_ROUTE);
    MMSG_CHECK(fd >= 0);
    int value = -1;
    socklen_t size = sizeof(value);
    MMSG_CHECK(!getsockopt(fd, SOL_NETLINK, NETLINK_PKTINFO, &value, &size) && !value);
    value = -7;
    MMSG_CHECK(!setsockopt(fd, SOL_NETLINK, NETLINK_PKTINFO, &value, sizeof(value)));
    MMSG_CHECK(!getsockopt(fd, SOL_NETLINK, NETLINK_PKTINFO, &value, &size) && value == 1);
    size = sizeof(value) - 1;
    MMSG_CHECK(getsockopt(fd, SOL_NETLINK, NETLINK_PKTINFO, &value, &size) == -1 && errno == EINVAL);
    MMSG_CHECK(!setsockopt(fd, SOL_NETLINK, NETLINK_PKTINFO, NULL, 1));
    size = sizeof(value);
    MMSG_CHECK(!getsockopt(fd, SOL_NETLINK, NETLINK_PKTINFO, &value, &size) && !value);
    uint32_t groups[2] = {UINT32_MAX, UINT32_MAX};
    size = sizeof(groups);
    MMSG_CHECK(!getsockopt(fd, SOL_NETLINK, NETLINK_LIST_MEMBERSHIPS, groups, &size) && !size);
    value = RTNLGRP_LINK;
    MMSG_CHECK(!setsockopt(fd, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP, &value, sizeof(value)));
    for (unsigned capacity = 0; capacity <= sizeof(groups); ++capacity) {
        groups[0] = groups[1] = UINT32_MAX;
        size = capacity;
        MMSG_CHECK(!getsockopt(fd, SOL_NETLINK, NETLINK_LIST_MEMBERSHIPS, groups, &size));
        MMSG_CHECK(size >= sizeof(uint32_t) && !(size % sizeof(uint32_t)));
        MMSG_CHECK(groups[0] == (capacity >= sizeof(uint32_t) ? RTMGRP_LINK : UINT32_MAX));
        if (capacity < sizeof(groups)) MMSG_CHECK(groups[1] == UINT32_MAX);
    }
    MMSG_CHECK(!setsockopt(fd, SOL_NETLINK, NETLINK_DROP_MEMBERSHIP, &value, sizeof(value)));
    size = sizeof(groups);
    MMSG_CHECK(!getsockopt(fd, SOL_NETLINK, NETLINK_LIST_MEMBERSHIPS, groups, &size) && !groups[0]);
    value = 1;
    MMSG_CHECK(!setsockopt(fd, SOL_NETLINK, NETLINK_PKTINFO, &value, sizeof(value)));
    const struct sockaddr_nl kernel = {.nl_family = AF_NETLINK};
    for (unsigned passcred = 0; passcred < 2; ++passcred) {
        value = passcred;
        MMSG_CHECK(!setsockopt(fd, SOL_SOCKET, SO_PASSCRED, &value, sizeof(value)));
        for (unsigned capacity = 0; capacity <= 64; ++capacity) {
            const struct { struct nlmsghdr header; struct ifinfomsg link; } request = {
                .header = {.nlmsg_len = sizeof(request), .nlmsg_type = RTM_GETLINK,
                    .nlmsg_flags = NLM_F_REQUEST, .nlmsg_seq = capacity + 1},
                .link = {.ifi_family = AF_UNSPEC, .ifi_index = 1},
            };
            MMSG_CHECK(sendto(fd, &request, sizeof(request), 0,
                             (const void *)&kernel, sizeof(kernel)) == sizeof(request));
            unsigned char payload[65536];
            union { struct cmsghdr alignment; unsigned char bytes[64]; } control;
            memset(control.bytes, 0xa5, sizeof(control.bytes));
            struct iovec vector = {payload, sizeof(payload)};
            struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1,
                .msg_control = control.bytes, .msg_controllen = capacity};
            MMSG_CHECK(recvmsg(fd, &message, 0) > 0);
            MMSG_CHECK(((struct nlmsghdr *)(void *)payload)->nlmsg_type == RTM_NEWLINK);
            MMSG_CHECK(!!(message.msg_flags & MSG_CTRUNC) == (capacity < (passcred ? 52u : 20u)));
            unsigned used = 0;
            for (unsigned which = 0; which < 1 + passcred; ++which) {
                unsigned available = capacity - used;
                if (available < CMSG_LEN(0)) continue;
                struct cmsghdr *header = (void *)(control.bytes + used);
                unsigned value_size = which ? sizeof(struct ucred) : sizeof(struct nl_pktinfo);
                unsigned copied = available - CMSG_LEN(0);
                if (copied > value_size) copied = value_size;
                MMSG_CHECK(header->cmsg_level == (which ? SOL_SOCKET : SOL_NETLINK));
                MMSG_CHECK(header->cmsg_type == (which ? SCM_CREDENTIALS : NETLINK_PKTINFO));
                MMSG_CHECK(header->cmsg_len == CMSG_LEN(copied));
                for (unsigned byte = 0; byte < copied; ++byte)
                    MMSG_CHECK(((unsigned char *)CMSG_DATA(header))[byte] == 0);
                used += CMSG_SPACE(copied) < available ? CMSG_SPACE(copied) : available;
            }
            MMSG_CHECK(message.msg_controllen == used);
            for (unsigned byte = capacity; byte < sizeof(control.bytes); ++byte)
                MMSG_CHECK(control.bytes[byte] == 0xa5);
        }
    }
    MMSG_CHECK(!close(fd));
    puts("PASS native netlink metadata: short options, membership words, packet info, credentials and truncation");
    return 0;
}

int main(void) { return socket_batch_syscalls() || netlink_metadata_syscalls(); }
#endif
