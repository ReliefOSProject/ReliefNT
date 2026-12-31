/* SPDX-License-Identifier: Apache-2.0 */
/* Wireless extensions to the real netlink/socket/interface host fixture. */
#include <reliefnt/console.h>
#include <linux/nl80211.h>

static unsigned wireless_enables;
static bool wireless_admit, wireless_event_pending;
static struct net_wlan_request wireless_last_request;
static struct net_wlan_event wireless_next_event;
static struct net_wlan_ies wireless_next_ies;
static struct net_wlan_key_request wireless_last_key;
static int wireless_key_admission;
static unsigned wireless_key_submissions;
static struct net_wlan_auth_request wireless_last_auth;
static uint8_t wireless_auth_frame[NET_WLAN_IE_MAX];
static int wireless_auth_admission;

/** @brief Copy generation-bound SAE operations and borrowed MPDUs for later checks.
 * @param index Station identity. @param request Borrowed operation/frame.
 * @return Configured provider admission result, without synchronously completing CONNECT.
 */
int netdev_wlan_auth(uint32_t index, const struct net_wlan_auth_request *request)
{
    assert(index == 2);
    if (wireless_auth_admission) return wireless_auth_admission;
    wireless_last_auth = *request;
    if (request->length) {
        assert(request->length <= sizeof(wireless_auth_frame));
        memcpy(wireless_auth_frame, request->frame, request->length);
        wireless_last_auth.frame = wireless_auth_frame;
    }
    return 0;
}

/** @brief Copy one asynchronous key request for explicit completion by the fixture.
 * @param index Station identity. @param request Borrowed operation and secret bytes.
 * @return Configured admission result. Completion is always a later service turn.
 */
int netdev_wlan_key(uint32_t index, const struct net_wlan_key_request *request)
{
    assert(index == 2);
    ++wireless_key_submissions;
    if (wireless_key_admission) return wireless_key_admission;
    wireless_last_key = *request;
    return 0;
}

/** @brief Count actual down-to-up notifications from the real interface entry point.
 * @param index Selected fixture identity.
 */
void netdev_wlan_enable(uint32_t index) { assert(index == 2); ++wireless_enables; }

/** @brief Publish the wireless provider only during the connection fixture.
 * @param index Device index. @return True for the enabled station provider.
 */
bool netdev_wlan_present(uint32_t index) { return index == 2 && wireless_admit; }

/** @brief Supply a valid station channel when requested by a wireless lifecycle helper.
 * @param index Device identity. @param out Writable capabilities. @return Zero.
 */
int netdev_wlan_capabilities(uint32_t index, struct net_wlan_capabilities *out)
{
    (void)index;
    *out = (struct net_wlan_capabilities){
        .count = 1, .channels = {{2412, 0}},
        .bitrates = {{10, 20, 55, 110, 60, 90, 120, 180, 240, 360, 480, 540}},
    };
    return 0;
}

/** @brief Capture admitted requests while retaining offline scan-dump coverage.
 * @param index Device identity. @param request Borrowed request.
 * @return Zero when enabled, otherwise ENETDOWN.
 */
int netdev_wlan_submit(uint32_t index, const struct net_wlan_request *request)
{
    assert(index == 2);
    if (!wireless_admit) return -LINUX_ENETDOWN;
    wireless_last_request = *request;
    return 0;
}

/** @brief Deliver one explicitly staged provider completion.
 * @param index Device identity. @param out Event output. @param ies IE output.
 * @return One for the pending event and its copied IEs, otherwise zero.
 */
int netdev_wlan_poll_info(uint32_t index, struct net_wlan_event *out, struct net_wlan_ies *ies)
{
    assert(index == 2);
    ies->length = ies->request_length = 0;
    if (!wireless_event_pending) return 0;
    *out = wireless_next_event;
    *ies = wireless_next_ies;
    wireless_next_ies.length = wireless_next_ies.request_length = 0;
    wireless_event_pending = false;
    return 1;
}

/** @brief Consume station warnings in the socket host fixture.
 * @param level Log severity. @param format Borrowed format string.
 */
void console_log(enum console_log_level level, const char *format, ...)
{ (void)level; (void)format; }

/** @brief Find one attribute while validating its complete aligned extent.
 * @param data Aligned attribute bytes. @param length Extent. @param type Desired ID.
 * @return Borrowed attribute or NULL.
 */
static const struct nlattr *wireless_attribute(const void *data, uint32_t length, uint16_t type)
{
    const struct nlattr *found = NULL;
    for (uint32_t offset = 0; offset < length;) {
        assert(length - offset >= NLA_HDRLEN);
        const struct nlattr *attr = (const void *)((const uint8_t *)data + offset);
        assert(attr->nla_len >= NLA_HDRLEN && (uint32_t)NLA_ALIGN(attr->nla_len) <= length - offset);
        if ((attr->nla_type & NLA_TYPE_MASK) == type) {
            assert(!found);
            found = attr;
        }
        offset += NLA_ALIGN(attr->nla_len);
    }
    return found;
}

/** @brief Validate Linux's unflagged per-band rate list and 100 kbit/s U32 values.
 * @param bands Wiphy band attribute. @param band Linux band index.
 * @param expected Ordered rates. @param count Expected number of entries.
 */
static void wireless_check_bitrates(const struct nlattr *bands, uint16_t band,
                                    const uint16_t *expected, unsigned count)
{
    assert(bands);
    const struct nlattr *entry = wireless_attribute(bands + 1, bands->nla_len - NLA_HDRLEN, band);
    assert(entry && entry->nla_type == band);
    const struct nlattr *rates = wireless_attribute(entry + 1, entry->nla_len - NLA_HDRLEN,
                                                   NL80211_BAND_ATTR_RATES);
    assert(rates && rates->nla_type == NL80211_BAND_ATTR_RATES);
    assert(rates->nla_len == NLA_HDRLEN + count * (2 * NLA_HDRLEN + sizeof(uint32_t)));
    for (unsigned i = 0; i < count; ++i) {
        const struct nlattr *rate = wireless_attribute(rates + 1, rates->nla_len - NLA_HDRLEN, i);
        assert(rate && rate->nla_type == i);
        const struct nlattr *value = wireless_attribute(rate + 1, rate->nla_len - NLA_HDRLEN,
                                                       NL80211_BITRATE_ATTR_RATE);
        assert(value && value->nla_len == NLA_HDRLEN + sizeof(uint32_t));
        uint32_t bitrate;
        memcpy(&bitrate, value + 1, sizeof(bitrate));
        assert(bitrate == expected[i]);
    }
}

