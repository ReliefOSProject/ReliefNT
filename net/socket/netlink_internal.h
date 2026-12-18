/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_NETLINK_INTERNAL_H
#define RELIEFNT_NETLINK_INTERNAL_H

#include <reliefnt/types.h>
#include <linux/genetlink.h>

struct netlink_message;
struct net_namespace;
struct net_interface;
struct net_wlan_event;

/** @brief Bounded reply builder with a separate multipart terminator. */
struct nl_builder {
    struct netlink_message *message, *completion;
    struct net_namespace *net_ns;
    uint32_t used, port;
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

#ifdef CONFIG_WLAN
#define NL80211_FAMILY GENL_START_ALLOC
#define NL80211_SCAN_GROUP 17u
#define NL80211_MLME_GROUP 18u
#define NL80211_CONFIG_GROUP 19u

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
