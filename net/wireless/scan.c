/* SPDX-License-Identifier: Apache-2.0 */
#include "core.h"

#define IEEE80211_SCAN_RESULT_EXPIRE (30 * HZ)
#define BSS_ENTRIES_LIMIT 1000

const struct element *cfg80211_find_elem_match(u8 eid, const u8 *ies, unsigned int len,
    const u8 *match, unsigned int match_len, unsigned int match_offset)
{
    if (!ies || (match_len && !match)) return NULL;
    const struct element *elem;
    for_each_element_id(elem, eid, ies, len) {
        if (match_offset > elem->datalen || match_len > elem->datalen - match_offset) continue;
        if (!match_len || !memcmp(elem->data + match_offset, match, match_len)) return elem;
    }
    return NULL;
}
EXPORT_SYMBOL(cfg80211_find_elem_match);

const struct element *cfg80211_find_vendor_elem(unsigned int oui, int oui_type,
                                                 const u8 *ies, unsigned int len)
{
    if (oui_type > UINT8_MAX) return NULL;
    const u8 prefix[] = { oui >> 16, oui >> 8, oui, oui_type };
    const struct element *elem = cfg80211_find_elem_match(WLAN_EID_VENDOR_SPECIFIC, ies,
        len, prefix, oui_type < 0 ? 3 : 4, 0);
    return elem && elem->datalen >= 4 ? elem : NULL;
}
EXPORT_SYMBOL(cfg80211_find_vendor_elem);

const struct element *ieee80211_bss_get_elem(struct cfg80211_bss *bss, u8 id)
{
    const struct cfg80211_bss_ies *ies = rcu_dereference(bss->ies);
    return ies ? cfg80211_find_elem(id, ies->data, ies->len) : NULL;
}
EXPORT_SYMBOL(ieee80211_bss_get_elem);

static bool valid_elements(const u8 *ie, size_t length)
{
    if (length > IEEE80211_MAX_DATA_LEN || (length && !ie)) return false;
    bool have_ssid = false;
    for (size_t offset = 0; offset < length;) {
        if (length - offset < 2 || ie[offset + 1] > length - offset - 2) return false;
        if (ie[offset] == WLAN_EID_SSID) {
            if (have_ssid || ie[offset + 1] > IEEE80211_MAX_SSID_LEN) return false;
            have_ssid = true;
        }
        offset += 2 + ie[offset + 1];
    }
    return true;
}

static void bss_put(struct cfg80211_internal_bss *bss)
{
    if (!refcount_dec_and_test(&bss->refcount)) return;
    /* ies is an alias, never a third owner. */
    kfree_rcu((struct cfg80211_bss_ies *)bss->pub.beacon_ies, rcu_head);
    kfree_rcu((struct cfg80211_bss_ies *)bss->pub.proberesp_ies, rcu_head);
    kfree(bss);
}

void cfg80211_put_bss(struct wiphy *wiphy, struct cfg80211_bss *bss)
{
    (void)wiphy;
    if (bss) bss_put(bss_from_pub(bss));
}
EXPORT_SYMBOL(cfg80211_put_bss);

void cfg80211_ref_bss(struct wiphy *wiphy, struct cfg80211_bss *bss)
{
    (void)wiphy;
    if (bss) refcount_inc(&bss_from_pub(bss)->refcount);
}
EXPORT_SYMBOL(cfg80211_ref_bss);

static void unlink_bss(struct cfg80211_registered_device *rdev, struct cfg80211_internal_bss *bss)
{
    list_del_init(&bss->list);
    --rdev->bss_entries;
    ++rdev->bss_generation;
    bss_put(bss);
}

void cfg80211_unlink_bss(struct wiphy *wiphy, struct cfg80211_bss *pub)
{
    if (!pub) return;
    struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
    struct cfg80211_internal_bss *bss = bss_from_pub(pub);
    unsigned long flags;
    spin_lock_irqsave(&rdev->bss_lock, flags);
    if (!list_empty(&bss->list)) unlink_bss(rdev, bss);
    spin_unlock_irqrestore(&rdev->bss_lock, flags);
}
EXPORT_SYMBOL(cfg80211_unlink_bss);

