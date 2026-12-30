/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __LINUX_NETLINK_H
#define __LINUX_NETLINK_H

#include <linux/types.h>
#include <uapi/linux/netlink.h>

#define NETLINK_MAX_COOKIE_LEN 20
#define NETLINK_MAX_FMTMSG_LEN 80
struct nla_policy;
struct netlink_ext_ack {
    const char *_msg;
    const struct nlattr *bad_attr;
    const struct nla_policy *policy;
    const struct nlattr *miss_nest;
    u16 miss_type;
    u8 cookie[NETLINK_MAX_COOKIE_LEN];
    u8 cookie_len;
    char _msg_buf[NETLINK_MAX_FMTMSG_LEN];
};

#define NL_SET_ERR_MSG(ack, text) do { \
    struct netlink_ext_ack *__ack = (ack); \
    if (__ack) __ack->_msg = (text); \
} while (0)
#define NL_SET_BAD_ATTR(ack, attr) do { \
    struct netlink_ext_ack *__ack = (ack); \
    if (__ack) __ack->bad_attr = (attr); \
} while (0)
#define NL_SET_ERR_MSG_ATTR(ack, attr, text) do { \
    struct netlink_ext_ack *__report = (ack); \
    NL_SET_BAD_ATTR(__report, attr); \
    NL_SET_ERR_MSG(__report, text); \
} while (0)
#endif
