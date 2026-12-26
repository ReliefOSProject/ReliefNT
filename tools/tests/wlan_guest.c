/* SPDX-License-Identifier: Apache-2.0 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <linux/genetlink.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <linux/nl80211.h>
#include <net/if.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

struct request {
    struct nlmsghdr header;
    struct genlmsghdr generic;
    char attrs[256];
};

struct wlan {
    int ctl, events, inet;
    uint16_t family;
    uint32_t ifindex;
    const char *name;
};

static uint32_t sequence;

/** @brief Require an observable guest result or exit with the current errno. */
static void check(bool ok, const char *message)
{
    if (!ok) {
        fprintf(stderr, "[wlan-qa] FAIL %s (errno=%d %s)\n", message, errno, strerror(errno));
        exit(EXIT_FAILURE);
    }
}

/** @brief Open and bind a Linux generic-netlink socket to the guest kernel. */
static int netlink(void)
{
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC);
    struct sockaddr_nl local = {.nl_family = AF_NETLINK};
    check(fd >= 0 && !bind(fd, (struct sockaddr *)&local, sizeof(local)), "bind generic netlink");
    return fd;
}

/** @brief Begin a query using Linux's unmodified userspace headers. */
static struct request query(uint16_t type, uint8_t command, uint16_t flags)
{
    return (struct request){
        .header = {.nlmsg_len = NLMSG_HDRLEN + GENL_HDRLEN, .nlmsg_type = type,
                   .nlmsg_flags = NLM_F_REQUEST | flags, .nlmsg_seq = ++sequence},
        .generic = {.cmd = command, .version = 1},
    };
}

/** @brief Append a bounded aligned netlink attribute to the query. */
static void attr(struct request *request, uint16_t type, const void *data, size_t size)
{
    size_t at = NLMSG_ALIGN(request->header.nlmsg_len);
    size_t extent = NLA_ALIGN(NLA_HDRLEN + size);
    check(at + extent <= sizeof(*request), "query attribute space");
    struct nlattr *value = (void *)((char *)request + at);
    value->nla_type = type;
    value->nla_len = (uint16_t)(NLA_HDRLEN + size);
    if (size) memcpy((char *)value + NLA_HDRLEN, data, size);
    request->header.nlmsg_len = (uint32_t)(at + extent);
}

/** @brief Find one native Linux attribute in a checked reply region. */
static const struct nlattr *find(const void *data, size_t length, uint16_t type)
{
    while (length >= sizeof(struct nlattr)) {
        const struct nlattr *entry = data;
        check(entry->nla_len >= NLA_HDRLEN && (size_t)NLA_ALIGN(entry->nla_len) <= length,
              "valid reply attr framing");
        if ((entry->nla_type & NLA_TYPE_MASK) == type) return entry;
        length -= NLA_ALIGN(entry->nla_len);
        data = (const char *)data + NLA_ALIGN(entry->nla_len);
    }
    return NULL;
}

/** @brief Copy a fixed-size attribute while allowing unaligned netlink values. */
static bool value(const struct nlmsghdr *header, uint16_t type, void *out, size_t size)
{
    size_t at = NLMSG_HDRLEN + GENL_HDRLEN;
    check(header->nlmsg_len >= at, "generic reply header");
    const struct nlattr *entry = find((const char *)header + at, header->nlmsg_len - at, type);
    if (!entry) return false;
    check(entry->nla_len == NLA_HDRLEN + size, "attribute value width");
    if (size) memcpy(out, (const char *)entry + NLA_HDRLEN, size);
    return true;
}

/** @brief Send one query to the generic-netlink kernel endpoint. */
static void submit(int fd, const struct request *request)
{
    struct sockaddr_nl kernel = {.nl_family = AF_NETLINK};
    check(sendto(fd, request, request->header.nlmsg_len, 0, (struct sockaddr *)&kernel,
                 sizeof(kernel)) == (ssize_t)request->header.nlmsg_len, "submit netlink query");
}