static bool bss_expired(struct cfg80211_internal_bss *bss, unsigned long now)
{
    return !atomic_read(&bss->hold) && time_after(now, bss->ts + IEEE80211_SCAN_RESULT_EXPIRE);
}

static void expire_before(struct cfg80211_registered_device *rdev, unsigned long cutoff, bool all)
{
    unsigned long flags;
    struct cfg80211_internal_bss *bss, *next;
    spin_lock_irqsave(&rdev->bss_lock, flags);
    u32 generation = rdev->bss_generation;
    list_for_each_entry_safe(bss, next, &rdev->bss_list, list)
        if (all || (!atomic_read(&bss->hold) && time_before(bss->ts, cutoff)))
            unlink_bss(rdev, bss);
    if (generation != rdev->bss_generation) rdev->bss_generation = generation + 1;
    spin_unlock_irqrestore(&rdev->bss_lock, flags);
}

void cfg80211_bss_expire(struct cfg80211_registered_device *rdev)
{
    expire_before(rdev, jiffies - IEEE80211_SCAN_RESULT_EXPIRE, false);
}

void cfg80211_bss_flush(struct wiphy *wiphy)
{
    expire_before(wiphy_to_rdev(wiphy), jiffies, false);
}
EXPORT_SYMBOL(cfg80211_bss_flush);

void cfg80211_bss_free(struct cfg80211_registered_device *rdev)
{
    expire_before(rdev, 0, true);
}

static bool same_ssid(const struct cfg80211_internal_bss *bss, const u8 *ssid, size_t len)
{
    return bss->ssid_len == len && (!len || !memcmp(bss->ssid, ssid, len));
}

struct cfg80211_bss *__cfg80211_get_bss(struct wiphy *wiphy, struct ieee80211_channel *channel,
    const u8 *bssid, const u8 *ssid, size_t ssid_len, enum ieee80211_bss_type bss_type,
    enum ieee80211_privacy privacy, u32 use_for)
{
    struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
    unsigned long flags, now = jiffies;
    struct cfg80211_internal_bss *bss;
    struct cfg80211_bss *found = NULL;
    spin_lock_irqsave(&rdev->bss_lock, flags);
    list_for_each_entry(bss, &rdev->bss_list, list) {
        struct cfg80211_bss *pub = &bss->pub;
        if ((channel && pub->channel != channel) ||
            (bssid && memcmp(bssid, pub->bssid, ETH_ALEN)) ||
            (ssid && !same_ssid(bss, ssid, ssid_len)) ||
            (use_for & ~pub->use_for) || bss_expired(bss, now)) continue;
        if (privacy != IEEE80211_PRIVACY_ANY &&
            IEEE80211_PRIVACY(pub->capability & WLAN_CAPABILITY_PRIVACY) != privacy) continue;
        if (bss_type != IEEE80211_BSS_TYPE_ANY) {
            u16 type = pub->capability & (WLAN_CAPABILITY_ESS | WLAN_CAPABILITY_IBSS);
            if (bss_type == IEEE80211_BSS_TYPE_ESS && type != WLAN_CAPABILITY_ESS) continue;
            if (bss_type == IEEE80211_BSS_TYPE_IBSS && type != WLAN_CAPABILITY_IBSS) continue;
            if (bss_type != IEEE80211_BSS_TYPE_ESS && bss_type != IEEE80211_BSS_TYPE_IBSS) continue;
        }
        refcount_inc(&bss->refcount);
        found = pub;
        break;
    }
    spin_unlock_irqrestore(&rdev->bss_lock, flags);
    return found;
}
EXPORT_SYMBOL(__cfg80211_get_bss);