/** @brief Exercise supplicant radio discovery with both bands and a provider rate subset. */
static void check_wireless_bitrates(void)
{
    unsigned baseline = allocations;
    wireless_admit = true;
    struct net_interface *iface = net_interface_get(NULL, 2);
    assert(!net_wlan_attach(iface));
    struct net_wlan_capabilities *caps = &iface->wlan->capabilities;
    caps->count = 2;
    caps->channels[1].frequency = 5180;
    caps->channels[1].band = NL80211_BAND_5GHZ;
    static const uint16_t rates24[] = {10, 20, 55, 110, 60, 90, 120, 180, 240, 360, 480, 540};
    static const uint16_t rates5[] = {60, 90, 120, 180, 240, 360, 480, 540};
    static const uint16_t subset[] = {60, 120, 240};
    memcpy(caps->bitrates[NL80211_BAND_5GHZ], rates5, sizeof(rates5));
    int fd = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK, NETLINK_GENERIC, 0, 0);
    assert(fd >= 0);
    struct {
        struct nlmsghdr header;
        struct genlmsghdr body;
        struct nlattr identity;
        uint32_t index;
    } query = {
        .header = {.nlmsg_len = sizeof(query), .nlmsg_type = NL80211_FAMILY,
                   .nlmsg_flags = NLM_F_REQUEST, .nlmsg_seq = 9475},
        .body = {.cmd = NL80211_CMD_GET_WIPHY, .version = 1},
        .identity = {NLA_HDRLEN + 4, NL80211_ATTR_IFINDEX}, .index = 2,
    };
    for (unsigned variant = 0; variant < 3; ++variant) {
        query.header.nlmsg_flags = NLM_F_REQUEST | (variant == 1 ? NLM_F_DUMP : 0);
        if (variant == 2) {
            /* Sparse private storage still becomes a compact Linux rate list. */
            memset(caps->bitrates[NL80211_BAND_5GHZ], 0, sizeof(caps->bitrates[0]));
            caps->bitrates[NL80211_BAND_5GHZ][2] = 60;
            caps->bitrates[NL80211_BAND_5GHZ][6] = 120;
            caps->bitrates[NL80211_BAND_5GHZ][11] = 240;
        }
        assert(send_req(fd, &query, sizeof(query)) == sizeof(query));
        uint8_t output[4096];
        int size = receive(fd, output, sizeof(output));
        assert(size > (int)(NLMSG_HDRLEN + GENL_HDRLEN));
        const struct nlmsghdr *header = (const void *)output;
        assert(header->nlmsg_type == NL80211_FAMILY && header->nlmsg_seq == query.header.nlmsg_seq);
        assert(((const struct genlmsghdr *)(const void *)(header + 1))->cmd == NL80211_CMD_NEW_WIPHY);
        const struct nlattr *bands = wireless_attribute(output + NLMSG_HDRLEN + GENL_HDRLEN,
            header->nlmsg_len - NLMSG_HDRLEN - GENL_HDRLEN, NL80211_ATTR_WIPHY_BANDS);
        wireless_check_bitrates(bands, NL80211_BAND_2GHZ, rates24, 12);
        wireless_check_bitrates(bands, NL80211_BAND_5GHZ,
                                variant == 2 ? subset : rates5, variant == 2 ? 3 : 8);
        assert(!wireless_attribute(bands + 1, bands->nla_len - NLA_HDRLEN, NL80211_BAND_6GHZ));
        if (variant == 1) {
            assert(header->nlmsg_flags & NLM_F_MULTI);
            assert(size == (int)header->nlmsg_len);
            assert(receive(fd, output, sizeof(output)) == NLMSG_HDRLEN + sizeof(int32_t));
            assert(((const struct nlmsghdr *)(const void *)output)->nlmsg_type == NLMSG_DONE);
        }
        assert(receive(fd, output, sizeof(output)) == -LINUX_EAGAIN);
    }
    task_netlink_release(&files[fd]); files[fd] = (struct task_file){0};
    net_wlan_detach(iface);
    wireless_admit = false;
    assert(allocations == baseline && !netlink_sockets);
    puts("PASS nl80211 per-band bitrates, Linux U32 units, GET_WIPHY/dump and provider subsets");
}

/** @brief Drain and validate an entire scan including raw IEs and its separate terminator.
 * @param fd Generic netlink socket. @param station Expected scan cache.
 * @return Number of data datagrams consumed.
 */
static unsigned wireless_scan_receive(int fd, const struct net_wlan_station *station)
{
    uint8_t output[NL_MESSAGE_MAX];
    unsigned results = 0, datagrams = 0;
    bool done = false;
    int count;
    while ((count = receive(fd, output, sizeof(output))) > 0) {
        assert(!done);
        ++datagrams;
        for (uint32_t offset = 0; offset < (uint32_t)count;) {
            assert((uint32_t)count - offset >= NLMSG_HDRLEN);
            const struct nlmsghdr *header = (const void *)(output + offset);
            assert(header->nlmsg_len >= NLMSG_HDRLEN &&
                   NLMSG_ALIGN(header->nlmsg_len) <= (uint32_t)count - offset);
            assert(header->nlmsg_seq == 9462 && header->nlmsg_flags == NLM_F_MULTI &&
                   header->nlmsg_pid == nl_socket(&files[fd])->port);
            if (header->nlmsg_type == NLMSG_DONE) {
                assert(!offset && count == NLMSG_HDRLEN + sizeof(int32_t));
                assert(!*(const int32_t *)(header + 1));
                done = true;
            } else {
                assert(header->nlmsg_type == NL80211_FAMILY && results < station->scan_count);
                const struct genlmsghdr *body = (const void *)(header + 1);
                assert(body->cmd == NL80211_CMD_NEW_SCAN_RESULTS);
                const struct nlattr *bss = wireless_attribute(body + 1,
                    header->nlmsg_len - NLMSG_HDRLEN - GENL_HDRLEN, NL80211_ATTR_BSS);
                assert(bss && (bss->nla_type & NLA_F_NESTED));
                const struct nlattr *ies = wireless_attribute(bss + 1,
                    bss->nla_len - NLA_HDRLEN, NL80211_BSS_INFORMATION_ELEMENTS);
                const struct nlattr *bssid = wireless_attribute(bss + 1,
                    bss->nla_len - NLA_HDRLEN, NL80211_BSS_BSSID);
                assert(ies && ies->nla_len == NLA_HDRLEN + station->scan_ies[results].length);
                assert(!memcmp(ies + 1, station->scan_ies[results].bytes,
                               station->scan_ies[results].length));
                assert(bssid && bssid->nla_len == NLA_HDRLEN + 6 &&
                       !memcmp(bssid + 1, station->scan[results].network.bssid, 6));
                ++results;
            }
            offset += NLMSG_ALIGN(header->nlmsg_len);
        }
    }
    assert(count == -LINUX_EAGAIN && done && results == station->scan_count);
    assert(!nl_socket(&files[fd])->queued_bytes);
    return datagrams - 1;
}

/** @brief Check supplicant station-mode and legacy-band discovery hint requests.
 * @param fd Live nonblocking control socket. @param iface Fixture station.
 */
static void wireless_supplicant_requests(int fd, struct net_interface *iface)
{
    struct task_struct saved = current;
    current.cap_effective = 1ULL << CAP_NET_ADMIN;
    struct {
        struct nlmsghdr header;
        struct genlmsghdr body;
        struct nlattr identity;
        uint32_t index;
        struct nlattr option;
        uint32_t value;
    } request = {
        .header = {.nlmsg_len = sizeof(request), .nlmsg_type = NL80211_FAMILY,
                   .nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK, .nlmsg_seq = 9463},
        .body = {.cmd = NL80211_CMD_SET_INTERFACE, .version = 1},
        .identity = {.nla_len = NLA_HDRLEN + 4, .nla_type = NL80211_ATTR_IFINDEX},
        .index = iface->index,
        .option = {.nla_len = NLA_HDRLEN + 4, .nla_type = NL80211_ATTR_IFTYPE},
        .value = NL80211_IFTYPE_STATION,
    };
    assert(send_req(fd, &request, sizeof(request)) == sizeof(request));
    uint8_t output[128];
    assert(receive(fd, output, sizeof(output)) == NLMSG_HDRLEN + sizeof(struct nlmsgerr));
    const struct nlmsghdr *header = (const void *)output;
    const struct nlmsgerr *reply = (const void *)(header + 1);
    assert(header->nlmsg_type == NLMSG_ERROR && !reply->error &&
           !memcmp(&reply->msg, &request.header, sizeof(request.header)));
    request.value = NL80211_IFTYPE_AP;
    check_ctrl_error(fd, &request, sizeof(request), -LINUX_EOPNOTSUPP);
    request.option.nla_len = NLA_HDRLEN + 2;
    check_ctrl_error(fd, &request, sizeof(request), -LINUX_EINVAL);
    request.option.nla_len = NLA_HDRLEN + 4;
    request.body.cmd = NL80211_CMD_TRIGGER_SCAN;
    request.option.nla_type = NL80211_ATTR_SCAN_FLAGS;
    request.value = NL80211_SCAN_FLAG_COLOCATED_6GHZ;
    iface->wlan->capabilities.count = 1;
    iface->wlan->capabilities.channels[0].band = 0;
    check_ctrl_error(fd, &request, sizeof(request), -LINUX_ENETDOWN);
    iface->wlan->capabilities.channels[0].band = NL80211_BAND_6GHZ;
    check_ctrl_error(fd, &request, sizeof(request), -LINUX_EOPNOTSUPP);
    iface->wlan->capabilities.channels[0].band = 0;
    request.value |= NL80211_SCAN_FLAG_LOW_POWER;
    check_ctrl_error(fd, &request, sizeof(request), -LINUX_EOPNOTSUPP);
    assert(!iface->wlan->pending.command && !nl_socket(&files[fd])->queued_bytes);
    current = saved;
}

