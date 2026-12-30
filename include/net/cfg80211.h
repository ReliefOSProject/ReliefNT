/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __NET_CFG80211_H
#define __NET_CFG80211_H
#include <linux/etherdevice.h>
#include <linux/ieee80211.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/rcupdate.h>
#include <uapi/linux/nl80211.h>

#define CFG80211_MAX_NUM_AKM_SUITES 10
#define MHZ_TO_KHZ(freq) ((freq) * 1000U)
#define KHZ_TO_MHZ(freq) ((freq) / 1000U)

struct wiphy;
struct wireless_dev;
struct cfg80211_conn;
struct cfg80211_internal_bss;
enum ieee80211_channel_flags {
    IEEE80211_CHAN_DISABLED = BIT(0),
    IEEE80211_CHAN_NO_IR = BIT(1),
    IEEE80211_CHAN_PSD = BIT(2),
    IEEE80211_CHAN_RADAR = BIT(3),
    IEEE80211_CHAN_NO_HT40PLUS = BIT(4),
    IEEE80211_CHAN_NO_HT40MINUS = BIT(5),
    IEEE80211_CHAN_NO_OFDM = BIT(6),
};

struct ieee80211_channel {
    enum nl80211_band band;
    u32 center_freq;
    u16 freq_offset, hw_value;
    u32 flags;
    int max_antenna_gain, max_power, max_reg_power;
    bool beacon_found;
    u32 orig_flags;
    int orig_mag, orig_mpwr;
    enum nl80211_dfs_state dfs_state;
    unsigned long dfs_state_entered;
    unsigned int dfs_cac_ms;
    s8 psd;
};

struct ieee80211_rate {
    u32 flags;
    u16 bitrate, hw_value, hw_value_short;
};

struct ieee80211_supported_band {
    struct ieee80211_channel *channels;
    struct ieee80211_rate *bitrates;
    enum nl80211_band band;
    int n_channels, n_bitrates;
};

enum ieee80211_bss_type {
    IEEE80211_BSS_TYPE_ESS, IEEE80211_BSS_TYPE_PBSS, IEEE80211_BSS_TYPE_IBSS,
    IEEE80211_BSS_TYPE_MBSS, IEEE80211_BSS_TYPE_ANY
};

enum ieee80211_privacy {
    IEEE80211_PRIVACY_ON, IEEE80211_PRIVACY_OFF, IEEE80211_PRIVACY_ANY
};

enum cfg80211_signal_type {
    CFG80211_SIGNAL_TYPE_NONE, CFG80211_SIGNAL_TYPE_MBM, CFG80211_SIGNAL_TYPE_UNSPEC
};

struct cfg80211_ssid {
    u8 ssid[IEEE80211_MAX_SSID_LEN];
    u8 ssid_len;
};

struct cfg80211_scan_info {
    u64 scan_start_tsf;
    u8 tsf_bssid[ETH_ALEN] __attribute__((aligned(2)));
    bool aborted;
};

struct cfg80211_scan_request {
    struct cfg80211_ssid *ssids;
    int n_ssids;
    u32 n_channels;
    const u8 *ie;
    size_t ie_len;
    u16 duration;
    bool duration_mandatory;
    u32 flags, rates[NUM_NL80211_BANDS];
    struct wireless_dev *wdev;
    u8 mac_addr[ETH_ALEN], mac_addr_mask[ETH_ALEN], bssid[ETH_ALEN];
    struct wiphy *wiphy;
    unsigned long scan_start;
    struct cfg80211_scan_info info;
    bool notified, no_cck, scan_6ghz;
    u32 n_6ghz_params;
    struct cfg80211_scan_6ghz_params *scan_6ghz_params;
    s8 tsf_report_link_id;
    struct ieee80211_channel *channels[];
};

struct cfg80211_inform_bss {
    struct ieee80211_channel *chan;
    s32 signal;
    u64 boottime_ns, parent_tsf;
    u8 parent_bssid[ETH_ALEN], chains;
    s8 chain_signal[IEEE80211_MAX_CHAINS];
    u8 restrict_use:1, use_for:7;
    u8 cannot_use_reasons;
    void *drv_data;
};