/** @brief Wait for one bounded netlink datagram from the kernel.
 * @param fd Socket. @param buffer Writable output. @param size Output capacity.
 * @return Number of bytes consumed.
 */
static int receive(int fd, void *buffer, size_t size)
{
    struct pollfd state = {fd, POLLIN, 0};
    check(poll(&state, 1, 10000) == 1 && (state.revents & POLLIN), "receive netlink deadline");
    ssize_t bytes = recv(fd, buffer, size, MSG_TRUNC);
    check(bytes >= NLMSG_HDRLEN && bytes <= (ssize_t)size, "receive netlink datagram");
    return (int)bytes;
}

/** @brief Consume a separate Linux command ACK and check its sequence.
 * @param fd Control socket. @param seq Outstanding request sequence.
 * @return Native negative errno or zero.
 */
static int response_ack(int fd, uint32_t seq)
{
    char buffer[4096] __attribute__((aligned(8)));
    int bytes = receive(fd, buffer, sizeof(buffer));
    struct nlmsghdr *header = (void *)buffer;
    check(NLMSG_OK(header, bytes) && header->nlmsg_type == NLMSG_ERROR &&
          header->nlmsg_seq == seq &&
          header->nlmsg_len >= NLMSG_LENGTH(sizeof(struct nlmsgerr)), "Linux command ACK");
    return ((struct nlmsgerr *)NLMSG_DATA(header))->error;
}

/** @brief Require the expected command result.
 * @param fd Control socket. @param seq Request sequence. @param expected Negative errno or zero.
 */
static void expect_ack(int fd, uint32_t seq, int expected)
{
    int actual = response_ack(fd, seq);
    if (actual != expected) fprintf(stderr, "[wlan-qa] ACK actual=%d expected=%d\n", actual, expected);
    check(actual == expected, "netlink ACK errno");
}

/** @brief Discover and subscribe to the scan, MLME and configuration groups.
 * @param wlan Live sockets receiving the discovered family and subscriptions.
 */
static void discover(struct wlan *wlan)
{
    struct request request = query(GENL_ID_CTRL, CTRL_CMD_GETFAMILY, NLM_F_ACK);
    attr(&request, CTRL_ATTR_FAMILY_NAME, "nl80211", sizeof("nl80211"));
    submit(wlan->ctl, &request);
    char reply[4096] __attribute__((aligned(8)));
    int bytes = receive(wlan->ctl, reply, sizeof(reply));
    struct nlmsghdr *header = (void *)reply;
    check(NLMSG_OK(header, bytes) && header->nlmsg_type == GENL_ID_CTRL &&
          value(header, CTRL_ATTR_FAMILY_ID, &wlan->family, sizeof(wlan->family)), "discover nl80211");
    check(bytes == (int)NLMSG_ALIGN(header->nlmsg_len), "separate family and ACK datagrams");
    expect_ack(wlan->ctl, request.header.nlmsg_seq, 0);
    size_t at = NLMSG_HDRLEN + GENL_HDRLEN;
    const struct nlattr *groups = find(reply + at, header->nlmsg_len - at, CTRL_ATTR_MCAST_GROUPS);
    check(groups != NULL, "discover event groups");
    const char *cursor = (const char *)groups + NLA_HDRLEN;
    size_t remaining = groups->nla_len - NLA_HDRLEN;
    unsigned found = 0;
    while (remaining) {
        const struct nlattr *group = (const void *)cursor;
        check(remaining >= sizeof(*group) && group->nla_len >= NLA_HDRLEN &&
              (size_t)NLA_ALIGN(group->nla_len) <= remaining, "group framing");
        const struct nlattr *name = find(cursor + NLA_HDRLEN, group->nla_len - NLA_HDRLEN,
                                         CTRL_ATTR_MCAST_GRP_NAME);
        const struct nlattr *id = find(cursor + NLA_HDRLEN, group->nla_len - NLA_HDRLEN,
                                       CTRL_ATTR_MCAST_GRP_ID);
        check(name && id && id->nla_len == NLA_HDRLEN + sizeof(uint32_t), "group record");
        const char *label = (const char *)name + NLA_HDRLEN;
        unsigned bit = 0;
        if (name->nla_len == NLA_HDRLEN + 5 && !memcmp(label, "scan", 5)) bit = 1;
        if (name->nla_len == NLA_HDRLEN + 5 && !memcmp(label, "mlme", 5)) bit = 2;
        if (name->nla_len == NLA_HDRLEN + 7 && !memcmp(label, "config", 7)) bit = 4;
        check(bit && !(found & bit), "distinct scan, MLME or config group");
        uint32_t group_id;
        memcpy(&group_id, (const char *)id + NLA_HDRLEN, sizeof(group_id));
        check(!setsockopt(wlan->events, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP, &group_id,
                          sizeof(group_id)), "subscribe to wireless group");
        found |= bit;
        cursor += NLA_ALIGN(group->nla_len);
        remaining -= NLA_ALIGN(group->nla_len);
    }
    check(found == 7, "all wireless multicast groups");
}