/** @brief Exercise large scan dumps through send/recv, resource failures, filtering and close. */
static void check_wireless_scan_dump(void)
{
    unsigned baseline = allocations;
    assert(!net_interface_register(2));
    struct net_interface *iface = net_interface_get(NULL, 2);
    assert(iface && !iface->wlan);
    struct net_wlan_station *station = kernel_malloc(sizeof(*station));
    assert(station);
    *station = (struct net_wlan_station){.scan_count = NET_WLAN_BSS_MAX, .generation = 9462};
    iface->wlan = station;
    unsigned enables = wireless_enables;
    assert(!net_interface_set_up(NULL, 2, false));
    assert(!net_interface_set_up(NULL, 2, true) && wireless_enables == enables + 1);
    assert(!net_interface_set_up(NULL, 2, true) && wireless_enables == enables + 1);
    for (uint32_t i = 0; i < station->scan_count; ++i) {
        station->scan[i] = (struct net_wlan_bss){
            .network = {.frequency = 2412, .bssid = {2, 1, 2, 3, 4, (uint8_t)i},
                        .ssid_len = 4, .ssid = {'T', 'e', 's', 't'}},
            .capability = 0x11, .beacon_interval = 100, .signal_mbm = -4200,
        };
        struct net_wlan_ies *ies = &station->scan_ies[i];
        ies->length = NET_WLAN_IE_MAX;
        memcpy(ies->bytes, (const uint8_t[]){0, 4, 'T', 'e', 's', 't'}, 6);
        for (uint32_t offset = 6; offset < ies->length;) {
            uint32_t size = ies->length - offset;
            if (size > 257) size = 257;
            if (ies->length - offset - size == 1) --size;
            ies->bytes[offset] = 221;
            ies->bytes[offset + 1] = (uint8_t)(size - 2);
            memset(ies->bytes + offset + 2, (uint8_t)(i + 1), size - 2);
            offset += size;
        }
    }
    int fd = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK, NETLINK_GENERIC, 0, 0);
    assert(fd >= 0);
    wireless_supplicant_requests(fd, iface);
    struct netlink_socket *socket = nl_socket(&files[fd]);
    struct {
        struct nlmsghdr header;
        struct genlmsghdr body;
        struct nlattr attr;
        uint32_t index;
    } query = {
        .header = {.nlmsg_len = sizeof(query), .nlmsg_type = NL80211_FAMILY,
                   .nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP, .nlmsg_seq = 9462},
        .body = {.cmd = NL80211_CMD_GET_SCAN, .version = 1},
        .attr = {.nla_len = NLA_HDRLEN + sizeof(uint32_t), .nla_type = NL80211_ATTR_IFINDEX},
        .index = 2,
    };
    assert(send_req(fd, &query, sizeof(query)) == sizeof(query));
    unsigned data_datagrams = wireless_scan_receive(fd, station);
    assert(data_datagrams > 1 && data_datagrams < 8);
    unsigned ready = allocations;
    for (int failure = 0; failure < (int)data_datagrams + 2; ++failure) {
        allocation_fail_after = failure;
        int rc = send_req(fd, &query, sizeof(query));
        allocation_fail_after = -1;
        if (failure < 3) {
            assert(rc == -LINUX_ENOMEM && !socket->queued_bytes);
        } else {
            assert(rc == sizeof(query) && socket->queued_bytes == NL_MESSAGE_MAX);
            uint8_t output[128];
            int count = receive(fd, output, sizeof(output));
            assert(count == NLMSG_HDRLEN + sizeof(int32_t) + sizeof(query));
            const struct nlmsghdr *header = (const void *)output;
            const struct nlmsgerr *error = (const void *)(header + 1);
            assert(header->nlmsg_type == NLMSG_ERROR && header->nlmsg_seq == 9462);
            assert(error->error == -LINUX_ENOMEM && !memcmp(&error->msg, &query, sizeof(query)));
        }
        assert(!socket->head && !socket->tail && !socket->queued_bytes && allocations == ready);
    }
    for (unsigned slots = 2; slots <= data_datagrams; ++slots) {
        socket->rcvbuf = slots * NL_MESSAGE_MAX;
        check_ctrl_error(fd, &query, sizeof(query), -LINUX_ENOBUFS);
        assert(!socket->queued_bytes && allocations == ready);
    }
    socket->rcvbuf = NL_BUFFER_DEFAULT;
    station->scan_count = 0;
    assert(send_req(fd, &query, sizeof(query)) == sizeof(query));
    assert(!wireless_scan_receive(fd, station));
    station->scan_count = NET_WLAN_BSS_MAX;
    struct sock_filter only_done[] = {
        BPF_STMT(BPF_LD | BPF_B | BPF_ABS, 4),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, NLMSG_DONE, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, UINT32_MAX),
        BPF_STMT(BPF_RET | BPF_K, 0),
    };
    struct sock_fprog program = {.len = 4, .filter = only_done};
    assert(!call(__NR_setsockopt, fd, SOL_SOCKET, SO_ATTACH_FILTER, (uintptr_t)&program, sizeof(program)));
    assert(send_req(fd, &query, sizeof(query)) == sizeof(query));
    assert(socket->queued_bytes == NL_MESSAGE_MAX && socket->head == socket->tail);
    uint8_t output[64];
    assert(receive(fd, output, sizeof(output)) == NLMSG_HDRLEN + sizeof(int32_t));
    assert(((struct nlmsghdr *)(void *)output)->nlmsg_type == NLMSG_DONE && !socket->queued_bytes);
    int zero = 0;
    assert(!call(__NR_setsockopt, fd, SOL_SOCKET, SO_DETACH_FILTER, (uintptr_t)&zero, sizeof(zero)));
    assert(send_req(fd, &query, sizeof(query)) == sizeof(query));
    assert(socket->queued_bytes == NL_MESSAGE_MAX * (data_datagrams + 1));
    task_netlink_release(&files[fd]);
    files[fd] = (struct task_file){0};
    iface->wlan = NULL;
    kernel_free(station);
    assert(allocations == baseline && !netlink_sockets);
    puts("PASS nl80211 16x2304-byte IE multipart scan, allocation/queue rollback, filtering and close");
}

/** @brief Check controlled-port carrier through real rtnetlink and ioctl consumers.
 * @param fd Route socket. @param iface Selected station.
 * @param carrier Expected association. @param authorized Expected port readiness.
 */
static void wireless_link_state(int fd, struct net_interface *iface, bool carrier, bool authorized)
{
    struct {
        struct nlmsghdr header;
        struct ifinfomsg link;
    } request = {
        .header = {.nlmsg_len = sizeof(request), .nlmsg_type = RTM_GETLINK,
                   .nlmsg_flags = NLM_F_REQUEST, .nlmsg_seq = 9465},
        .link = {.ifi_index = (int)iface->index},
    };
    assert(send_req(fd, &request, sizeof(request)) == sizeof(request));
    uint8_t output[2048];
    int count = receive(fd, output, sizeof(output));
    assert(count > (int)(NLMSG_HDRLEN + sizeof(struct ifinfomsg)));
    const struct nlmsghdr *header = (const void *)output;
    const struct ifinfomsg *link = (const void *)(header + 1);
    assert(header->nlmsg_type == RTM_NEWLINK && link->ifi_index == (int)iface->index);
    assert(!!(link->ifi_flags & 0x10000u) == carrier);
    assert(!!(link->ifi_flags & 0x20000u) == (carrier && !authorized));
    assert(!!(link->ifi_flags & IFF_RUNNING) == authorized);
    const struct nlattr *state = wireless_attribute(link + 1,
        header->nlmsg_len - NLMSG_HDRLEN - sizeof(*link), IFLA_OPERSTATE);
    assert(state && state->nla_len == NLA_HDRLEN + 1);
    assert(*(const uint8_t *)(state + 1) == (!carrier ? 2 : authorized ? 6 : 5));
    assert(receive(fd, output, sizeof(output)) == -LINUX_EAGAIN);
    struct ifreq flags = {0};
    assert(net_interface_name(NULL, iface->index, flags.ifr_name));
    assert(!task_netlink_ioctl(&files[fd], SIOCGIFFLAGS, (uintptr_t)&flags));
    assert(!!(flags.data.flags & IFF_RUNNING) == authorized);
    assert(net_interface_is_ready(NULL, iface->index) == authorized);
}

/** @brief Complete a queued key operation and inspect its reserved Linux ACK.
 * @param fd Requesting control socket. @param error Configured provider result.
 * @param request Original request. @param length Request extent.
 */
static void wireless_key_finish(int fd, int error, const void *request, uint32_t length)
{
    wireless_next_event = (struct net_wlan_event){
        .token = wireless_last_key.token, .type = NET_WLAN_KEY_RESULT, .error = error,
    };
    wireless_event_pending = true;
    net_wlan_service();
    uint8_t output[1024];
    int count = receive(fd, output, sizeof(output));
    uint32_t copied = error ? length : sizeof(struct nlmsghdr);
    assert(count == (int)(NLMSG_HDRLEN + sizeof(int32_t) + copied));
    const struct nlmsghdr *header = (const void *)output;
    const struct nlmsgerr *reply = (const void *)(header + 1);
    assert(header->nlmsg_type == NLMSG_ERROR && header->nlmsg_seq == 9467);
    assert(reply->error == error && !memcmp(&reply->msg, request, copied));
    assert(!nl_socket(&files[fd])->keys && !nl_socket(&files[fd])->queued_bytes);
    assert(receive(fd, output, sizeof(output)) == -LINUX_EAGAIN);
}