enum cfg80211_bss_frame_type {
    CFG80211_BSS_FTYPE_UNKNOWN, CFG80211_BSS_FTYPE_BEACON,
    CFG80211_BSS_FTYPE_PRESP, CFG80211_BSS_FTYPE_S1G_BEACON
};

struct cfg80211_bss_ies {
    u64 tsf;
    struct rcu_head rcu_head;
    int len;
    bool from_beacon;
    u8 data[];
};

struct cfg80211_bss {
    struct ieee80211_channel *channel;
    const struct cfg80211_bss_ies __rcu *ies;
    const struct cfg80211_bss_ies __rcu *beacon_ies;
    const struct cfg80211_bss_ies __rcu *proberesp_ies;
    struct cfg80211_bss *hidden_beacon_bss, *transmitted_bss;
    struct list_head nontrans_list;
    s32 signal;
    u16 beacon_interval, capability;
    u8 bssid[ETH_ALEN], chains;
    s8 chain_signal[IEEE80211_MAX_CHAINS];
    u8 proberesp_ecsa_stuck:1;
    u8 bssid_index, max_bssid_indicator;
    u8 use_for, cannot_use_reasons;
    u8 priv[] __attribute__((aligned(8)));
};

const struct element *ieee80211_bss_get_elem(struct cfg80211_bss *bss, u8 id);
static inline const u8 *ieee80211_bss_get_ie(struct cfg80211_bss *bss, u8 id)
{
    return (const u8 *)ieee80211_bss_get_elem(bss, id);
}

struct key_params {
    const u8 *key, *seq;
    int key_len, seq_len;
    u16 vlan_id;
    u32 cipher;
    enum nl80211_key_mode mode;
};

struct cfg80211_crypto_settings {
    u32 wpa_versions, cipher_group;
    int n_ciphers_pairwise;
    u32 ciphers_pairwise[NL80211_MAX_NR_CIPHER_SUITES];
    int n_akm_suites;
    u32 akm_suites[CFG80211_MAX_NUM_AKM_SUITES];
    bool control_port;
    __be16 control_port_ethertype;
    bool control_port_no_encrypt, control_port_over_nl80211, control_port_no_preauth;
    const u8 *psk, *sae_pwd;
    u8 sae_pwd_len;
    enum nl80211_sae_pwe_mechanism sae_pwe;
};

enum cfg80211_assoc_req_flags {
    ASSOC_REQ_DISABLE_HT = BIT(0),
    ASSOC_REQ_DISABLE_VHT = BIT(1),
    ASSOC_REQ_USE_RRM = BIT(2),
    CONNECT_REQ_EXTERNAL_AUTH_SUPPORT = BIT(3),
};

struct cfg80211_connect_params {
    struct ieee80211_channel *channel, *channel_hint;
    const u8 *bssid, *bssid_hint, *ssid;
    size_t ssid_len;
    enum nl80211_auth_type auth_type;
    const u8 *ie;
    size_t ie_len;
    bool privacy;
    enum nl80211_mfp mfp;
    struct cfg80211_crypto_settings crypto;
    const u8 *key;
    u8 key_len, key_idx;
    u32 flags;
    int bg_scan_period;
    bool pbss;
    const u8 *prev_bssid;
    bool want_1x;
};

struct cfg80211_connect_resp_params {
    int status;
    const u8 *req_ie;
    size_t req_ie_len;
    const u8 *resp_ie;
    size_t resp_ie_len;
    enum nl80211_timeout_reason timeout_reason;
    const u8 *ap_mld_addr;
    u16 valid_links;
    struct {
        const u8 *addr, *bssid;
        struct cfg80211_bss *bss;
        u16 status;
    } links[IEEE80211_MLD_MAX_NUM_LINKS];
};

struct cfg80211_mgmt_tx_params {
    struct ieee80211_channel *chan;
    bool offchan;
    unsigned int wait;
    const u8 *buf;
    size_t len;
    bool no_cck, dont_wait_for_ack;
    int n_csa_offsets;
    const u16 *csa_offsets;
    int link_id;
};

struct cfg80211_rx_info {
    int freq, sig_dbm;
    bool have_link_id;
    u8 link_id;
    const u8 *buf;
    size_t len;
    u32 flags;
    u64 rx_tstamp, ack_tstamp;
};