/** @brief Build a command targeting the guest station by its real ifindex. */
static struct request for_station(const struct wlan *wlan, uint8_t command, uint16_t flags)
{
    struct request request = query(wlan->family, command, flags);
    attr(&request, NL80211_ATTR_IFINDEX, &wlan->ifindex, sizeof(wlan->ifindex));
    return request;
}

/** @brief Require the Linux ACK to carry the expected success or errno. */
static void ack(int fd, const struct request *request, int expected)
{
    submit(fd, request);
    expect_ack(fd, request->header.nlmsg_seq, expected);
}

/** @brief Consume one expected wireless multicast event and its scoped identity. */
static void event(const struct wlan *wlan, uint8_t command, uint16_t expected, bool remote)
{
    char buffer[4096] __attribute__((aligned(8)));
    int bytes = receive(wlan->events, buffer, sizeof(buffer));
    struct nlmsghdr *header = (void *)buffer;
    check(NLMSG_OK(header, bytes) && header->nlmsg_type == wlan->family &&
          header->nlmsg_len >= NLMSG_HDRLEN + GENL_HDRLEN &&
          ((struct genlmsghdr *)NLMSG_DATA(header))->cmd == command, "wireless event command");
    uint32_t ifindex;
    check(value(header, NL80211_ATTR_IFINDEX, &ifindex, sizeof(ifindex)) &&
          ifindex == wlan->ifindex, "wireless event interface");
    if (command == NL80211_CMD_CONNECT || command == NL80211_CMD_DISCONNECT) {
        uint16_t actual;
        uint16_t type = command == NL80211_CMD_CONNECT ? NL80211_ATTR_STATUS_CODE : NL80211_ATTR_REASON_CODE;
        check(value(header, type, &actual, sizeof(actual)) && actual == expected, "wireless event status");
    }
    if (command == NL80211_CMD_DISCONNECT)
        check(value(header, NL80211_ATTR_DISCONNECTED_BY_AP, NULL, 0) == remote, "disconnect source");
}

/** @brief Verify that a completed scan exposes its real bounded BSS dump. */
static void scan(const struct wlan *wlan, unsigned expected, bool open_ap)
{
    struct request request = for_station(wlan, NL80211_CMD_TRIGGER_SCAN, NLM_F_ACK);
    ack(wlan->ctl, &request, 0);
    event(wlan, NL80211_CMD_NEW_SCAN_RESULTS, 0, false);
    request = for_station(wlan, NL80211_CMD_GET_SCAN, NLM_F_DUMP);
    submit(wlan->ctl, &request);
    unsigned count = 0;
    bool found = false, done = false;
    while (!done) {
        char buffer[8192] __attribute__((aligned(8)));
        int remaining = receive(wlan->ctl, buffer, sizeof(buffer));
        for (struct nlmsghdr *header = (void *)buffer; NLMSG_OK(header, remaining);
             header = NLMSG_NEXT(header, remaining)) {
            check(header->nlmsg_seq == request.header.nlmsg_seq, "scan dump sequence");
            if (header->nlmsg_type == NLMSG_DONE) {
                done = true;
                break;
            }
            size_t at = NLMSG_HDRLEN + GENL_HDRLEN;
            check(header->nlmsg_type == wlan->family && header->nlmsg_len >= at, "BSS message");
            const struct nlattr *bss = find((char *)header + at, header->nlmsg_len - at, NL80211_ATTR_BSS);
            check(bss != NULL, "BSS nesting");
            const struct nlattr *ies = find((const char *)bss + NLA_HDRLEN, bss->nla_len - NLA_HDRLEN,
                                            NL80211_BSS_INFORMATION_ELEMENTS);
            check(ies && ies->nla_len >= NLA_HDRLEN + 2, "BSS SSID element");
            const uint8_t *ssid = (const uint8_t *)ies + NLA_HDRLEN;
            found |= ies->nla_len == NLA_HDRLEN + 10 && !ssid[0] && ssid[1] == 8 &&
                     !memcmp(ssid + 2, "ReliefQA", 8);
            ++count;
        }
    }
    check(count == expected && found == open_ap, "scan cache contents");
}