/** @brief Verify asynchronous key ACKs, Linux encodings, bounded errors and cleanup.
 * @param fd Live station control socket. @param iface Associated fixture station.
 */
static void wireless_key_requests(int fd, struct net_interface *iface)
{
    struct {
        struct nlmsghdr header;
        struct genlmsghdr body;
        struct nlattr identity;
        uint32_t index;
        struct nlattr peer;
        uint8_t mac[6], padding[2];
        struct nlattr nested, cipher;
        uint32_t suite;
        struct nlattr key_index;
        uint8_t slot, slot_padding[3];
        struct nlattr secret;
        uint8_t bytes[16];
    } request = {
        .header = {.nlmsg_len = sizeof(request), .nlmsg_type = NL80211_FAMILY,
                   .nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK, .nlmsg_seq = 9467},
        .body = {.cmd = NL80211_CMD_NEW_KEY, .version = 1},
        .identity = {NLA_HDRLEN + 4, NL80211_ATTR_IFINDEX}, .index = iface->index,
        .peer = {NLA_HDRLEN + 6, NL80211_ATTR_MAC}, .mac = {2, 0x51, 0x41, 0, 0, 1},
        .nested = {40, NL80211_ATTR_KEY | NLA_F_NESTED},
        .cipher = {NLA_HDRLEN + 4, NL80211_KEY_CIPHER}, .suite = 0x000fac04u,
        .key_index = {NLA_HDRLEN + 1, NL80211_KEY_IDX},
        .secret = {NLA_HDRLEN + 16, NL80211_KEY_DATA}, .bytes = {1,2,3,4,5,6,7,8},
    };
    struct netlink_socket *socket = nl_socket(&files[fd]);
    unsigned baseline = allocations, submissions = wireless_key_submissions;
    current.cap_effective = 0;
    check_ipv6_ack(fd, &request, sizeof(request), -LINUX_EPERM);
    current.cap_effective = 1ULL << CAP_NET_ADMIN;
    request.nested.nla_len--;
    check_ipv6_ack(fd, &request, sizeof(request), -LINUX_EINVAL);
    request.nested.nla_len++;
    request.suite = 0x000fac02u;
    check_ipv6_ack(fd, &request, sizeof(request), -LINUX_EOPNOTSUPP);
    request.suite = 0x000fac04u;
    request.slot = 4;
    check_ipv6_ack(fd, &request, sizeof(request), -LINUX_EOPNOTSUPP);
    request.slot = 0;
    request.mac[5] = 2;
    check_ipv6_ack(fd, &request, sizeof(request), -LINUX_ENOENT);
    request.mac[5] = 1;
    assert(wireless_key_submissions == submissions);
    for (int failure = 0; failure < 5; ++failure) {
        allocation_fail_after = failure;
        int rc = send_req(fd, &request, sizeof(request));
        allocation_fail_after = -1;
        if (failure < 3) assert(rc == -LINUX_ENOMEM);
        else {
            assert(rc == sizeof(request));
            uint8_t output[512];
            assert(receive(fd, output, sizeof(output)) > 0);
            const struct nlmsgerr *reply = (const void *)(output + NLMSG_HDRLEN);
            assert(reply->error == -LINUX_ENOMEM);
        }
        assert(allocations == baseline && !socket->keys && !socket->queued_bytes);
        assert(wireless_key_submissions == submissions);
    }
    socket->rcvbuf = 2 * NL_MESSAGE_MAX;
    check_ipv6_ack(fd, &request, sizeof(request), -LINUX_ENOBUFS);
    socket->rcvbuf = NL_BUFFER_DEFAULT;
    wireless_key_admission = -LINUX_ENOSPC;
    check_ipv6_ack(fd, &request, sizeof(request), -LINUX_ENOSPC);
    wireless_key_admission = 0;
    uint8_t output[512];
    for (unsigned result = 0; result < 2; ++result) {
        assert(send_req(fd, &request, sizeof(request)) == sizeof(request));
        assert(receive(fd, output, sizeof(output)) == -LINUX_EAGAIN);
        assert(socket->keys && socket->queued_bytes == NL_MESSAGE_MAX);
        assert(wireless_last_key.pairwise && wireless_last_key.operation == NET_WLAN_KEY_INSTALL);
        assert(wireless_last_key.association == iface->wlan->association);
        assert(!memcmp(wireless_last_key.key, request.bytes, 16));
        check_ipv6_ack(fd, &request, sizeof(request), -LINUX_EBUSY);
        assert(socket->queued_bytes == NL_MESSAGE_MAX);
        wireless_key_finish(fd, result ? -LINUX_EIO : 0, &request, sizeof(request));
        assert(allocations == baseline && !iface->wlan->key_token);
        wireless_event_pending = true;
        net_wlan_service();
        assert(receive(fd, output, sizeof(output)) == -LINUX_EAGAIN);
    }
    request.header.nlmsg_flags = NLM_F_REQUEST;
    assert(send_req(fd, &request, sizeof(request)) == sizeof(request));
    wireless_next_event = (struct net_wlan_event){
        .token = wireless_last_key.token, .type = NET_WLAN_KEY_RESULT,
    };
    wireless_event_pending = true;
    net_wlan_service();
    assert(!socket->queued_bytes && !socket->keys && allocations == baseline);
    assert(receive(fd, output, sizeof(output)) == -LINUX_EAGAIN);
    request.header.nlmsg_flags |= NLM_F_ACK;
    request.nested.nla_type = NL80211_ATTR_KEY;
    memset(request.mac, 255, sizeof(request.mac));
    request.slot = 1;
    assert(send_req(fd, &request, sizeof(request)) == sizeof(request));
    assert(!wireless_last_key.pairwise && wireless_last_key.index == 1);
    wireless_key_finish(fd, 0, &request, sizeof(request));
    request.header.nlmsg_flags = NLM_F_REQUEST;
    assert(send_req(fd, &request, sizeof(request)) == sizeof(request));
    wireless_key_finish(fd, -LINUX_EIO, &request, sizeof(request));
    request.header.nlmsg_flags |= NLM_F_ACK;
    uint8_t flat[sizeof(request) - NLA_HDRLEN];
    memcpy(flat, &request, 40);
    memcpy(flat + 40, &request.cipher, sizeof(request) - 44);
    struct nlmsghdr *flat_header = (void *)flat;
    flat_header->nlmsg_len = sizeof(flat);
    ((struct nlattr *)(void *)(flat + 40))->nla_type = NL80211_ATTR_KEY_CIPHER;
    ((struct nlattr *)(void *)(flat + 48))->nla_type = NL80211_ATTR_KEY_IDX;
    ((struct nlattr *)(void *)(flat + 56))->nla_type = NL80211_ATTR_KEY_DATA;
    assert(send_req(fd, flat, sizeof(flat)) == sizeof(flat));
    assert(!wireless_last_key.pairwise && wireless_last_key.index == 1);
    wireless_key_finish(fd, 0, flat, sizeof(flat));
    memset(&wireless_last_key, 0, sizeof(wireless_last_key));
    puts("PASS nl80211 key admission, deferred ACK/error, allocation rollback, duplicates and queue reservation");
}