struct cfg80211_bss *cfg80211_inform_bss_data(struct wiphy *wiphy, struct cfg80211_inform_bss *data,
    enum cfg80211_bss_frame_type ftype, const u8 *bssid, u64 tsf, u16 capability,
    u16 beacon_interval, const u8 *ie, size_t ielen, gfp_t gfp)
{
    if (!wiphy || !wiphy->registered || !data || !data->chan || !bssid ||
        !is_valid_ether_addr(bssid) || !valid_elements(ie, ielen) ||
        (data->chan->flags & IEEE80211_CHAN_DISABLED) ||
        (wiphy->signal_type == CFG80211_SIGNAL_TYPE_UNSPEC && (u32)data->signal > 100))
        return NULL;
    u32 frequency = MHZ_TO_KHZ(data->chan->center_freq) + data->chan->freq_offset;
    if (ieee80211_get_channel_khz(wiphy, frequency) != data->chan) return NULL;

    struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
    struct cfg80211_internal_bss *entry = kzalloc(sizeof(*entry) + wiphy->bss_priv_size, gfp);
    if (!entry) return NULL;
    struct cfg80211_bss_ies *ies = kzalloc(sizeof(*ies) + ielen, gfp);
    if (!ies) { kfree(entry); return NULL; }
    ies->tsf = tsf;
    ies->len = ielen;
    ies->from_beacon = ftype == CFG80211_BSS_FTYPE_BEACON ||
                       ftype == CFG80211_BSS_FTYPE_S1G_BEACON;
    if (ielen) memcpy(ies->data, ie, ielen);
    const u8 *ssid = cfg80211_find_ie(WLAN_EID_SSID, ies->data, ies->len);
    if (ssid) memcpy(entry->ssid, ssid + 2, ssid[1]);
    entry->ssid_len = ssid ? ssid[1] : 0;
    entry->ts_boottime = data->boottime_ns;
    entry->parent_tsf = data->parent_tsf;
    memcpy(entry->parent_bssid, data->parent_bssid, ETH_ALEN);
    entry->ts = jiffies;
    struct cfg80211_bss *pub = &entry->pub;
    INIT_LIST_HEAD(&pub->nontrans_list);
    pub->channel = data->chan;
    pub->signal = data->signal;
    pub->capability = capability;
    pub->beacon_interval = beacon_interval;
    pub->chains = data->chains;
    memcpy(pub->chain_signal, data->chain_signal, sizeof(pub->chain_signal));
    memcpy(pub->bssid, bssid, ETH_ALEN);
    pub->use_for = data->restrict_use ? data->use_for :
        NL80211_BSS_USE_FOR_NORMAL | NL80211_BSS_USE_FOR_MLD_LINK;
    pub->cannot_use_reasons = data->cannot_use_reasons;
    RCU_INIT_POINTER(pub->ies, ies);
    if (ftype == CFG80211_BSS_FTYPE_PRESP) RCU_INIT_POINTER(pub->proberesp_ies, ies);
    else RCU_INIT_POINTER(pub->beacon_ies, ies);

    unsigned long flags;
    struct cfg80211_internal_bss *old, *victim = NULL;
    spin_lock_irqsave(&rdev->bss_lock, flags);
    list_for_each_entry(old, &rdev->bss_list, list) {
        if (!victim && !atomic_read(&old->hold)) victim = old;
        if (old->pub.channel != data->chan || memcmp(old->pub.bssid, bssid, ETH_ALEN) ||
            !same_ssid(old, entry->ssid, entry->ssid_len)) continue;
        /* Preserve object identity for connected stations and driver-private
         * storage. Probe response IEs take precedence over beacons. */
        const struct cfg80211_bss_ies *retired;
        if (ftype == CFG80211_BSS_FTYPE_PRESP) {
            retired = rcu_replace_pointer(old->pub.proberesp_ies, ies, true);
            rcu_assign_pointer(old->pub.ies, ies);
        } else {
            retired = rcu_replace_pointer(old->pub.beacon_ies, ies, true);
            if (!rcu_access_pointer(old->pub.proberesp_ies))
                rcu_assign_pointer(old->pub.ies, ies);
        }
        old->pub.signal = pub->signal;
        old->pub.capability = capability;
        old->pub.beacon_interval = beacon_interval;
        old->pub.chains = data->chains;
        memcpy(old->pub.chain_signal, pub->chain_signal, sizeof(pub->chain_signal));
        old->pub.use_for = pub->use_for;
        old->pub.cannot_use_reasons = pub->cannot_use_reasons;
        old->ts = entry->ts;
        old->ts_boottime = entry->ts_boottime;
        old->parent_tsf = entry->parent_tsf;
        memcpy(old->parent_bssid, entry->parent_bssid, ETH_ALEN);
        list_move_tail(&old->list, &rdev->bss_list);
        ++rdev->bss_generation;
        refcount_inc(&old->refcount);
        spin_unlock_irqrestore(&rdev->bss_lock, flags);
        kfree_rcu((struct cfg80211_bss_ies *)retired, rcu_head);
        kfree(entry);
        return &old->pub;
    }
    if (rdev->bss_entries >= BSS_ENTRIES_LIMIT) {
        if (!victim) {
            spin_unlock_irqrestore(&rdev->bss_lock, flags);
            kfree(ies);
            kfree(entry);
            return NULL;
        }
        unlink_bss(rdev, victim);
    }
    refcount_set(&entry->refcount, 2); /* one cache reference and one caller reference */
    list_add_tail(&entry->list, &rdev->bss_list);
    ++rdev->bss_entries;
    ++rdev->bss_generation;
    spin_unlock_irqrestore(&rdev->bss_lock, flags);
    return pub;
}
EXPORT_SYMBOL(cfg80211_inform_bss_data);