/** @brief Set or inspect the Linux administrative and carrier flags of the station. */
static void link_state(const struct wlan *wlan, bool up, bool carrier)
{
    struct ifreq request = {0};
    snprintf(request.ifr_name, sizeof(request.ifr_name), "%s", wlan->name);
    check(!ioctl(wlan->inet, SIOCGIFFLAGS, &request), "read station flags");
    if ((bool)(request.ifr_flags & IFF_UP) != up) {
        request.ifr_flags = up ? request.ifr_flags | IFF_UP : request.ifr_flags & ~IFF_UP;
        check(!ioctl(wlan->inet, SIOCSIFFLAGS, &request) &&
              !ioctl(wlan->inet, SIOCGIFFLAGS, &request), "set administrative station state");
    }
    check((bool)(request.ifr_flags & IFF_RUNNING) == carrier, "station carrier state");
}

/** @brief Join one AP after bounded provider cancellation and require its real result.
 * @param wlan Live station. @param name Requested SSID. @param expected Association status.
 * @param controlled Require explicit user-space port authorization after association.
 */
static void join(const struct wlan *wlan, const char *name, uint16_t expected, bool controlled)
{
    struct request request = for_station(wlan, NL80211_CMD_CONNECT, NLM_F_ACK);
    attr(&request, NL80211_ATTR_SSID, name, strlen(name));
    if (controlled) attr(&request, NL80211_ATTR_CONTROL_PORT, NULL, 0);
    for (unsigned attempt = 0; ; ++attempt) {
        submit(wlan->ctl, &request);
        int status = response_ack(wlan->ctl, request.header.nlmsg_seq);
        if (!status) break;
        check(status == -EBUSY && attempt < 100, "provider cancellation eventually completes");
        usleep(10000);
        request.header.nlmsg_seq = ++sequence;
    }
    event(wlan, NL80211_CMD_CONNECT, expected, false);
    link_state(wlan, true, !expected && !controlled);
}

/** @brief Require the expected denial for one raw interface-bound data send.
 * @param wlan Selected station. @param error ENETDOWN or controlled-port EACCES.
 */
static void blocked(const struct wlan *wlan, int error)
{
    int fd = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC, htons(ETH_P_ALL));
    check(fd >= 0, "open packet socket");
    struct sockaddr_ll address = {.sll_family = AF_PACKET, .sll_ifindex = (int)wlan->ifindex,
                                  .sll_protocol = htons(ETH_P_IP)};
    uint8_t frame[64] = {0};
    check(sendto(fd, frame, sizeof(frame), 0, (struct sockaddr *)&address, sizeof(address)) == -1 &&
          errno == error, "block data outside an authorized association");
    close(fd);
}

/** @brief Verify explicit authorization and EAPOL-only transmission on a controlled port.
 * @param wlan Associated station whose controlled port starts unauthorized.
 */
