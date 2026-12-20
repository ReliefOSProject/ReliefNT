/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_NETLINK_INTERNAL_H
#define RELIEFNT_NETLINK_INTERNAL_H

#include <reliefnt/types.h>
#include <linux/genetlink.h>

struct netlink_message;
struct netlink_socket;
struct net_namespace;
struct net_interface;
struct net_wlan_event;
struct net_wlan_key_request;

/** @brief Bounded reply datagrams with retained queue reservations and a separate terminator. */
struct nl_builder {
    struct netlink_message *message, *completion;
    struct netlink_socket *socket;
    struct net_namespace *net_ns;
    uint32_t used, port, reserved;
};

/** @brief Begin one message in a reply datagram.
 * @param b Reply builder. @param type Message type. @param flags Linux flags.
 * @param seq Sequence number. @param body Requested body bytes. @return Body or NULL.
 */
void *nl_begin(struct nl_builder *b, uint16_t type, uint16_t flags, uint32_t seq, uint32_t body);

/** @brief Add one aligned attribute to an open message.
 * @param b Reply builder. @param start Message offset. @param type Attribute number.
 * @param data Borrowed bytes. @param length Value bytes. @return Zero or -ENOBUFS.
 */
int nl_attr(struct nl_builder *b, uint32_t start, uint16_t type, const void *data, uint32_t length);

/** @brief Emit a separate multipart completion.
 * @param b Reply builder. @param seq Sequence number. @return Zero or -ENOBUFS.
 */
int nl_done(struct nl_builder *b, uint32_t seq);

/** @brief Continue a multipart reply in a newly reserved bounded datagram.
 * @param b Socket-backed builder at a complete message boundary with nonempty data.
 * @return Zero, -ENOBUFS for insufficient receive space or -ENOMEM on allocation failure.
 * The previous datagram remains staged until the entire request succeeds.
 */
int nl_next_datagram(struct nl_builder *b);

#ifdef CONFIG_WLAN
#define NL80211_FAMILY GENL_START_ALLOC
#define NL80211_SCAN_GROUP 17u
#define NL80211_MLME_GROUP 18u
#define NL80211_CONFIG_GROUP 19u
#define NL_REQUEST_DEFERRED 1

/** @brief Reserve a key-command ACK and admit a nonblocking provider operation.
 * @param b Socket-backed reply builder. @param h Checked original key request.
 * @param iface Live station. @param request Parsed key operation, borrowed.
 * @return NL_REQUEST_DEFERRED on admission or negative errno. Completion uses
 * the original socket, sequence and reservation. No retained user pointer or
 * interface pointer crosses the asynchronous boundary.
 */
int nl_wlan_key_submit(struct nl_builder *b, const struct nlmsghdr *h,
                        struct net_interface *iface, struct net_wlan_key_request *request);

/** @brief Parse and authorize Linux station key requests with secret-copy erasure.
 * @param b Socket-backed builder. @param h Checked key-command framing.
 * @return Deferred admission or negative Linux errno. Enforces index, cipher,
 * peer, sequence and default-key policy before provider admission.
 */
int nl80211_key_request(struct nl_builder *b, const struct nlmsghdr *h);

/** @brief Parse privileged management registration, SAE TX and external-auth status.
 * @param b Socket-backed builder in its creating network scope.
 * @param h Checked generic-netlink request. @return Zero or negative errno.
 * Admission binds to the pending CONNECT and copies borrowed data at the provider.
 * Linux uses separate connect, management and command sockets, all privileged.
 */
int nl80211_auth_request(struct nl_builder *b, const struct nlmsghdr *h);

/** @brief Register a socket-owned management-body prefix for one station.
 * @param b Live socket-backed builder. @param ifindex Scoped interface identity.
 * @param type Complete management frame type. @param match Borrowed body prefix.
 * @param length Prefix extent, including a possible zero-length wildcard.
 * @return Zero or negative errno. Overlapping prefixes receive EALREADY. The
 * copied registration survives requests and is freed with its final socket OFD.
 */
int nl_wlan_register_frame(struct nl_builder *b, uint32_t ifindex, uint16_t type,
                              const uint8_t *match, uint16_t length);

/** @brief Close a nested attribute after appending its children.
 * @param b Reply builder. @param offset Valid previously opened attribute offset.
 */
void nl_nest_end(struct nl_builder *b, uint32_t offset);

/** @brief Identify wireless commands with multipart replies.
 * @param h Validated netlink header. @return True for an nl80211 dump.
 */
bool nl80211_is_dump(const struct nlmsghdr *h);

/** @brief Describe the station control family to a generic-netlink client.
 * @param b Reply builder. @param h Controller request. @param dump Include multipart flags.
 * @return Zero or -ENOBUFS.
 */
int nl80211_family(struct nl_builder *b, const struct nlmsghdr *h, bool dump);

/** @brief Dispatch a standard nl80211 station command in the socket's scope.
 * @param b Reply builder. @param h Validated netlink framing.
 * @return Zero or negative Linux errno for the common ACK path.
 */
int nl80211_request(struct nl_builder *b, const struct nlmsghdr *h);

/** @brief Encode a station event with Linux commands, IEEE status and timeout attributes.
 * @param b Kernel-originated event builder. @param iface Live interface.
 * @param event Validated station event. @param local True for local disconnection.
 * @param out_group Receives the scan or MLME group. @return Zero or negative errno.
 */
int nl80211_event(struct nl_builder *b, const struct net_interface *iface,
                  const struct net_wlan_event *event, bool local, uint32_t *out_group);
#endif
#endif
