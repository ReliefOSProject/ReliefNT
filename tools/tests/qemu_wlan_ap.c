/* SPDX-License-Identifier: Apache-2.0 */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>
#include "../../drivers/net/qemu_wlan/transport.h"

enum ap_policy { AP_ACCEPT, AP_REJECT, AP_SILENT };

struct access_point {
    struct net_wlan_bss bss;
    enum ap_policy policy;
};

static const struct access_point access_points[] = {
    {{{2412, {2, 81, 65, 0, 0, 1}, 8, 0, "ReliefQA"}, -4200, 1, 100}, AP_ACCEPT},
    {{{2437, {2, 81, 65, 0, 0, 2}, 10, 0, "ReliefDeny"}, -6200, 1, 100}, AP_REJECT},
    {{{2462, {2, 81, 65, 0, 0, 3}, 10, 0, "ReliefWait"}, -7100, 1, 100}, AP_SILENT},
};

struct backend {
    struct qemu_wlan_region *memory;
    uint64_t association;
    unsigned sent, received;
    int uplink;
    bool available;
};

/** @brief Fail the host fixture with its current system error.
 * @param operation Operation label. Does not return.
 */
static void fail(const char *operation)
{
    perror(operation);
    exit(EXIT_FAILURE);
}

/** @brief Check whether a visible AP matches a station's directed request.
 * @param target Requested filters. @param ap Candidate AP. @return True on a match.
 */
static bool matches(const struct net_wlan_target *target, const struct access_point *ap)
{
    static const uint8_t empty_bssid[6];
    const struct net_wlan_target *network = &ap->bss.network;
    return target->ssid_len <= sizeof(target->ssid) &&
           (!target->ssid_len || (target->ssid_len == network->ssid_len &&
                                  !memcmp(target->ssid, network->ssid, target->ssid_len))) &&
           (!target->frequency || network->frequency == target->frequency) &&
           (!memcmp(target->bssid, empty_bssid, 6) || !memcmp(target->bssid, network->bssid, 6));
}

/** @brief Publish a control event in a previously budgeted queue.
 * @param ap Active backend. @param event Copied event.
 */
static void emit(struct backend *ap, const struct net_wlan_event *event)
{
    uint32_t at;
    if (!qemu_wlan_write_slot(&ap->memory->events, &at)) {
        fputs("test AP event queue exhausted\n", stderr);
        exit(EXIT_FAILURE);
    }
    ap->memory->event[at % QEMU_WLAN_RING_SLOTS] = *event;
    qemu_wlan_publish(&ap->memory->events, at);
}

/** @brief Execute one station operation against the test access points.
 * @param ap Active backend. @param request Copied station command.
 */
static void handle(struct backend *ap, const struct qemu_wlan_request *request)
{
    struct net_wlan_event event = {.token = request->token};
    if (request->command == NET_WLAN_DISCONNECT) {
        ap->association = 0;
        event.type = NET_WLAN_LINK_LOST;
        event.reason = request->reason;
        emit(ap, &event);
        return;
    }
    if (request->command == NET_WLAN_SCAN) {
        for (size_t index = 0; index < sizeof(access_points) / sizeof(*access_points); ++index) {
            const struct access_point *candidate = &access_points[index];
            if ((!ap->available && candidate->policy == AP_ACCEPT) ||
                !matches(&request->target, candidate)) continue;
            event.type = NET_WLAN_SCAN_BSS;
            event.bss = candidate->bss;
            emit(ap, &event);
        }
        event.type = NET_WLAN_SCAN_DONE;
        emit(ap, &event);
        return;
    }
    if (request->command != NET_WLAN_CONNECT) return;

    const uint8_t *bssid = request->target.bssid;
    printf("[wlan-ap] connect bssid=%02x:%02x:%02x:%02x:%02x:%02x token=%llu\n",
           bssid[0], bssid[1], bssid[2], bssid[3], bssid[4], bssid[5],
           (unsigned long long)request->token);
    fflush(stdout);

    event.type = NET_WLAN_CONNECT_RESULT;
    event.status = 1; /* unspecified failure when no AP matches */
    for (size_t index = 0; index < sizeof(access_points) / sizeof(*access_points); ++index) {
        const struct access_point *candidate = &access_points[index];
        if (!matches(&request->target, candidate)) continue;
        if (candidate->policy == AP_SILENT) return;
        event.bss = candidate->bss;
        if (candidate->policy == AP_ACCEPT && ap->available) {
            event.status = 0;
            ap->association = request->token;
        } else {
            event.status = 17; /* association denied by AP */
        }
        break;
    }
    emit(ap, &event);
}

/** @brief Forward a bounded run of Ethernet frames from the associated station.
 * @param ap Active backend with a connected QEMU socket backend.
 */
static void send_frames(struct backend *ap)
{
    struct qemu_wlan_region *memory = ap->memory;
    uint32_t at;
    for (unsigned count = 0; count < QEMU_WLAN_RING_SLOTS && qemu_wlan_read_slot(&memory->tx, &at); ++count) {
        const struct qemu_wlan_frame *slot = &memory->transmit[at % QEMU_WLAN_RING_SLOTS];
        if (ap->association && ap->association == slot->association &&
            slot->length >= 14 && slot->length <= sizeof(slot->data)) {
            ssize_t bytes = send(ap->uplink, slot->data, slot->length, MSG_DONTWAIT | MSG_NOSIGNAL);
            if (bytes < 0 && (errno == EAGAIN || errno == EINTR)) return;
            if (bytes != (ssize_t)slot->length) fail("send WLAN frame");
            ++ap->sent;
        }
        qemu_wlan_release(&memory->tx, at);
    }
}