static void controlled_port(const struct wlan *wlan)
{
    blocked(wlan, EACCES);
    struct ifreq hardware = {0};
    snprintf(hardware.ifr_name, sizeof(hardware.ifr_name), "%s", wlan->name);
    check(!ioctl(wlan->inet, SIOCGIFHWADDR, &hardware), "read EAPOL source address");
    int fd = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC, htons(ETH_P_PAE));
    check(fd >= 0, "open EAPOL packet socket");
    struct sockaddr_ll address = {.sll_family = AF_PACKET, .sll_ifindex = (int)wlan->ifindex,
                                  .sll_protocol = htons(ETH_P_PAE)};
    uint8_t frame[64] = {2, 0x51, 0x41, 0, 0, 1};
    memcpy(frame + 6, hardware.ifr_hwaddr.sa_data, 6);
    frame[12] = 0x88; frame[13] = 0x8e; frame[14] = 2;
    check(sendto(fd, frame, sizeof(frame), 0, (struct sockaddr *)&address,
                 sizeof(address)) == sizeof(frame), "permit EAPOL on unauthorized port");
    close(fd);
    struct request request = for_station(wlan, NL80211_CMD_SET_STATION, NLM_F_ACK);
    const uint8_t bssid[6] = {2, 0x51, 0x41, 0, 0, 1};
    struct nl80211_sta_flag_update flags = {
        .mask = 1u << NL80211_STA_FLAG_AUTHORIZED, .set = 1u << NL80211_STA_FLAG_AUTHORIZED,
    };
    attr(&request, NL80211_ATTR_MAC, bssid, sizeof(bssid));
    attr(&request, NL80211_ATTR_STA_FLAGS2, &flags, sizeof(flags));
    ack(wlan->ctl, &request, 0);
    link_state(wlan, true, true);
    puts("[wlan-qa] controlled port, EAPOL and SET_STATION authorization passed");
}

/** @brief Run a normal guest tool and require successful exit. */
static void run(char *const argv[])
{
    pid_t child = fork();
    check(child >= 0, "fork guest tool");
    if (!child) {
        execv(argv[0], argv);
        perror(argv[0]);
        _exit(127);
    }
    int status;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status), argv[0]);
}

/** @brief Verify byte-exact TCP through an already configured station.
 * @param name Live interface to bind for the entire exchange.
 */
static void tcp_echo(const char *name)
{
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct timeval timeout = {.tv_sec = 5};
    struct sockaddr_in peer = {.sin_family = AF_INET, .sin_port = htons(44100)};
    check(fd >= 0 && inet_pton(AF_INET, "10.0.2.100", &peer.sin_addr) == 1 &&
          !setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, name, strlen(name) + 1) &&
          !setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) &&
          !setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)), "set up bound TCP socket");
    check(!connect(fd, (struct sockaddr *)&peer, sizeof(peer)), "TCP connect through associated AP");
    const char payload[] = "ReliefNT wireless data round-trip\n";
    char reply[sizeof(payload)];
    check(send(fd, payload, sizeof(payload), 0) == sizeof(payload) &&
          recv(fd, reply, sizeof(reply), MSG_WAITALL) == sizeof(reply) &&
          !memcmp(reply, payload, sizeof(reply)), "TCP byte-for-byte WLAN echo");
    close(fd);
    puts("[wlan-qa] bound TCP echo passed");
}

/** @brief Obtain DHCP configuration and verify the station data path.
 * @param wlan Live station selected by this test.
 */
static void data(const struct wlan *wlan)
{
    char *const dhcp[] = {"/bin/busybox", "udhcpc", "-q", "-n", "-t", "5", "-T", "1",
                          "-i", (char *)wlan->name, "-s", "/dhcp", NULL};
    run(dhcp);
    tcp_echo(wlan->name);
    puts("[wlan-qa] DHCP and TCP echo passed");
}

/** @brief Verify that a non-administrator cannot trigger an otherwise valid scan. */
static void restricted(const struct wlan *wlan)
{
    pid_t child = fork();
    check(child >= 0, "fork permission probe");
    if (!child) {
        check(!setuid(65534), "drop wireless administration privilege");
        int fd = netlink();
        struct request request = for_station(wlan, NL80211_CMD_TRIGGER_SCAN, NLM_F_ACK);
        ack(fd, &request, -EPERM);
        _exit(0);
    }
    int status;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
          "CAP_NET_ADMIN scan check");
}