struct cfg80211_external_auth_params {
    enum nl80211_external_auth_action action;
    u8 bssid[ETH_ALEN];
    struct cfg80211_ssid ssid;
    unsigned int key_mgmt_suite;
    u16 status;
    const u8 *pmkid;
    u8 mld_addr[ETH_ALEN];
};

struct cfg80211_ops {
    int (*add_key)(struct wiphy *, struct net_device *, int link_id, u8 key_index,
                   bool pairwise, const u8 *mac_addr, struct key_params *params);
    int (*del_key)(struct wiphy *, struct net_device *, int link_id, u8 key_index,
                   bool pairwise, const u8 *mac_addr);
    int (*set_default_key)(struct wiphy *, struct net_device *, int link_id, u8 key_index,
                           bool unicast, bool multicast);
    int (*set_default_mgmt_key)(struct wiphy *, struct net_device *, int link_id, u8 key_index);
    int (*scan)(struct wiphy *, struct cfg80211_scan_request *);
    void (*abort_scan)(struct wiphy *, struct wireless_dev *);
    int (*connect)(struct wiphy *, struct net_device *, struct cfg80211_connect_params *);
    int (*disconnect)(struct wiphy *, struct net_device *, u16 reason_code);
    int (*mgmt_tx)(struct wiphy *, struct wireless_dev *, struct cfg80211_mgmt_tx_params *,
                   u64 *cookie);
    int (*external_auth)(struct wiphy *, struct net_device *, struct cfg80211_external_auth_params *);
};

struct wiphy {
    struct mutex mtx;
    u8 perm_addr[ETH_ALEN], addr_mask[ETH_ALEN];
    u16 interface_modes, software_iftypes;
    u32 flags, regulatory_flags, features;
    u8 ext_features[(NUM_NL80211_EXT_FEATURES + 7) / 8];
    enum cfg80211_signal_type signal_type;
    int bss_priv_size;
    u8 max_scan_ssids;
    u16 max_scan_ie_len;
    int n_cipher_suites;
    const u32 *cipher_suites;
    int n_akm_suites;
    const u32 *akm_suites;
    u8 retry_short, retry_long;
    u32 frag_threshold, rts_threshold;
    const void *privid;
    struct ieee80211_supported_band *bands[NUM_NL80211_BANDS];
    struct device dev;
    struct list_head wdev_list;
    bool registered;
    u16 max_num_akm_suites;
    char priv[] __attribute__((aligned(NETDEV_ALIGN)));
};

struct wireless_dev {
    struct wiphy *wiphy;
    enum nl80211_iftype iftype;
    struct list_head list;
    struct net_device *netdev;
    u32 identifier;
    bool use_4addr, is_running, registered, registering;
    u8 address[ETH_ALEN];
    struct cfg80211_conn *conn;
    u32 conn_owner_nlportid;
    bool connected;
    spinlock_t event_lock;
    struct list_head event_list;
    union {
        struct {
            u8 connected_addr[ETH_ALEN] __attribute__((aligned(2)));
            u8 ssid[IEEE80211_MAX_SSID_LEN], ssid_len;
        } client;
    } u;
    struct {
        u8 addr[ETH_ALEN] __attribute__((aligned(2)));
        struct { struct cfg80211_internal_bss *current_bss; } client;
        bool cac_started;
        unsigned long cac_start_time;
        unsigned int cac_time_ms;
    } links[IEEE80211_MLD_MAX_NUM_LINKS];
    u16 valid_links;
};

static inline const u8 *wdev_address(struct wireless_dev *wdev)
{
    return wdev->netdev ? wdev->netdev->dev_addr : wdev->address;
}