/** @brief Exercise supplicant CONNECT, controlled-port authorization and socket ownership. */
static void check_wireless_connection(void)
{
    unsigned baseline = allocations;
    struct task_struct saved = current;
    current.cap_effective = 1ULL << CAP_NET_ADMIN;
    struct net_interface *iface = net_interface_get(NULL, 2);
    assert(iface && !iface->wlan && iface->up);
    wireless_admit = true;
    assert(!net_wlan_attach(iface));
    struct net_wlan_station *station = iface->wlan;
    assert(station);
    int fd = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK, NETLINK_GENERIC, 0, 0);
    int route = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK, NETLINK_ROUTE, 0, 0);
    assert(fd >= 0 && route >= 0);
    struct {
        struct nlmsghdr header;
        struct genlmsghdr body;
        struct nlattr identity;
        uint32_t index;
        struct nlattr ssid;
        uint8_t name[8];
        struct nlattr owner, owner_again, port, ether;
        uint16_t protocol, padding;
        struct nlattr ies, mlo, mac;
        uint8_t bssid[6], mac_padding[2];
    } connect = {
        .header = {.nlmsg_len = sizeof(connect), .nlmsg_type = NL80211_FAMILY,
                   .nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK, .nlmsg_seq = 9464},
        .body = {.cmd = NL80211_CMD_CONNECT, .version = 1},
        .identity = {NLA_HDRLEN + 4, NL80211_ATTR_IFINDEX}, .index = 2,
        .ssid = {NLA_HDRLEN + 8, NL80211_ATTR_SSID}, .name = {'R','e','l','i','e','f','Q','A'},
        .owner = {NLA_HDRLEN, NL80211_ATTR_SOCKET_OWNER},
        .owner_again = {NLA_HDRLEN, NL80211_ATTR_SOCKET_OWNER},
        .port = {NLA_HDRLEN, NL80211_ATTR_CONTROL_PORT},
        .ether = {NLA_HDRLEN + 2, NL80211_ATTR_CONTROL_PORT_ETHERTYPE}, .protocol = 0x888e,
        .ies = {NLA_HDRLEN, NL80211_ATTR_IE}, .mlo = {NLA_HDRLEN, NL80211_ATTR_MLO_SUPPORT},
        .mac = {NLA_HDRLEN + 6, NL80211_ATTR_MAC}, .bssid = {2, 0x51, 0x41, 0, 0, 1},
    };
    wireless_admit = true;
    check_ipv6_ack(fd, &connect, sizeof(connect), 0);
    assert(wireless_last_request.command == NET_WLAN_CONNECT && station->controlled_port);
    assert(station->owner_port == nl_socket(&files[fd])->port && station->owner_port);
    assert(!station->association && !station->authorized);
    wireless_next_event = (struct net_wlan_event){
        .token = wireless_last_request.token, .type = NET_WLAN_CONNECT_RESULT,
        .bss = {.network = {.frequency = 2412, .bssid = {2, 0x51, 0x41, 0, 0, 1},
                            .ssid_len = 8, .ssid = "ReliefQA"}, .beacon_interval = 100},
    };
    wireless_event_pending = true;
    net_wlan_service();
    assert(station->association && !station->authorized);
    wireless_link_state(route, iface, true, false);
    assert(!net_interface_set_up(NULL, 2, true) && !station->authorized);
    struct {
        struct nlmsghdr header;
        struct genlmsghdr body;
        struct nlattr identity;
        uint32_t index;
        struct nlattr peer;
        uint8_t mac[6], padding[2];
        struct nlattr flags;
        struct nl80211_sta_flag_update value;
    } authorize = {
        .header = {.nlmsg_len = sizeof(authorize), .nlmsg_type = NL80211_FAMILY,
                   .nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK, .nlmsg_seq = 9466},
        .body = {.cmd = NL80211_CMD_SET_STATION, .version = 1},
        .identity = {NLA_HDRLEN + 4, NL80211_ATTR_IFINDEX}, .index = 2,
        .peer = {NLA_HDRLEN + 6, NL80211_ATTR_MAC}, .mac = {2, 0x51, 0x41, 0, 0, 1},
        .flags = {NLA_HDRLEN + sizeof(struct nl80211_sta_flag_update), NL80211_ATTR_STA_FLAGS2},
        .value = {.mask = 1u << NL80211_STA_FLAG_AUTHORIZED, .set = 1u << NL80211_STA_FLAG_AUTHORIZED},
    };
    current.cap_effective = 0;
    check_ipv6_ack(fd, &authorize, sizeof(authorize), -LINUX_EPERM);
    current.cap_effective = 1ULL << CAP_NET_ADMIN;
    authorize.mac[5] = 2;
    check_ipv6_ack(fd, &authorize, sizeof(authorize), -LINUX_ENOENT);
    authorize.value = (struct nl80211_sta_flag_update){0};
    check_ipv6_ack(fd, &authorize, sizeof(authorize), -LINUX_ENOENT);
    authorize.mac[5] = 1;
    check_ipv6_ack(fd, &authorize, sizeof(authorize), 0);
    assert(!station->authorized);
    authorize.value.set = 1u << NL80211_STA_FLAG_AUTHORIZED;
    check_ipv6_ack(fd, &authorize, sizeof(authorize), -LINUX_EINVAL);
    authorize.value.mask = 1u << NL80211_STA_FLAG_AUTHENTICATED;
    authorize.value.set = authorize.value.mask;
    check_ipv6_ack(fd, &authorize, sizeof(authorize), -LINUX_EOPNOTSUPP);
    authorize.flags.nla_len--;
    check_ipv6_ack(fd, &authorize, sizeof(authorize), -LINUX_EINVAL);
    authorize.flags.nla_len++;
    authorize.value.mask = authorize.value.set = 1u << NL80211_STA_FLAG_AUTHORIZED;
    check_ipv6_ack(fd, &authorize, sizeof(authorize), 0);
    check_ipv6_ack(fd, &authorize, sizeof(authorize), 0);
    assert(station->authorized);
    wireless_link_state(route, iface, true, true);
    wireless_key_requests(fd, iface);
    authorize.value.set = 0;
    check_ipv6_ack(fd, &authorize, sizeof(authorize), 0);
    wireless_link_state(route, iface, true, false);
    task_netlink_release(&files[fd]); files[fd] = (struct task_file){0};
    assert(!station->association && !station->authorized && !station->owner_port);
    assert(wireless_last_request.command == NET_WLAN_DISCONNECT && iface->up);
    wireless_link_state(route, iface, false, false);
    task_netlink_release(&files[route]); files[route] = (struct task_file){0};
    net_wlan_detach(iface);
    wireless_admit = false;
    current = saved;
    assert(allocations == baseline && !netlink_sockets);
    puts("PASS nl80211 supplicant CONNECT, port authorization, route/ioctl state and socket-owner cleanup");
}