/** @brief Exercise the Linux station API or an externally configured TCP path.
 * @param argc Argument count. @param argv Interface and optional --tcp-only.
 * @return Zero after verification, otherwise a failing check terminates the process.
 */
int main(int argc, char **argv)
{
    check(argc == 2 || (argc == 3 && !strcmp(argv[2], "--tcp-only")), "station name argument");
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc == 3) {
        tcp_echo(argv[1]);
        return 0;
    }
    struct wlan wlan = {.ctl = netlink(), .events = netlink(), .name = argv[1]};
    wlan.inet = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    wlan.ifindex = if_nametoindex(wlan.name);
    check(wlan.inet >= 0 && wlan.ifindex, "discover virtual station");
    discover(&wlan);
    struct request request = for_station(&wlan, NL80211_CMD_TRIGGER_SCAN, NLM_F_ACK);
    ack(wlan.ctl, &request, -ENETDOWN);
    link_state(&wlan, true, false);
    restricted(&wlan);
    blocked(&wlan, ENETDOWN);
    scan(&wlan, 3, true);
    puts("[wlan-qa] Linux scan and permission checks passed");
    join(&wlan, "ReliefDeny", 17, false);
    join(&wlan, "ReliefWait", 1, false);
    blocked(&wlan, ENETDOWN);
    puts("[wlan-qa] rejection and association timeout passed");
    join(&wlan, "ReliefQA", 0, false);
    char *const iw[] = {"/usr/bin/iw", "dev", argv[1], "link", NULL};
    run(iw);
    data(&wlan);
    puts("[wlan-qa] request AP loss");
    event(&wlan, NL80211_CMD_DISCONNECT, 4, true);
    link_state(&wlan, true, false);
    blocked(&wlan, ENETDOWN);
    scan(&wlan, 2, false);
    join(&wlan, "ReliefQA", 17, false);
    puts("[wlan-qa] AP loss and carrier drop passed");
    puts("[wlan-qa] request AP restore");
    /* Wait for an actual scan result to expose the restored AP before joining. */
    for (unsigned attempt = 0; attempt < 50; ++attempt) {
        struct request retry = for_station(&wlan, NL80211_CMD_CONNECT, NLM_F_ACK);
        attr(&retry, NL80211_ATTR_SSID, "ReliefQA", 8);
        ack(wlan.ctl, &retry, 0);
        char buffer[512] __attribute__((aligned(8)));
        int bytes = receive(wlan.events, buffer, sizeof(buffer));
        const struct nlmsghdr *header = (const void *)buffer;
        uint16_t status;
        check(NLMSG_OK(header, bytes) && header->nlmsg_type == wlan.family &&
              ((const struct genlmsghdr *)NLMSG_DATA(header))->cmd == NL80211_CMD_CONNECT &&
              value(header, NL80211_ATTR_STATUS_CODE, &status, sizeof(status)), "rejoin event");
        if (!status) break;
        check(status == 17 && attempt + 1 < 50, "rejoin after restoring AP");
        usleep(100000);
    }
    link_state(&wlan, true, true);
    data(&wlan);
    request = for_station(&wlan, NL80211_CMD_DISCONNECT, NLM_F_ACK);
    ack(wlan.ctl, &request, 0);
    event(&wlan, NL80211_CMD_DISCONNECT, 3, false);
    link_state(&wlan, true, false);
    blocked(&wlan, ENETDOWN);
    join(&wlan, "ReliefQA", 0, true);
    controlled_port(&wlan);
    link_state(&wlan, false, false);
    event(&wlan, NL80211_CMD_DISCONNECT, 3, false);
    blocked(&wlan, ENETDOWN);
    puts("[wlan-qa] reconnect, explicit disconnect and administrative down passed");
    return 0;
}