struct wiphy *wiphy_new_nm(const struct cfg80211_ops *ops, int sizeof_priv, const char *name);
static inline struct wiphy *wiphy_new(const struct cfg80211_ops *ops, int sizeof_priv)
{
    return wiphy_new_nm(ops, sizeof_priv, NULL);
}
int wiphy_register(struct wiphy *wiphy);
void wiphy_unregister(struct wiphy *wiphy);
void wiphy_free(struct wiphy *wiphy);
static inline void *wiphy_priv(struct wiphy *wiphy) { return wiphy->priv; }
static inline struct wiphy *priv_to_wiphy(void *priv)
{
    return (struct wiphy *)((char *)priv - offsetof(struct wiphy, priv));
}
static inline void set_wiphy_dev(struct wiphy *wiphy, struct device *dev) { wiphy->dev.parent = dev; }
static inline struct device *wiphy_dev(struct wiphy *wiphy) { return wiphy->dev.parent; }
static inline const char *wiphy_name(const struct wiphy *wiphy) { return dev_name(&wiphy->dev); }
static inline void wiphy_lock(struct wiphy *wiphy) { mutex_lock(&wiphy->mtx); }
static inline void wiphy_unlock(struct wiphy *wiphy) { mutex_unlock(&wiphy->mtx); }
static inline void wiphy_ext_feature_set(struct wiphy *wiphy, enum nl80211_ext_feature_index ft)
{
    wiphy->ext_features[ft / 8] |= BIT(ft % 8);
}
static inline bool wiphy_ext_feature_isset(struct wiphy *wiphy, enum nl80211_ext_feature_index ft)
{
    return wiphy->ext_features[ft / 8] & BIT(ft % 8);
}

bool ieee80211_operating_class_to_band(u8 operating_class, enum nl80211_band *band);
u32 ieee80211_channel_to_freq_khz(int chan, enum nl80211_band band);
int ieee80211_freq_khz_to_channel(u32 freq);
struct ieee80211_channel *ieee80211_get_channel_khz(struct wiphy *wiphy, u32 freq);
static inline int ieee80211_channel_to_frequency(int chan, enum nl80211_band band)
{
    return KHZ_TO_MHZ(ieee80211_channel_to_freq_khz(chan, band));
}
static inline int ieee80211_frequency_to_channel(int freq)
{
    return ieee80211_freq_khz_to_channel(MHZ_TO_KHZ(freq));
}
static inline struct ieee80211_channel *ieee80211_get_channel(struct wiphy *wiphy, int freq)
{
    return ieee80211_get_channel_khz(wiphy, MHZ_TO_KHZ(freq));
}

int cfg80211_register_netdevice(struct net_device *dev);
void cfg80211_unregister_wdev(struct wireless_dev *wdev);
static inline void cfg80211_unregister_netdevice(struct net_device *dev)
{
    cfg80211_unregister_wdev(dev->ieee80211_ptr);
}

const struct element *cfg80211_find_elem_match(u8 eid, const u8 *ies, unsigned int len,
    const u8 *match, unsigned int match_len, unsigned int match_offset);
const struct element *cfg80211_find_vendor_elem(unsigned int oui, int oui_type,
                                                 const u8 *ies, unsigned int len);
static inline const struct element *cfg80211_find_elem(u8 eid, const u8 *ies, unsigned int len)
{
    return cfg80211_find_elem_match(eid, ies, len, NULL, 0, 0);
}
static inline const u8 *cfg80211_find_vendor_ie(unsigned int oui, int oui_type,
                                                const u8 *ies, unsigned int len)
{
    return (const u8 *)cfg80211_find_vendor_elem(oui, oui_type, ies, len);
}
static inline const u8 *cfg80211_find_ie_match(u8 eid, const u8 *ies, unsigned int len,
    const u8 *match, unsigned int match_len, unsigned int match_offset)
{
    if (match_len ? match_offset < 2 : match_offset != 0) return NULL;
    return (const u8 *)cfg80211_find_elem_match(eid, ies, len, match, match_len,
                                                match_len ? match_offset - 2 : 0);
}
static inline const u8 *cfg80211_find_ie(u8 eid, const u8 *ies, int len)
{
    return len < 0 ? NULL : cfg80211_find_ie_match(eid, ies, len, NULL, 0, 0);
}

void cfg80211_bss_flush(struct wiphy *wiphy);
void cfg80211_scan_done(struct cfg80211_scan_request *request, struct cfg80211_scan_info *info);
struct cfg80211_bss *cfg80211_inform_bss_data(struct wiphy *wiphy, struct cfg80211_inform_bss *data,
    enum cfg80211_bss_frame_type ftype, const u8 *bssid, u64 tsf, u16 capability,
    u16 beacon_interval, const u8 *ie, size_t ielen, gfp_t gfp);