/** @brief Verify WPA2/PMF CONNECT parsing, advertised suites and association IEs. */
static void check_wireless_security(void)
{
    unsigned baseline = allocations;
    struct task_struct saved = current;
    current.cap_effective = 1ULL << CAP_NET_ADMIN;
    wireless_admit = true;
    struct net_interface *iface = net_interface_get(NULL, 2);
    assert(!net_wlan_attach(iface));
    int fd = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK, NETLINK_GENERIC, 0, 0);
    assert(fd >= 0);
    struct {
        struct nlmsghdr header;
        struct genlmsghdr body;
        struct nlattr identity;
        uint32_t index;
    } query = {
        .header = {.nlmsg_len = sizeof(query), .nlmsg_type = NL80211_FAMILY,
                   .nlmsg_flags = NLM_F_REQUEST, .nlmsg_seq = 9470},
        .body = {.cmd = NL80211_CMD_GET_WIPHY, .version = 1},
        .identity = {NLA_HDRLEN + 4, NL80211_ATTR_IFINDEX}, .index = 2,
    };
    uint8_t output[4096];
    for (unsigned supported = 0; supported < 4; ++supported) {
        iface->wlan->capabilities.security = supported ? NET_WLAN_SECURITY_WPA2_PSK : 0;
        if (supported >= 2) iface->wlan->capabilities.security |= NET_WLAN_SECURITY_PMF;
        if (supported == 3) iface->wlan->capabilities.security |= NET_WLAN_SECURITY_SAE;
        assert(send_req(fd, &query, sizeof(query)) == sizeof(query));
        int size = receive(fd, output, sizeof(output));
        assert(size > (int)(NLMSG_HDRLEN + GENL_HDRLEN));
        const struct nlattr *cipher = wireless_attribute(output + NLMSG_HDRLEN + GENL_HDRLEN,
            size - NLMSG_HDRLEN - GENL_HDRLEN, NL80211_ATTR_CIPHER_SUITES);
        assert(!!cipher == !!supported);
        if (cipher) {
            assert(cipher->nla_len == NLA_HDRLEN + (supported >= 2 ? 8 : 4));
            uint32_t suites[2] = {0};
            memcpy(suites, cipher + 1, cipher->nla_len - NLA_HDRLEN);
            assert(suites[0] == 0x000fac04);
            if (supported >= 2) assert(suites[1] == 0x000fac06);
        }
        const struct nlattr *features = wireless_attribute(output + NLMSG_HDRLEN + GENL_HDRLEN,
            size - NLMSG_HDRLEN - GENL_HDRLEN, NL80211_ATTR_EXT_FEATURES);
        assert(!!features == (supported >= 2));
        if (features) {
            assert(features->nla_len == NLA_HDRLEN + 3);
            assert(((const uint8_t *)(features + 1))[2] & (1u << 5));
        }
        const struct nlattr *sae = wireless_attribute(output + NLMSG_HDRLEN + GENL_HDRLEN,
            size - NLMSG_HDRLEN - GENL_HDRLEN, NL80211_ATTR_FEATURE_FLAGS);
        assert(!!sae == (supported == 3));
        if (sae) assert(*(const uint32_t *)(sae + 1) & NL80211_FEATURE_SAE);
        const struct nlattr *akms = wireless_attribute(output + NLMSG_HDRLEN + GENL_HDRLEN,
            size - NLMSG_HDRLEN - GENL_HDRLEN, NL80211_ATTR_AKM_SUITES);
        assert(!!akms == !!supported);
        if (akms) assert(akms->nla_len == NLA_HDRLEN + (supported == 3 ? 8 : 4));
    }
    struct {
        struct nlmsghdr header;
        struct genlmsghdr body;
        struct nlattr identity;
        uint32_t index;
        struct nlattr ssid;
        uint8_t name[8];
        struct nlattr privacy, versions;
        uint32_t version;
        struct nlattr pairwise;
        uint32_t pair;
        struct nlattr group;
        uint32_t group_cipher;
        struct nlattr akm;
        uint32_t suite;
        struct nlattr mfp;
        uint32_t protection;
        struct nlattr auth;
        uint32_t auth_type;
        struct nlattr no_encrypt, ies;
        uint8_t rsn[22], padding[2];
    } connect = {
        .header = {.nlmsg_len = sizeof(connect), .nlmsg_type = NL80211_FAMILY,
                   .nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK, .nlmsg_seq = 9471},
        .body = {.cmd = NL80211_CMD_CONNECT, .version = 1},
        .identity = {NLA_HDRLEN + 4, NL80211_ATTR_IFINDEX}, .index = 2,
        .ssid = {NLA_HDRLEN + 8, NL80211_ATTR_SSID},
        .name = {'R', 'e', 'l', 'i', 'e', 'f', 'Q', 'A'},
        .privacy = {NLA_HDRLEN, NL80211_ATTR_PRIVACY},
        .versions = {NLA_HDRLEN + 4, NL80211_ATTR_WPA_VERSIONS}, .version = 2,
        .pairwise = {NLA_HDRLEN + 4, NL80211_ATTR_CIPHER_SUITES_PAIRWISE}, .pair = 0x000fac04,
        .group = {NLA_HDRLEN + 4, NL80211_ATTR_CIPHER_SUITE_GROUP}, .group_cipher = 0x000fac04,
        .akm = {NLA_HDRLEN + 4, NL80211_ATTR_AKM_SUITES}, .suite = 0x000fac02,
        .mfp = {NLA_HDRLEN + 4, NL80211_ATTR_USE_MFP},
        .auth = {NLA_HDRLEN + 4, NL80211_ATTR_AUTH_TYPE},
        .no_encrypt = {NLA_HDRLEN, NL80211_ATTR_CONTROL_PORT_NO_ENCRYPT},
        .ies = {NLA_HDRLEN + 22, NL80211_ATTR_IE},
        .rsn = {48, 20, 1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 4,
                1, 0, 0, 15, 172, 2, 0, 0},
    };
    iface->wlan->capabilities.security = 0;
    check_ipv6_ack(fd, &connect, sizeof(connect), -LINUX_EOPNOTSUPP);
    iface->wlan->capabilities.security = NET_WLAN_SECURITY_WPA2_PSK;
    connect.pairwise.nla_len--;
    check_ipv6_ack(fd, &connect, sizeof(connect), -LINUX_EINVAL);
    connect.pairwise.nla_len++;
    connect.auth_type = NL80211_AUTHTYPE_SAE;
    check_ipv6_ack(fd, &connect, sizeof(connect), -LINUX_EOPNOTSUPP);
    connect.auth_type = NL80211_AUTHTYPE_OPEN_SYSTEM;
    uint8_t oversized[1024] = {0};
    memcpy(oversized, &connect, sizeof(connect));
    struct nlmsghdr *oversized_header = (void *)oversized;
    unsigned ie_offset = (unsigned)((uint8_t *)&connect.ies - (uint8_t *)&connect);
    struct nlattr *oversized_ie = (void *)(oversized + ie_offset);
    oversized_ie->nla_len = NLA_HDRLEN + NET_WLAN_ASSOC_IE_MAX + 1;
    oversized_header->nlmsg_len = ie_offset + NLA_ALIGN(oversized_ie->nla_len);
    check_ipv6_ack(fd, oversized, oversized_header->nlmsg_len, -LINUX_EMSGSIZE);
    connect.protection = 1;
    connect.rsn[20] = 0xc0;
    check_ipv6_ack(fd, &connect, sizeof(connect), -LINUX_EOPNOTSUPP);
    iface->wlan->capabilities.security |= NET_WLAN_SECURITY_PMF;
    check_ipv6_ack(fd, &connect, sizeof(connect), 0);
    const struct net_wlan_connect_security *policy = &wireless_last_request.security;
    assert(policy->wpa_versions == 2 && policy->pairwise_cipher == 0x000fac04 &&
           policy->group_cipher == 0x000fac04 && policy->akm_suite == 0x000fac02 &&
           policy->mfp == 1 &&
           policy->flags == (NET_WLAN_CONNECT_PRIVACY | NET_WLAN_CONNECT_CONTROL_PORT_NO_ENCRYPT));
    assert(policy->ie_length == sizeof(connect.rsn) && !memcmp(policy->ies, connect.rsn, sizeof(connect.rsn)));
    assert(iface->wlan->controlled_port && !iface->wlan->authorized);
    uint32_t membership = NL80211_MLME_GROUP;
    assert(!call(__NR_setsockopt, fd, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP,
                 (uintptr_t)&membership, sizeof(membership)));
    wireless_next_event = (struct net_wlan_event){
        .token = wireless_last_request.token, .type = NET_WLAN_CONNECT_RESULT,
        .bss = {.network = {.frequency = 2412, .bssid = {2, 0x51, 0x41, 0, 0, 1},
                            .ssid_len = 8, .ssid = "ReliefQA"}, .capability = 0x11, .beacon_interval = 100},
    };
    wireless_next_ies.length = wireless_next_ies.request_length = sizeof(connect.rsn);
    memcpy(wireless_next_ies.bytes, connect.rsn, sizeof(connect.rsn));
    memcpy(wireless_next_ies.bytes + sizeof(connect.rsn), connect.rsn, sizeof(connect.rsn));
    wireless_event_pending = true;
    net_wlan_service();
    int size = receive(fd, output, sizeof(output));
    assert(size > (int)(NLMSG_HDRLEN + GENL_HDRLEN));
    assert(((const struct genlmsghdr *)(const void *)(output + NLMSG_HDRLEN))->cmd == NL80211_CMD_CONNECT);
    for (unsigned type = NL80211_ATTR_REQ_IE; type <= NL80211_ATTR_RESP_IE; ++type) {
        const struct nlattr *ie = wireless_attribute(output + NLMSG_HDRLEN + GENL_HDRLEN,
            size - NLMSG_HDRLEN - GENL_HDRLEN, type);
        assert(ie && ie->nla_len == NLA_HDRLEN + sizeof(connect.rsn));
        assert(!memcmp(ie + 1, connect.rsn, sizeof(connect.rsn)));
    }
    assert(iface->wlan->association && !iface->wlan->authorized);
    task_netlink_release(&files[fd]); files[fd] = (struct task_file){0};
    net_wlan_detach(iface);
    wireless_admit = false;
    current = saved;
    assert(allocations == baseline && !netlink_sockets);
    puts("PASS nl80211 WPA2/PMF suites, bounded IE parsing, capability advertisement and association IEs");
}

/** @brief Bounded request storage for standard variable-length nl80211 attributes. */
struct wireless_auth_message {
    struct nlmsghdr header;
    struct genlmsghdr body;
    uint8_t attributes[1024];
};

/** @brief Begin a station-scoped request with its standard interface selector.
 * @param message Writable request. @param command Linux nl80211 command ID.
 */
static void wireless_auth_begin(struct wireless_auth_message *message, uint8_t command)
{
    memset(message, 0, sizeof(*message));
    message->header = (struct nlmsghdr){
        .nlmsg_len = NLMSG_HDRLEN + GENL_HDRLEN + NLA_HDRLEN + 4,
        .nlmsg_type = NL80211_FAMILY, .nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK, .nlmsg_seq = 9490,
    };
    message->body = (struct genlmsghdr){.cmd = command, .version = 1};
    struct nlattr selector = {NLA_HDRLEN + 4, NL80211_ATTR_IFINDEX};
    const uint32_t index = 2;
    memcpy(message->attributes, &selector, sizeof(selector));
    memcpy(message->attributes + NLA_HDRLEN, &index, sizeof(index));
}