/** @brief Deliver Ethernet frames from the isolated uplink, tagging the association.
 * @param ap Active backend. Packets received while disconnected are discarded.
 */
static void receive_frames(struct backend *ap)
{
    struct qemu_wlan_region *memory = ap->memory;
    for (unsigned count = 0; count < QEMU_WLAN_RING_SLOTS; ++count) {
        uint32_t at = 0;
        if (ap->association && !qemu_wlan_write_slot(&memory->rx, &at)) return;
        uint8_t frame[QEMU_WLAN_FRAME_BYTES];
        ssize_t bytes = recv(ap->uplink, frame, sizeof(frame), MSG_DONTWAIT | MSG_TRUNC);
        if (bytes < 0 && (errno == EAGAIN || errno == EINTR)) return;
        if (bytes < 0) fail("receive WLAN frame");
        if (!ap->association || bytes < 14 || bytes > (ssize_t)sizeof(frame)) continue;
        struct qemu_wlan_frame *slot = &memory->receive[at % QEMU_WLAN_RING_SLOTS];
        slot->association = ap->association;
        slot->length = (uint32_t)bytes;
        memcpy(slot->data, frame, (size_t)bytes);
        qemu_wlan_publish(&memory->rx, at);
        ++ap->received;
    }
}

/** @brief Initialize a fresh shared test BAR, then publish its signature.
 * @param path Dedicated unmapped output file. @return Writable mapping.
 */
static struct qemu_wlan_region *create_region(const char *path)
{
    int fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) fail("open WLAN BAR backing file");
    if (ftruncate(fd, QEMU_WLAN_REGION_BYTES)) fail("size WLAN BAR");
    struct qemu_wlan_region *memory = mmap(NULL, QEMU_WLAN_REGION_BYTES,
                                          PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (memory == MAP_FAILED) fail("map WLAN BAR");
    close(fd);
    memory->size = QEMU_WLAN_REGION_BYTES;
    memory->version = QEMU_WLAN_VERSION;
    const uint8_t mac[6] = {2, 81, 82, 1, 0, 1};
    memcpy(memory->mac, mac, sizeof(mac));
    __atomic_store_n(&memory->signature, QEMU_WLAN_SIGNATURE, __ATOMIC_RELEASE);
    return memory;
}

/** @brief Apply one externally scheduled radio condition from the test harness.
 * @param ap Active backend. @param command 'd' drops the AP, 'r' restores it.
 */
static void control(struct backend *ap, char command)
{
    if (command == 'd') {
        ap->available = false;
        if (ap->association) {
            struct net_wlan_event event = {
                .token = ap->association, .type = NET_WLAN_LINK_LOST, .reason = 4,
            };
            ap->association = 0;
            emit(ap, &event);
        }
        puts("[wlan-ap] down");
    } else if (command == 'r') {
        ap->available = true;
        puts("[wlan-ap] up");
    }
    fflush(stdout);
}

/** @brief Run the host fixture and own only the inherited isolated test socket.
 * @param argc Argument count. @param argv BAR backing path and datagram descriptor.
 * @return Zero on orderly harness EOF, or nonzero on fixture failure.
 */
int main(int argc, char **argv)
{
    if (argc != 3) return 2;
    struct backend ap = {.memory = create_region(argv[1]), .uplink = atoi(argv[2]), .available = true};
    struct pollfd wait[] = {{STDIN_FILENO, POLLIN, 0}, {ap.uplink, POLLIN, 0}};
    puts("[wlan-ap] ready");
    fflush(stdout);
    for (;;) {
        int rc = poll(wait, sizeof(wait) / sizeof(*wait), 2);
        if (rc < 0 && errno == EINTR) continue;
        if (rc < 0) fail("poll test AP");
        if (wait[0].revents & (POLLIN | POLLHUP)) {
            char command;
            ssize_t bytes = read(STDIN_FILENO, &command, 1);
            if (!bytes) break;
            if (bytes < 0) fail("read test AP control");
            control(&ap, command);
        }
        if (!__atomic_load_n(&ap.memory->guest_online, __ATOMIC_ACQUIRE)) continue;

        uint32_t request_pos, event_pos;
        if (qemu_wlan_read_slot(&ap.memory->commands, &request_pos) &&
            qemu_wlan_write_slot(&ap.memory->events, &event_pos) &&
            event_pos - __atomic_load_n(&ap.memory->events.consumer, __ATOMIC_ACQUIRE) <=
                QEMU_WLAN_RING_SLOTS - (sizeof(access_points) / sizeof(*access_points) + 1)) {
            struct qemu_wlan_request request = ap.memory->request[request_pos % QEMU_WLAN_RING_SLOTS];
            qemu_wlan_release(&ap.memory->commands, request_pos);
            handle(&ap, &request);
        }
        send_frames(&ap);
        receive_frames(&ap);
    }
    printf("[wlan-ap] frames tx=%u rx=%u\n", ap.sent, ap.received);
    munmap(ap.memory, QEMU_WLAN_REGION_BYTES);
    return 0;
}
