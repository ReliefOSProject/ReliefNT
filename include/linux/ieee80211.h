/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_IEEE80211_H
#define _LINUX_IEEE80211_H
#include <linux/bits.h>
#include <linux/types.h>

#define IEEE80211_MAX_SSID_LEN 32
#define IEEE80211_MAX_DATA_LEN 2304
#define IEEE80211_MAX_CHAINS 4
#define IEEE80211_MLD_MAX_NUM_LINKS 15
#define IEEE80211_STYPE_PROBE_RESP 0x0050
#define IEEE80211_STYPE_BEACON 0x0080
#define IEEE80211_STYPE_AUTH 0x00b0
#define IEEE80211_STYPE_ACTION 0x00d0
#define IEEE80211_PRIVACY(x) ((x) ? IEEE80211_PRIVACY_ON : IEEE80211_PRIVACY_OFF)
#define WLAN_CAPABILITY_ESS BIT(0)
#define WLAN_CAPABILITY_IBSS BIT(1)
#define WLAN_CAPABILITY_PRIVACY BIT(4)
#define WLAN_CIPHER_SUITE_CCMP 0x000fac04U
#define WLAN_CIPHER_SUITE_AES_CMAC 0x000fac06U
#define WLAN_AKM_SUITE_PSK 0x000fac02U
#define WLAN_AKM_SUITE_SAE 0x000fac08U
#define WLAN_PMKID_LEN 16

enum ieee80211_statuscode {
    WLAN_STATUS_SUCCESS = 0,
    WLAN_STATUS_UNSPECIFIED_FAILURE = 1,
};
enum ieee80211_reasoncode {
    WLAN_REASON_UNSPECIFIED = 1,
    WLAN_REASON_DEAUTH_LEAVING = 3,
};
struct element {
    u8 id, datalen;
    u8 data[];
} __attribute__((packed));

#define for_each_element(elem, bytes, len) \
    for ((elem) = (const struct element *)(bytes); \
         (size_t)((const u8 *)(elem) - (const u8 *)(bytes)) + sizeof(*(elem)) <= (size_t)(len) && \
         (size_t)((const u8 *)(elem) - (const u8 *)(bytes)) + sizeof(*(elem)) + (elem)->datalen <= (size_t)(len); \
         (elem) = (const struct element *)((elem)->data + (elem)->datalen))
#define for_each_element_id(elem, eid, bytes, len) \
    for_each_element(elem, bytes, len) if ((elem)->id == (eid))

enum ieee80211_eid {
    WLAN_EID_SSID = 0,
    WLAN_EID_SUPP_RATES = 1,
    WLAN_EID_DS_PARAMS = 3,
    WLAN_EID_RSN = 48,
    WLAN_EID_SUPPORTED_REGULATORY_CLASSES = 59,
    WLAN_EID_VENDOR_SPECIFIC = 221,
};
#endif