/** @brief Append a copied aligned request attribute without exposing uninitialized padding.
 * @param message Bounded request. @param type Attribute ID.
 * @param data Borrowed value, nullable for a flag. @param length Readable bytes.
 */
static void wireless_auth_put(struct wireless_auth_message *message, uint16_t type,
                                 const void *data, unsigned length)
{
    unsigned offset = message->header.nlmsg_len;
    unsigned size = NLA_ALIGN(NLA_HDRLEN + length);
    assert(offset + size <= sizeof(*message));
    struct nlattr attr = {NLA_HDRLEN + length, type};
    memcpy((uint8_t *)message + offset, &attr, sizeof(attr));
    if (length) memcpy((uint8_t *)message + offset + NLA_HDRLEN, data, length);
    message->header.nlmsg_len += size;
}

/** @brief Exercise real socket-separated SAE registration, events, TX/status and cancellation. */
static void check_wireless_external_auth(void)
{
    unsigned baseline = allocations;
    struct task_struct saved = current;
    current.cap_effective = 1ULL << CAP_NET_ADMIN;
    wireless_admit = true;
    struct net_interface *iface = net_interface_get(NULL, 2);
    assert(!net_wlan_attach(iface));
    assert(!net_interface_set_up(NULL, 2, true));
    struct net_wlan_station *station = iface->wlan;
    station->capabilities.security = NET_WLAN_SECURITY_WPA2_PSK | NET_WLAN_SECURITY_PMF | NET_WLAN_SECURITY_SAE;
    int owner = call(__NR_socket, AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK, NETLINK_GENERIC, 0, 0);
    int management = call(__NR_socket, AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK, NETLINK_GENERIC, 0, 0);
    int command = call(__NR_socket, AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK, NETLINK_GENERIC, 0, 0);
    int observer = call(__NR_socket, AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK, NETLINK_GENERIC, 0, 0);
    assert(owner >= 0 && management >= 0 && command >= 0 && observer >= 0);
    uint32_t membership = NL80211_MLME_GROUP;
    assert(!call(__NR_setsockopt, observer, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP,
                 (uintptr_t)&membership, sizeof(membership)));
    struct wireless_auth_message message;
    const uint16_t auth_type = 0xb0, action_type = 0xd0;
    const uint8_t auth_match[2] = {3,0}, action_match[2] = {8,1};
    wireless_auth_begin(&message, NL80211_CMD_REGISTER_FRAME);
    wireless_auth_put(&message, NL80211_ATTR_FRAME_TYPE, &action_type, sizeof(action_type));
    wireless_auth_put(&message, NL80211_ATTR_FRAME_MATCH, action_match, sizeof(action_match));
    current.cap_effective = 0;
    check_ipv6_ack(management, &message, message.header.nlmsg_len, -LINUX_EPERM);
    current.cap_effective = 1ULL << CAP_NET_ADMIN;
    check_ipv6_ack(management, &message, message.header.nlmsg_len, 0);
    check_ipv6_ack(management, &message, message.header.nlmsg_len, -LINUX_EALREADY);
    wireless_auth_begin(&message, NL80211_CMD_REGISTER_FRAME);
    wireless_auth_put(&message, NL80211_ATTR_FRAME_TYPE, &auth_type, sizeof(auth_type));
    wireless_auth_put(&message, NL80211_ATTR_FRAME_MATCH, auth_match, sizeof(auth_match));
    allocation_fail_after = 3;
    assert(send_req(management, &message, message.header.nlmsg_len) == (int)message.header.nlmsg_len);
    allocation_fail_after = -1;
    uint8_t output[4096];
    assert(receive(management, output, sizeof(output)) > 0);
    assert(((const struct nlmsgerr *)(const void *)(output + NLMSG_HDRLEN))->error == -LINUX_ENOMEM);
    check_ipv6_ack(management, &message, message.header.nlmsg_len, 0);
    check_ipv6_ack(command, &message, message.header.nlmsg_len, -LINUX_EALREADY);
    wireless_auth_begin(&message, NL80211_CMD_REGISTER_FRAME);
    wireless_auth_put(&message, NL80211_ATTR_FRAME_TYPE, &auth_type, sizeof(auth_type));
    wireless_auth_put(&message, NL80211_ATTR_FRAME_MATCH, NULL, 0);
    check_ipv6_ack(command, &message, message.header.nlmsg_len, -LINUX_EALREADY);

    const uint32_t version = 2, cipher = 0x000fac04u, suite = 0x000fac08u, mfp = 1, auth = 4;
    const uint8_t pwe = 3;
    const uint8_t rsn[] = {48,20,1,0,0,15,172,4,1,0,0,15,172,4,1,0,0,15,172,8,0xc0,0};
    wireless_auth_begin(&message, NL80211_CMD_CONNECT);
    wireless_auth_put(&message, NL80211_ATTR_SSID, "ReliefQA", 8);
    wireless_auth_put(&message, NL80211_ATTR_WPA_VERSIONS, &version, sizeof(version));
    wireless_auth_put(&message, NL80211_ATTR_CIPHER_SUITES_PAIRWISE, &cipher, sizeof(cipher));
    wireless_auth_put(&message, NL80211_ATTR_CIPHER_SUITE_GROUP, &cipher, sizeof(cipher));
    wireless_auth_put(&message, NL80211_ATTR_AKM_SUITES, &suite, sizeof(suite));
    wireless_auth_put(&message, NL80211_ATTR_USE_MFP, &mfp, sizeof(mfp));
    wireless_auth_put(&message, NL80211_ATTR_AUTH_TYPE, &auth, sizeof(auth));
    wireless_auth_put(&message, NL80211_ATTR_IE, rsn, sizeof(rsn));
    wireless_auth_put(&message, NL80211_ATTR_SAE_PWE, &pwe, sizeof(pwe));
    check_ipv6_ack(owner, &message, message.header.nlmsg_len, -LINUX_EOPNOTSUPP);
    wireless_auth_put(&message, NL80211_ATTR_EXTERNAL_AUTH_SUPPORT, NULL, 0);
    check_ipv6_ack(owner, &message, message.header.nlmsg_len, 0);
    assert(station->pending.command == NET_WLAN_CONNECT && station->owner_port == nl_socket(&files[owner])->port);
    assert(wireless_last_request.security.flags & NET_WLAN_CONNECT_EXTERNAL_AUTH);
    const struct net_wlan_bss bss = {
        .network = {.frequency = 2412, .ssid_len = 8, .ssid = "ReliefQA", .bssid = {2,3,4,5,6,7}},
        .capability = 0x11, .beacon_interval = 100,
    };
    wireless_next_event = (struct net_wlan_event){
        .token = station->pending.token + 1, .type = NET_WLAN_EXTERNAL_AUTH_START, .bss = bss,
    };
    wireless_event_pending = true;
    net_wlan_service();
    assert(!station->external_auth && receive(owner, output, sizeof(output)) == -LINUX_EAGAIN);
    wireless_next_event.token = station->pending.token;
    wireless_event_pending = true;
    net_wlan_service();
    assert(station->external_auth);
    int length = receive(owner, output, sizeof(output));
    assert(length > (int)(NLMSG_HDRLEN + GENL_HDRLEN));
    assert(((const struct genlmsghdr *)(const void *)(output + NLMSG_HDRLEN))->cmd == NL80211_CMD_EXTERNAL_AUTH);
    const struct nlattr *action = wireless_attribute(output + NLMSG_HDRLEN + GENL_HDRLEN,
        length - NLMSG_HDRLEN - GENL_HDRLEN, NL80211_ATTR_EXTERNAL_AUTH_ACTION);
    assert(action && !*(const uint32_t *)(action + 1));
    assert(receive(observer, output, sizeof(output)) == -LINUX_EAGAIN);
    assert(receive(management, output, sizeof(output)) == -LINUX_EAGAIN);
    uint8_t frame[40] = {0xb0};
    memcpy(frame + 10, bss.network.bssid, 6);
    memcpy(frame + 16, bss.network.bssid, 6);
    frame[24] = 3;
    frame[26] = 1;
    wireless_next_event.type = NET_WLAN_MGMT_RECEIVED;
    wireless_next_ies.length = sizeof(frame);
    memcpy(wireless_next_ies.bytes, frame, sizeof(frame));
    wireless_event_pending = true;
    net_wlan_service();
    length = receive(management, output, sizeof(output));
    assert(length > (int)(NLMSG_HDRLEN + GENL_HDRLEN));
    assert(((const struct genlmsghdr *)(const void *)(output + NLMSG_HDRLEN))->cmd == NL80211_CMD_FRAME);
    const struct nlattr *received = wireless_attribute(output + NLMSG_HDRLEN + GENL_HDRLEN,
        length - NLMSG_HDRLEN - GENL_HDRLEN, NL80211_ATTR_FRAME);
    assert(received && received->nla_len == NLA_HDRLEN + sizeof(frame) && !memcmp(received + 1, frame, sizeof(frame)));
    assert(receive(observer, output, sizeof(output)) == -LINUX_EAGAIN);
    assert(receive(owner, output, sizeof(output)) == -LINUX_EAGAIN);

    wireless_auth_begin(&message, NL80211_CMD_FRAME);
    wireless_auth_put(&message, NL80211_ATTR_FRAME, frame, sizeof(frame));
    check_ipv6_ack(command, &message, message.header.nlmsg_len, -LINUX_EOPNOTSUPP);
    wireless_auth_put(&message, NL80211_ATTR_DONT_WAIT_FOR_ACK, NULL, 0);
    wireless_auth_admission = -LINUX_ENOBUFS;
    check_ipv6_ack(command, &message, message.header.nlmsg_len, -LINUX_ENOBUFS);
    wireless_auth_admission = 0;
    assert(send_req(command, &message, message.header.nlmsg_len) == (int)message.header.nlmsg_len);
    assert(receive(command, output, sizeof(output)) > 0);
    assert(((const struct genlmsghdr *)(const void *)(output + NLMSG_HDRLEN))->cmd == NL80211_CMD_FRAME);
    assert(receive(command, output, sizeof(output)) == NLMSG_HDRLEN + sizeof(struct nlmsgerr));
    assert(!((const struct nlmsgerr *)(const void *)(output + NLMSG_HDRLEN))->error);
    assert(wireless_last_auth.token == station->pending.token &&
        wireless_last_auth.operation == NET_WLAN_AUTH_TRANSMIT && wireless_last_auth.no_ack &&
        wireless_last_auth.length == sizeof(frame) && !memcmp(wireless_last_auth.frame, frame, sizeof(frame)));
    wireless_auth_put(&message, NL80211_ATTR_DONT_WAIT_FOR_ACK, NULL, 0);
    check_ipv6_ack(command, &message, message.header.nlmsg_len, -LINUX_EINVAL);

    const uint16_t status = 0;
    const uint8_t pmkid[16] = {1,2,3,4};
    wireless_auth_begin(&message, NL80211_CMD_EXTERNAL_AUTH);
    wireless_auth_put(&message, NL80211_ATTR_STATUS_CODE, &status, sizeof(status));
    check_ipv6_ack(command, &message, message.header.nlmsg_len, -LINUX_EINVAL);
    wireless_auth_put(&message, NL80211_ATTR_BSSID, bss.network.bssid, 6);
    wireless_auth_put(&message, NL80211_ATTR_SSID, bss.network.ssid, bss.network.ssid_len);
    wireless_auth_put(&message, NL80211_ATTR_PMKID, pmkid, sizeof(pmkid));
    current.cap_effective = 0;
    check_ipv6_ack(command, &message, message.header.nlmsg_len, -LINUX_EPERM);
    current.cap_effective = 1ULL << CAP_NET_ADMIN;
    check_ipv6_ack(command, &message, message.header.nlmsg_len, 0);
    assert(!station->external_auth && wireless_last_auth.operation == NET_WLAN_AUTH_STATUS &&
        wireless_last_auth.has_pmkid && !memcmp(wireless_last_auth.pmkid, pmkid, sizeof(pmkid)));
    check_ipv6_ack(command, &message, message.header.nlmsg_len, -LINUX_ENOTCONN);
    task_netlink_release(&files[owner]); files[owner] = (struct task_file){0};
    assert(!station->pending.command && !station->external_auth && station->stopping.command && iface->up);
    task_netlink_release(&files[management]); files[management] = (struct task_file){0};
    wireless_auth_begin(&message, NL80211_CMD_REGISTER_FRAME);
    wireless_auth_put(&message, NL80211_ATTR_FRAME_TYPE, &auth_type, sizeof(auth_type));
    wireless_auth_put(&message, NL80211_ATTR_FRAME_MATCH, auth_match, sizeof(auth_match));
    check_ipv6_ack(command, &message, message.header.nlmsg_len, 0);
    task_netlink_release(&files[command]); files[command] = (struct task_file){0};
    task_netlink_release(&files[observer]); files[observer] = (struct task_file){0};
    net_wlan_detach(iface);
    wireless_admit = false;
    current = saved;
    assert(allocations == baseline && !netlink_sockets);
    puts("PASS nl80211 SAE separate sockets, frame registration, unicast events, TX/status, duplicates and cancellation");
}