static inline struct cfg80211_bss *cfg80211_inform_bss(struct wiphy *wiphy,
    struct ieee80211_channel *rx_channel, enum cfg80211_bss_frame_type ftype,
    const u8 *bssid, u64 tsf, u16 capability, u16 beacon_interval,
    const u8 *ie, size_t ielen, s32 signal, gfp_t gfp)
{
    struct cfg80211_inform_bss data = { .chan = rx_channel, .signal = signal };
    return cfg80211_inform_bss_data(wiphy, &data, ftype, bssid, tsf, capability,
                                    beacon_interval, ie, ielen, gfp);
}
struct cfg80211_bss *__cfg80211_get_bss(struct wiphy *wiphy, struct ieee80211_channel *channel,
    const u8 *bssid, const u8 *ssid, size_t ssid_len, enum ieee80211_bss_type bss_type,
    enum ieee80211_privacy privacy, u32 use_for);
static inline struct cfg80211_bss *cfg80211_get_bss(struct wiphy *wiphy,
    struct ieee80211_channel *channel, const u8 *bssid, const u8 *ssid, size_t ssid_len,
    enum ieee80211_bss_type bss_type, enum ieee80211_privacy privacy)
{
    return __cfg80211_get_bss(wiphy, channel, bssid, ssid, ssid_len, bss_type,
                              privacy, NL80211_BSS_USE_FOR_NORMAL);
}
void cfg80211_ref_bss(struct wiphy *wiphy, struct cfg80211_bss *bss);
void cfg80211_put_bss(struct wiphy *wiphy, struct cfg80211_bss *bss);
void cfg80211_unlink_bss(struct wiphy *wiphy, struct cfg80211_bss *bss);

void cfg80211_connect_done(struct net_device *dev, struct cfg80211_connect_resp_params *params,
                          gfp_t gfp);
static inline void cfg80211_connect_bss(struct net_device *dev, const u8 *bssid,
    struct cfg80211_bss *bss, const u8 *req_ie, size_t req_ie_len, const u8 *resp_ie,
    size_t resp_ie_len, int status, gfp_t gfp, enum nl80211_timeout_reason timeout_reason)
{
    struct cfg80211_connect_resp_params params = {
        .status = status, .timeout_reason = timeout_reason,
        .req_ie = req_ie, .req_ie_len = req_ie_len,
        .resp_ie = resp_ie, .resp_ie_len = resp_ie_len,
        .links[0] = { .bssid = bssid, .bss = bss },
    };
    cfg80211_connect_done(dev, &params, gfp);
}
static inline void cfg80211_connect_result(struct net_device *dev, const u8 *bssid,
    const u8 *req_ie, size_t req_ie_len, const u8 *resp_ie, size_t resp_ie_len,
    u16 status, gfp_t gfp)
{
    cfg80211_connect_bss(dev, bssid, NULL, req_ie, req_ie_len, resp_ie, resp_ie_len,
                         status, gfp, NL80211_TIMEOUT_UNSPECIFIED);
}
static inline void cfg80211_connect_timeout(struct net_device *dev, const u8 *bssid,
    const u8 *req_ie, size_t req_ie_len, gfp_t gfp, enum nl80211_timeout_reason timeout_reason)
{
    cfg80211_connect_bss(dev, bssid, NULL, req_ie, req_ie_len, NULL, 0, -1, gfp, timeout_reason);
}
void cfg80211_disconnected(struct net_device *dev, u16 reason, const u8 *ie, size_t ie_len,
                           bool locally_generated, gfp_t gfp);
int cfg80211_external_auth_request(struct net_device *dev,
                                    struct cfg80211_external_auth_params *params, gfp_t gfp);
bool cfg80211_rx_mgmt_ext(struct wireless_dev *wdev, struct cfg80211_rx_info *info);
static inline bool cfg80211_rx_mgmt_khz(struct wireless_dev *wdev, int freq, int sig_dbm,
                                         const u8 *buf, size_t len, u32 flags)
{
    struct cfg80211_rx_info info = {
        .freq = freq, .sig_dbm = sig_dbm, .buf = buf, .len = len, .flags = flags,
    };
    return cfg80211_rx_mgmt_ext(wdev, &info);
}
static inline bool cfg80211_rx_mgmt(struct wireless_dev *wdev, int freq, int sig_dbm,
                                     const u8 *buf, size_t len, u32 flags)
{
    return cfg80211_rx_mgmt_khz(wdev, MHZ_TO_KHZ(freq), sig_dbm, buf, len, flags);
}
#endif
