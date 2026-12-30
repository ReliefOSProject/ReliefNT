/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __NET_WIRELESS_CORE_H
#define __NET_WIRELESS_CORE_H

#include <net/cfg80211.h>
#include <net/net_namespace.h>
#include <linux/jiffies.h>
#include <linux/workqueue.h>
#include <linux/errno.h>
#include <linux/string.h>

/* Private to cfg80211. Hardware drivers use only <net/cfg80211.h>. */
struct cfg80211_internal_bss {
    struct list_head list;
    refcount_t refcount;
    atomic_t hold;
    unsigned long ts;
    u64 ts_boottime, parent_tsf;
    u8 parent_bssid[ETH_ALEN];
    u8 ssid[IEEE80211_MAX_SSID_LEN];
    u8 ssid_len;
    struct cfg80211_bss pub;
};

struct cfg80211_registered_device {
    const struct cfg80211_ops *ops;
    struct list_head list;
    int wiphy_idx;
    u32 devlist_generation, wdev_id;
    char name[NL80211_WIPHY_NAME_MAXLEN + 1];
    struct cfg80211_scan_request *scan_req;
    spinlock_t bss_lock;
    struct list_head bss_list;
    u32 bss_generation, bss_entries;
    void *allocation;
    struct wiphy wiphy;
};

struct cfg80211_event {
    struct list_head list;
    enum nl80211_commands type;
    u16 status, reason;
    bool local, timed_out;
    enum nl80211_timeout_reason timeout_reason;
    u8 bssid[ETH_ALEN];
    struct cfg80211_bss *bss;
    struct cfg80211_external_auth_params auth;
    u32 frequency;
    s32 sig_dbm;
    size_t ie_len, req_ie_len;
    u8 data[];
};

/* A key operation may sleep in firmware. The netlink request owns a reserved
 * reply until the synchronous cfg80211 callback returns in process context. */
struct cfg80211_key {
    u64 token;
    enum nl80211_commands command;
    u32 cipher;
    u8 index, mode, default_types;
    bool pairwise, default_mgmt;
    u8 peer[ETH_ALEN], sequence_length, key_length, sequence[6], key[32];
};

struct cfg80211_conn {
    struct cfg80211_ssid ssid;
    struct ieee80211_channel *channel;
    u8 bssid[ETH_ALEN];
    bool connecting, disconnecting, control_port, external_auth, leave_pending;
    unsigned long deadline, key_deadline;
    struct cfg80211_external_auth_params auth;
    struct cfg80211_key key;
    struct delayed_work key_work;
    struct wireless_dev *wdev;
};

static inline struct cfg80211_registered_device *wiphy_to_rdev(struct wiphy *wiphy)
{
    return container_of(wiphy, struct cfg80211_registered_device, wiphy);
}
static inline struct cfg80211_internal_bss *bss_from_pub(struct cfg80211_bss *bss)
{
    return container_of(bss, struct cfg80211_internal_bss, pub);
}
static inline int get_wiphy_idx(struct wiphy *wiphy) { return wiphy_to_rdev(wiphy)->wiphy_idx; }
static inline u64 wdev_id(const struct wireless_dev *wdev)
{
    return ((u64)get_wiphy_idx(wdev->wiphy) << 32) | wdev->identifier;
}
static inline struct cfg80211_bss *cfg80211_current_bss(struct wireless_dev *wdev)
{
    return wdev->links[0].client.current_bss ? &wdev->links[0].client.current_bss->pub : NULL;
}

int cfg80211_register_wdev(struct wireless_dev *wdev, struct net_device *dev);
void cfg80211_unregister_wdev_locked(struct wireless_dev *wdev);
void cfg80211_bss_expire(struct cfg80211_registered_device *rdev);
void cfg80211_bss_free(struct cfg80211_registered_device *rdev);
void cfg80211_clear_scan(struct cfg80211_registered_device *rdev);
void cfg80211_process_scan_done(struct cfg80211_registered_device *rdev);
int cfg80211_scan(struct wireless_dev *wdev, struct cfg80211_scan_request *request);
void cfg80211_abort_scan(struct wireless_dev *wdev);
int cfg80211_connect(struct wireless_dev *wdev, struct cfg80211_connect_params *sme, u32 owner);
int cfg80211_disconnect(struct wireless_dev *wdev, u16 reason);
void cfg80211_leave(struct wireless_dev *wdev);
void cfg80211_release_wdev(struct wireless_dev *wdev);
void cfg80211_process_wdev_events(struct wireless_dev *wdev);
void cfg80211_process_rdev_events(void);
bool cfg80211_has_devices(void);
void cfg80211_release_owner(struct net *net, u32 port);
int cfg80211_change_station(struct wireless_dev *wdev, const u8 *bssid, bool authorized);
bool cfg80211_frame_allowed(const struct wireless_dev *wdev, const void *frame, u32 len);
int cfg80211_key_submit(struct wireless_dev *wdev, struct cfg80211_key *key);
void cfg80211_key_work(struct work_struct *work);
void cfg80211_key_cancel(struct wireless_dev *wdev, int err);
void netlink_wlan_key_complete(struct net *net, u32 ifindex, u64 token, int error);
int netlink_wlan_event(const struct net_interface *iface, const struct cfg80211_event *event);
struct net_interface *nl80211_get_interface(struct net *net, u32 ifindex, u64 id,
                                           bool has_phy, u32 phy);
#endif