/** @brief Verify timed-out, detached and closed key requests release every reservation. */
static void check_wireless_key_lifetime(void)
{
    unsigned baseline = allocations;
    struct task_struct saved = current;
    current.cap_effective = 1ULL << CAP_NET_ADMIN;
    wireless_admit = true;
    struct net_interface *iface = net_interface_get(NULL, 2);
    assert(!net_wlan_attach(iface));
    int fd = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK, NETLINK_GENERIC, 0, 0);
    assert(fd >= 0);
    struct {
        struct nlmsghdr header;
        struct genlmsghdr body;
        struct nlattr identity;
        uint32_t index;
        struct nlattr key_index;
        uint8_t slot, padding[3];
    } request = {
        .header = {.nlmsg_len = sizeof(request), .nlmsg_type = NL80211_FAMILY,
                   .nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK, .nlmsg_seq = 9467},
        .body = {.cmd = NL80211_CMD_DEL_KEY, .version = 1},
        .identity = {NLA_HDRLEN + 4, NL80211_ATTR_IFINDEX}, .index = 2,
        .key_index = {NLA_HDRLEN + 1, NL80211_ATTR_KEY_IDX}, .slot = 1,
    };
    check_ipv6_ack(fd, &request, sizeof(request), -LINUX_ENOENT);
    iface->wlan->association = 100;
    assert(send_req(fd, &request, sizeof(request)) == sizeof(request));
    uint64_t deadline = iface->wlan->key_deadline_ms;
    uint64_t saved_time = uptime_ms;
    uptime_ms = deadline;
    net_wlan_service();
    uint8_t output[512];
    assert(receive(fd, output, sizeof(output)) > 0);
    assert(((const struct nlmsgerr *)(const void *)(output + NLMSG_HDRLEN))->error == -LINUX_ETIMEDOUT);
    assert(!iface->wlan->association && !iface->wlan->key_token && iface->wlan->stopping.command);
    wireless_next_event = (struct net_wlan_event){
        .token = wireless_last_key.token, .type = NET_WLAN_KEY_RESULT,
    };
    wireless_event_pending = true;
    net_wlan_service();
    assert(receive(fd, output, sizeof(output)) == -LINUX_EAGAIN);
    wireless_next_event = (struct net_wlan_event){
        .token = iface->wlan->stopping.token, .type = NET_WLAN_LINK_LOST,
    };
    wireless_event_pending = true;
    net_wlan_service();
    assert(!iface->wlan->stopping.command);
    iface->wlan->association = 200;
    assert(send_req(fd, &request, sizeof(request)) == sizeof(request));
    net_wlan_detach(iface);
    assert(receive(fd, output, sizeof(output)) > 0);
    assert(((const struct nlmsgerr *)(const void *)(output + NLMSG_HDRLEN))->error == -LINUX_ENODEV);
    assert(!nl_socket(&files[fd])->keys && !nl_socket(&files[fd])->queued_bytes);
    assert(!net_wlan_attach(iface));
    iface->wlan->association = 300;
    assert(send_req(fd, &request, sizeof(request)) == sizeof(request));
    assert(nl_socket(&files[fd])->keys);
    task_netlink_release(&files[fd]); files[fd] = (struct task_file){0};
    assert(!iface->wlan->association && !iface->wlan->key_token && iface->up);
    net_wlan_detach(iface);
    wireless_admit = false;
    uptime_ms = saved_time;
    current = saved;
    memset(&wireless_last_key, 0, sizeof(wireless_last_key));
    assert(allocations == baseline && !netlink_sockets);
    puts("PASS nl80211 key timeout, late completion, device detach and socket close cleanup");
}