int cfg80211_scan(struct wireless_dev *wdev, struct cfg80211_scan_request *request)
{
    struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
    if (!netif_running(wdev->netdev)) return -ENETDOWN;
    if (!rdev->ops->scan) return -EOPNOTSUPP;
    if (rdev->scan_req) return -EBUSY;
    if (!request->n_channels || request->n_ssids > wdev->wiphy->max_scan_ssids ||
        request->ie_len > wdev->wiphy->max_scan_ie_len) return -EINVAL;
    request->wdev = wdev;
    request->wiphy = wdev->wiphy;
    request->scan_start = jiffies;
    rdev->scan_req = request;
    int rc = rdev->ops->scan(wdev->wiphy, request);
    if (rc) rdev->scan_req = NULL;
    return rc;
}

void cfg80211_scan_done(struct cfg80211_scan_request *request, struct cfg80211_scan_info *info)
{
    if (!request || !info || request->notified) return;
    struct cfg80211_registered_device *rdev = wiphy_to_rdev(request->wiphy);
    if (rdev->scan_req != request) return;
    request->info = *info;
    __atomic_store_n(&request->notified, true, __ATOMIC_RELEASE);
}
EXPORT_SYMBOL(cfg80211_scan_done);

void cfg80211_abort_scan(struct wireless_dev *wdev)
{
    struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);
    if (rdev->scan_req && rdev->scan_req->wdev == wdev && !rdev->scan_req->notified &&
        rdev->ops->abort_scan) rdev->ops->abort_scan(wdev->wiphy, wdev);
}

void cfg80211_clear_scan(struct cfg80211_registered_device *rdev)
{
    kfree(rdev->scan_req);
    rdev->scan_req = NULL;
}

void cfg80211_process_scan_done(struct cfg80211_registered_device *rdev)
{
    struct cfg80211_scan_request *request = rdev->scan_req;
    if (!request || !__atomic_load_n(&request->notified, __ATOMIC_ACQUIRE)) return;
    if (!request->info.aborted && (request->flags & NL80211_SCAN_FLAG_FLUSH))
        expire_before(rdev, request->scan_start, false);
    struct net_interface *iface = net_interface_get(NULL, request->wdev->netdev->ifindex);
    if (iface) {
        struct cfg80211_event event = {
            .type = request->info.aborted ? NL80211_CMD_SCAN_ABORTED : NL80211_CMD_NEW_SCAN_RESULTS,
        };
        netlink_wlan_event(iface, &event);
    }
    cfg80211_clear_scan(rdev);
}
